/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_DISPLAY_H
#define POULSBACK_DISPLAY_H
#include <linux/ioport.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/types.h>
struct drm_device;
struct drm_gem_object;
struct page;
struct poulsback_display_image;

/* GTT offsets of shown buffers are 256 KiB aligned (HW-DISP-002, EMGD's
 * async-flip rule). */
#define POULSBACK_DISPLAY_SLOT_ALIGN SZ_256K
/* A window maps up to eight images, each at a SLOT_ALIGN boundary; 32 MiB holds eight 1280x800
 * ones. */
#define POULSBACK_DISPLAY_IMAGES 8
#define POULSBACK_DISPLAY_WINDOW SZ_32M

/* One pipe's range of gma500's gtt_mem and the typed images mapped in it. lock serializes the
 * window, its images and the owner that embeds it. */
struct poulsback_display_window {
	struct drm_device *dev;
	struct resource range;
	struct mutex lock;
	struct poulsback_display_image *images[POULSBACK_DISPLAY_IMAGES];
	u64 epoch;
};

/* A SCANOUT BO mapped for scanout, with a display pin and a GEM reference. replaced and stops: the
 * pipe's frame count and the owner's witnessed stops right after the store that took it off the
 * plane. */
struct poulsback_display_image {
	struct poulsback_display_window *window;
	struct drm_gem_object *object;
	struct page **pages;
	u32 count, frame, stops;
	bool replaced;
	struct resource slot;
};

/* A free window over the non-stolen GTT. Every later GTT or register store requires the SGX
 * source's epoch unchanged and loss-free. */
int poulsback_display_window_init(struct poulsback_display_window *, struct drm_device *,
				  u64 epoch);
/* Only with no image mapped. */
void poulsback_display_window_fini(struct poulsback_display_window *);
/* Entry of every GTT or register access: drm_dev_enter, then the SGX source's admission with its
 * epoch still the window's and nothing lost. 0 with both held, else the first error with
 * neither. */
int poulsback_display_enter(const struct poulsback_display_window *, int *idx);
/* Leaves both, the admission first: ret, else the admission end's error. */
int poulsback_display_exit(const struct poulsback_display_window *, int idx, int ret);

/* Stores res's GTT words (the scratch page's when pages is NULL) in bounded groups, each admitted
 * by poulsback_epoch_store_begin, then reads the last one back. -ESTALE at the first refused group;
 * *stored (if set) counts the words written. */
int poulsback_display_gtt_store(struct drm_device *, u64 epoch, u32 tolerated,
				const struct resource *res, struct page **pages, u32 *stored);

/* Under the window lock. A refusal before the first GTT word releases the pin, a loss after it
 * keeps the pin for the boot; m is empty either way. A full window is -ENOSPC. */
int poulsback_display_map(struct poulsback_display_window *, struct drm_gem_object *,
			  struct poulsback_display_image *);
/* Under the window lock, with m neither shown nor fetched: scratch words, then the slot, pin and
 * GEM reference are released. */
int poulsback_display_unmap(struct poulsback_display_image *);
u32 poulsback_display_offset(const struct poulsback_display_image *);
#endif
