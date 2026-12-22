// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_XV_OVERLAY_H
#define POULSBACK_XV_OVERLAY_H

#include "poulsback_drv.h"
#include "poulsback_video_layout.h"
#include "xf86xv.h"

struct poulsback_xv_overlay;

/* The Xv adaptor over the kernel's overlay plane; NULL when the device has none. Fills *ADAPTOR for
 * xf86XVScreenInit, which copies it. */
struct poulsback_xv_overlay *poulsback_xv_overlay_init(ScreenPtr, struct poulsback *,
                                                       XF86VideoAdaptorPtr adaptor);
/* In CloseScreen: turns the plane off and frees the buffers. */
void poulsback_xv_overlay_close(struct poulsback *, struct poulsback_xv_overlay *);
/* PRIV's pixmap goes, and its NV12 framebuffer with it, or, while the plane shows that, once the
 * plane shows another frame or goes off. */
void poulsback_xv_overlay_forget(struct poulsback_xv_overlay *, struct poulsback_pixmap *priv);
/* Before the server's reput after a mode set or DPMS change: a retained PBS1 surface is VA's
 * again. */
void poulsback_xv_overlay_display_change(struct poulsback_xv_overlay *);
/* At EnterVT, before the server's reput: the plane's properties as the port has them. */
void poulsback_xv_overlay_enter_vt(struct poulsback_xv_overlay *);

/* Draws a frame on the textured adaptor's hidden port. IMAGE is one of the overlay adaptor's five;
 * BT709 decodes it as BT.709, else as BT.601. */
int poulsback_video_fallback_put(ScrnInfoPtr, const struct poulsback_video_put *, int image,
                                 unsigned char *buf, short width, short height, Bool bt709,
                                 RegionPtr clip, DrawablePtr draw);
void poulsback_video_query_best_size(ScrnInfoPtr, Bool motion, short vid_w, short vid_h,
                                     short drw_w, short drw_h, unsigned int *p_w, unsigned int *p_h,
                                     void *data);

#endif
