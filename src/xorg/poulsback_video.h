// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_VIDEO_H
#define POULSBACK_VIDEO_H

#include "poulsback_drv.h"

/* Registers the Xv adaptors (docs/internals/mesa/x-rendering.md#xv), after EXA is up. */
void poulsback_video_screen_init(ScreenPtr, struct poulsback *);
/* In CloseScreen, after EXA's close: releases the ports' BOs. */
void poulsback_video_close(struct poulsback *);
/* A pixmap with an overlay framebuffer goes. */
void poulsback_video_forget(struct poulsback *, struct poulsback_pixmap *);
/* A mode set, or DPMS off, on any CRTC. */
void poulsback_video_display_change(struct poulsback *);
/* At EnterVT: the overlay plane's properties back. */
void poulsback_video_enter_vt(struct poulsback *);

#endif
