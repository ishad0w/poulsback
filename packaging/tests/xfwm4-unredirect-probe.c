// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
//
// Headless check of xfwm4's compositor unredirection (packaging/patches/xfwm4): run under
// Xvfb with xfwm4 --compositor=on. A managed window that sets _NET_WM_BYPASS_COMPOSITOR=1
// must be unredirected, with the composite overlay window unmapped, exactly while it is
// fullscreen, on top and keeps the hint; windowed, below another window, with the hint
// cleared or withdrawn it must be composited again, and repaint when it draws. A window is
// unredirected when XCompositeNameWindowPixmap on its frame fails with BadMatch; what the
// screen shows is read from the root window. Prints one line per step; exit status 1 on the
// first failure.

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int failed_request;

static int note_error(Display *dpy, XErrorEvent *error)
{
    (void)dpy;
    failed_request = error->error_code;
    return 0;
}

static void pause_ms(long ms)
{
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};

    nanosleep(&delay, NULL);
}

static Window frame_of(Display *dpy, Window window)
{
    Window root, parent, *children;
    unsigned int count;

    if (!XQueryTree(dpy, window, &root, &parent, &children, &count))
        return None;
    if (children)
        XFree(children);
    return parent == root ? None : parent;
}

// 1 when the frame is redirected, 0 when not, -1 when there is no frame.
static int redirected(Display *dpy, Window window)
{
    Window frame = frame_of(dpy, window);
    Pixmap pixmap;

    if (frame == None)
        return -1;
    XSync(dpy, False);
    failed_request = 0;
    pixmap = XCompositeNameWindowPixmap(dpy, frame);
    XSync(dpy, False);
    if (failed_request)
        return failed_request == BadMatch ? 0 : -1;
    XFreePixmap(dpy, pixmap);
    return 1;
}

static int overlay_mapped(Display *dpy, Window overlay)
{
    XWindowAttributes attributes;

    return XGetWindowAttributes(dpy, overlay, &attributes) && attributes.map_state != IsUnmapped;
}

static int check(Display *dpy, Window window, Window overlay, const char *step, int composited)
{
    int state = -1, mapped = -1;

    // xfwm4 reacts asynchronously: poll for up to 3 s.
    for (int tries = 0; tries < 30; tries++) {
        state = redirected(dpy, window);
        mapped = overlay_mapped(dpy, overlay);
        if (state == composited && mapped == composited)
            break;
        pause_ms(100);
    }
    printf("%s %s: %s, overlay %s\n", state == composited && mapped == composited ? "ok" : "FAIL",
           step,
           state == 1   ? "redirected"
           : state == 0 ? "unredirected"
                        : "no frame",
           mapped ? "mapped" : "unmapped");
    fflush(stdout);
    return state == composited && mapped == composited;
}

// Fill the window with PIXEL and wait up to 3 s for the screen to show it at its centre.
static int shows(Display *dpy, Window window, const char *step, unsigned long pixel)
{
    Window root = DefaultRootWindow(dpy), child;
    XWindowAttributes attributes;
    GC gc = XCreateGC(dpy, window, 0, NULL);
    unsigned long seen = 0;
    int x = 0, y = 0;

    XGetWindowAttributes(dpy, window, &attributes);
    XTranslateCoordinates(dpy, window, root, attributes.width / 2, attributes.height / 2, &x, &y,
                          &child);
    XSetForeground(dpy, gc, pixel);
    XFillRectangle(dpy, window, gc, 0, 0, (unsigned int)attributes.width,
                   (unsigned int)attributes.height);
    XFreeGC(dpy, gc);
    XFlush(dpy);
    for (int tries = 0; tries < 30; tries++) {
        XImage *image = XGetImage(dpy, root, x, y, 1, 1, AllPlanes, ZPixmap);

        if (image) {
            seen = XGetPixel(image, 0, 0) & 0xffffff;
            XDestroyImage(image);
        }
        if (seen == pixel)
            break;
        pause_ms(100);
    }
    printf("%s %s: shows %06lx, drew %06lx\n", seen == pixel ? "ok" : "FAIL", step, seen, pixel);
    fflush(stdout);
    return seen == pixel;
}

static void set_bypass(Display *dpy, Window window, long value)
{
    Atom bypass = XInternAtom(dpy, "_NET_WM_BYPASS_COMPOSITOR", False);

    XChangeProperty(dpy, window, bypass, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&value,
                    1);
    XFlush(dpy);
}

