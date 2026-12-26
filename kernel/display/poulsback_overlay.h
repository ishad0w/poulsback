/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_OVERLAY_H
#define POULSBACK_OVERLAY_H
#include <linux/types.h>
#include "poulsback_compat.h"
struct drm_atomic_state;
struct drm_crtc;
struct drm_device;
struct drm_file;

/* The display overlay plane of Poulsbo and Oak Trail (docs/internals/kernel/overlay.md). A failed
 * init is logged and leaves the device without the plane. */
void poulsback_overlay_init(struct drm_device *);
/* After drm_atomic_helper_check_modeset: a commit that stops, starts or sets the mode of the
 * overlay's pipe takes the overlay plane in. */
int poulsback_overlay_atomic_check(struct drm_atomic_state *);
/* Before any pipe, plane or port of the commit stops: the overlay goes off on its still running
 * pipe. A failure holds the overlay and sets *crtc to the CRTC it was on, whose event must not
 * report success. */
int poulsback_overlay_commit_off(struct drm_atomic_state *, struct drm_crtc **crtc);
/* After every pipe's mode set and DPMS on. A failed show or load holds the overlay; it, a show on an
 * overlay already held (by commit_off too) and a show on a pipe that a refused mode left off (which
 * writes nothing) set *crtc to the plane's CRTC, whose event must not report success. */
int poulsback_overlay_commit_on(struct drm_atomic_state *, struct drm_crtc **crtc);
/* postclose of a file that was a master: with no master left, the plane goes off and its properties
 * return to their load values. */
void poulsback_overlay_master_gone(struct drm_device *, struct drm_file *);
/* The master's drop, master_mutex held: on an Oak Trail board with checked island ports, after
 * overlay use, every CRTC goes off and the display island is power-cycled. */
void poulsback_overlay_master_drop(struct drm_device *);
/* The device must be kept at unload: a held overlay, a session still active after the shutdown
 * commit, or an island of unknown state. */
bool poulsback_overlay_retained(struct drm_device *);
#endif
