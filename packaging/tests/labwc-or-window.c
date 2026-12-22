// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
//
// Check tool for the labwc patch (packaging/patches/labwc), built with labwc and never
// packaged: maps a solid green override-redirect window the way old X11 games (SDL 1.2)
// put up their fullscreen window, and keeps it until killed.
//   labwc-or-window full        root-sized window at 0,0
//   labwc-or-window emul W H    RandR mode WxH on the first output (Xwayland emulates it
//                               with a viewport), WxH window at 0,0
//   labwc-or-window small W H   WxH window at 0,0 at the native mode (a menu)
//   labwc-or-window grow W H    WxH window at 0,0, resized to the root after 3 s
//   labwc-or-window ready       connect, round-trip and exit (labwc starts Xwayland on demand)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>

static int set_mode(Display *dpy, Window root, int w, int h)
{
    XRRScreenResources *res = XRRGetScreenResources(dpy, root);
    if (!res || res->noutput < 1)
        return 0;
    XRROutputInfo *out = XRRGetOutputInfo(dpy, res, res->outputs[0]);
    if (!out || !out->crtc)
        return 0;
    for (int i = 0; i < res->nmode; i++) {
        XRRModeInfo *m = &res->modes[i];
        if ((int)m->width != w || (int)m->height != h)
            continue;
        for (int j = 0; j < out->nmode; j++) {
            if (out->modes[j] != m->id)
                continue;
            XRRCrtcInfo *crtc = XRRGetCrtcInfo(dpy, res, out->crtc);
            Status s = XRRSetCrtcConfig(dpy, res, out->crtc, CurrentTime, crtc->x, crtc->y, m->id,
                                        crtc->rotation, &res->outputs[0], 1);
            return s == RRSetConfigSuccess;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy || argc < 2)
        return 1;
    if (!strcmp(argv[1], "ready")) {
        XSync(dpy, False);
        XCloseDisplay(dpy);
        return 0;
    }
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    unsigned w = DisplayWidth(dpy, scr), h = DisplayHeight(dpy, scr);
    if (strcmp(argv[1], "full")) {
        if (argc < 4)
            return 1;
        w = atoi(argv[2]);
        h = atoi(argv[3]);
    }
    if (!strcmp(argv[1], "emul") && !set_mode(dpy, root, w, h)) {
        fprintf(stderr, "no RandR mode %ux%u\n", w, h);
        return 2;
    }
    XSetWindowAttributes attr = {
        .override_redirect = True,
        .background_pixel = 0x00ff00,
    };
    Window win = XCreateWindow(dpy, root, 0, 0, w, h, 0, CopyFromParent, InputOutput,
                               CopyFromParent, CWOverrideRedirect | CWBackPixel, &attr);
    XMapRaised(dpy, win);
    XSync(dpy, False);
    printf("labwc-or-window %s %ux%u\n", argv[1], w, h);
    fflush(stdout);
    if (!strcmp(argv[1], "grow")) {
        sleep(3);
        XMoveResizeWindow(dpy, win, 0, 0, DisplayWidth(dpy, scr), DisplayHeight(dpy, scr));
        XSync(dpy, False);
    }
    for (;;) {
        XClearWindow(dpy, win);
        XSync(dpy, False);
        sleep(1);
    }
}
