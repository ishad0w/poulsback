/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2006-2011 Intel Corporation
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The atomic check and commit, and the primary and cursor planes. */
#ifndef POULSBACK_ATOMIC_H
#define POULSBACK_ATOMIC_H

#include "poulsback_compat.h"
#include <linux/ktime.h>
#include <linux/types.h>

struct drm_atomic_state;
struct drm_crtc;
struct drm_device;
struct drm_display_mode;
struct drm_framebuffer;
struct drm_plane;

#define PSB_CURSOR_SIZE 64 /* HW-DISP-003: the 64x64 ARGB cursor */

int psb_intel_atomic_check(struct drm_device *dev, struct drm_atomic_state *state);
int psb_intel_atomic_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
/* At load: the pipes that no output uses go off. */
void psb_intel_disable_unused(struct drm_device *dev);
/* Of every chip's pipes: the pixel counter tells the place, on Cedarview the line counter. */
bool psb_intel_crtc_get_scanout_position(struct drm_crtc *crtc, bool in_vblank_irq, int *vpos,
					 int *hpos, ktime_t *stime, ktime_t *etime,
					 const struct drm_display_mode *mode);
/* The planes that a pipe's CRTC is made with; psb_intel_plane_free ends each. */
int psb_intel_planes_create(struct drm_device *dev, int pipe, struct drm_plane **primary_out,
			    struct drm_plane **cursor_out);
void psb_intel_plane_free(struct drm_plane *plane);
bool gma_crtc_plane_shown(struct drm_crtc *crtc);
/* The record of the framebuffer whose BO holds the pipe's scanout pin. */
struct drm_framebuffer *gma_crtc_scanout_swap(struct drm_crtc *crtc, struct drm_framebuffer *fb);
void gma_crtc_scanout_release(struct drm_framebuffer *fb);
/* A cursor image into the cursor's own memory. */
void gma_cursor_load(struct drm_crtc *crtc, struct drm_framebuffer *fb);

#endif
