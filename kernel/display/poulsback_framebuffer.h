/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_FRAMEBUFFER_H
#define POULSBACK_FRAMEBUFFER_H
#include <linux/types.h>
struct drm_device;
struct drm_framebuffer;
struct drm_gem_object;
struct drm_mode_fb_cmd2;
struct poulsback_display_image;

/* fb_create over a looked-up poulsback BO, or a gma500 object for a YUV format. The caller keeps
 * its own reference on obj. */
struct drm_framebuffer *poulsback_framebuffer_create(struct drm_device *, struct drm_gem_object *,
						     const struct drm_mode_fb_cmd2 *);
bool poulsback_framebuffer_is_object(const struct drm_framebuffer *);
/* Over a SCANOUT BO, so the primary plane may show it; the other typed framebuffers are the
 * overlay's. */
bool poulsback_framebuffer_scanout(const struct drm_framebuffer *);
/* A YUV format of the overlay plane. */
bool poulsback_framebuffer_yuv(u32 format);
/* The GTT offset of a typed framebuffer over a gma500 object, bound while the framebuffer lives;
 * -ENOENT for any other framebuffer. */
int poulsback_framebuffer_gem_offset(const struct drm_framebuffer *, u32 *offset);
/* 0 when neither framebuffer is typed or over a poulsback BO. */
int poulsback_framebuffer_legacy_check(const struct drm_framebuffer *,
				       const struct drm_framebuffer *);
/* The framebuffer's image, mapped (image->window set) from its first show until its retirement;
 * NULL for an untyped framebuffer. */
struct poulsback_display_image *poulsback_framebuffer_image(struct drm_framebuffer *);
/* Copies the image into dst as packed rows of width * 4 bytes from the BO's pinned pages. No lock
 * and no display pin; any context that may map a page. */
int poulsback_framebuffer_cursor_copy(struct drm_framebuffer *, void *dst);
/* Created, destroyed, retire queued, freed, held. */
void poulsback_framebuffer_counts(u32 out[5]);
#endif
