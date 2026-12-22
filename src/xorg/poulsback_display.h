// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Shared by poulsback_display.c, poulsback_display_extended.c and poulsback_hotplug.c. */
#ifndef POULSBACK_DISPLAY_H
#define POULSBACK_DISPLAY_H

#include "poulsback_drv.h"
#include "xf86Crtc.h"

/* No CRTC may show the shadow. */
void poulsback_shadow_release(ScrnInfoPtr scrn, struct poulsback_shadow *s);
/* A pixmap over a shadow's FRONT, which keeps the BO; its record in *PRIV. NULL on failure. */
PixmapPtr poulsback_shadow_pixmap(xf86CrtcPtr crtc, const struct poulsback_front *front, int width,
                                  int height, struct poulsback_pixmap **priv);
/* The extended shadow for CRTC's mode and position, filled from the screen: its own, or a new one
 * in *NEXT, which the caller installs or releases after the mode set. NULL with errno. */
struct poulsback_shadow *poulsback_shadow_for(xf86CrtcPtr crtc, struct poulsback_shadow *next);
void poulsback_damage_end(struct poulsback *pb);
/* From ScreenInit to CloseScreen. */
void poulsback_hotplug_start(ScrnInfoPtr scrn, struct poulsback *pb);
void poulsback_hotplug_stop(ScrnInfoPtr scrn, struct poulsback *pb);

#endif