static void set_fullscreen(Display *dpy, Window window, int on)
{
    XEvent event = {0};

    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(dpy, "_NET_WM_STATE", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = on ? 1 : 0;
    event.xclient.data.l[1] = (long)XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    event.xclient.data.l[3] = 1;
    XSendEvent(dpy, DefaultRootWindow(dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(dpy);
}

// Activate WINDOW as a pager would (Alt+Tab raises the same way).
static void activate(Display *dpy, Window window)
{
    XEvent event = {0};

    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = 2;
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(dpy, DefaultRootWindow(dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(dpy);
}

static void withdraw(Display *dpy, Window window)
{
    XUnmapWindow(dpy, window);
    for (int tries = 0; tries < 50 && frame_of(dpy, window) != None; tries++)
        pause_ms(100);
}

static void map_managed(Display *dpy, Window window)
{
    XMapWindow(dpy, window);
    for (int tries = 0; tries < 50 && frame_of(dpy, window) == None; tries++)
        pause_ms(100);
}

int main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    Window root, window, other, overlay;
    int ok = 1;

    if (!dpy) {
        fprintf(stderr, "no display\n");
        return 2;
    }
    XSetErrorHandler(note_error);
    root = DefaultRootWindow(dpy);
    overlay = XCompositeGetOverlayWindow(dpy, root);
    window = XCreateSimpleWindow(dpy, root, 50, 50, 320, 240, 0, 0, 0);
    other = XCreateSimpleWindow(dpy, root, 100, 100, 200, 150, 0, 0, 0);
    set_bypass(dpy, window, 1);
    map_managed(dpy, window);

    ok = ok && check(dpy, window, overlay, "windowed with the hint", 1);
    ok = ok && shows(dpy, window, "windowed, composited", 0xff0000);
    set_fullscreen(dpy, window, 1);
    ok = ok && check(dpy, window, overlay, "fullscreen with the hint", 0);
    ok = ok && shows(dpy, window, "fullscreen, drawn while unredirected", 0x00ff00);
    set_fullscreen(dpy, window, 0);
    ok = ok && check(dpy, window, overlay, "back to windowed", 1);
    ok = ok && shows(dpy, window, "back to windowed, repaints", 0x0000ff);
    set_fullscreen(dpy, window, 1);
    ok = ok && check(dpy, window, overlay, "fullscreen again", 0);
    // Another window raised above it (Alt+Tab): it must be composited again.
    if (ok) {
        map_managed(dpy, other);
        activate(dpy, other);
    }
    ok = ok && check(dpy, window, overlay, "fullscreen below another window", 1);
    ok = ok && shows(dpy, other, "the window above it is shown", 0xffff00);
    if (ok)
        activate(dpy, window);
    ok = ok && check(dpy, window, overlay, "fullscreen raised again", 0);
    if (ok)
        withdraw(dpy, other);
    // A second window that asks to bypass, mapped while the first is unredirected, is
    // composited again once the first leaves fullscreen.
    if (ok) {
        set_bypass(dpy, other, 1);
        map_managed(dpy, other);
        pause_ms(300);
        set_fullscreen(dpy, window, 0);
    }
    ok = ok && check(dpy, other, overlay, "second bypassing window, first windowed", 1);
    if (ok)
        activate(dpy, other);
    ok = ok && shows(dpy, other, "second bypassing window is shown", 0xff00ff);
    if (ok) {
        withdraw(dpy, other);
        set_fullscreen(dpy, window, 1);
    }
    ok = ok && check(dpy, window, overlay, "fullscreen once more", 0);
    set_bypass(dpy, window, 0);
    ok = ok && check(dpy, window, overlay, "fullscreen, hint set to 0", 1);
    ok = ok && shows(dpy, window, "fullscreen, hint set to 0, repaints", 0x00ffff);
    set_bypass(dpy, window, 1);
    ok = ok && check(dpy, window, overlay, "fullscreen, hint set to 1", 0);
    if (ok) {
        XUnmapWindow(dpy, window);
        XFlush(dpy);
        for (int tries = 0; tries < 30 && !overlay_mapped(dpy, overlay); tries++)
            pause_ms(100);
        ok = overlay_mapped(dpy, overlay);
        printf("%s withdrawn: overlay %s\n", ok ? "ok" : "FAIL", ok ? "mapped" : "unmapped");
    }
    if (ok) {
        map_managed(dpy, window);
        set_fullscreen(dpy, window, 1);
        ok = check(dpy, window, overlay, "mapped again, fullscreen", 0);
    }

    XCompositeReleaseOverlayWindow(dpy, root);
    XCloseDisplay(dpy);
    return ok ? 0 : 1;
}
