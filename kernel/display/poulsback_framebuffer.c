// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* Typed DRM framebuffers over SCANOUT BOs, and the overlay plane's framebuffers over CPU_WC BOs or
 * gma500's dumb buffers (docs/internals/kernel/display.md). */
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "poulsback_errsite.h"
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_print.h>
#include "psb_drv.h"
#include "gem.h"
#include "poulsback_bo.h"
#include "poulsback_compat.h"
#include "poulsback_display.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_framebuffer.h"
#include "poulsback_vm_layout.h"

/* gem: over a gma500 object, which stays pinned (bound in the GTT) for the framebuffer's life
 * because the overlay fetches it there. */
struct poulsback_framebuffer {
	struct drm_framebuffer base;
	struct poulsback_display_image image;
	struct delayed_work retire;
	u32 polls;
	bool gem;
};
static const struct drm_framebuffer_funcs framebuffer_funcs;

/* A BO has no layout of its own: the command supplies it, and every modifier must be LINEAR.
 * Offsets and pitches are multiples of 64; the formats and which plane takes them are in
 * docs/internals/kernel/display.md and overlay.md. *row1 is the byte width of a chroma row; chroma
 * planes have half the luma's rows. */
#define YUV_PITCH_MAX 8192
static int yuv_layout(u32 format, u32 width, u32 *planes, u32 *row1)
{
	switch (format) {
	case DRM_FORMAT_NV12:
		*planes = 2, *row1 = width;
		return 0;
	case DRM_FORMAT_YUV420:
	case DRM_FORMAT_YVU420:
		*planes = 3, *row1 = width / 2;
		return 0;
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_UYVY:
		*planes = 1, *row1 = 0;
		return 0;
	}
	return -EINVAL;
}

static int yuv_matches(struct drm_gem_object *obj, const struct drm_mode_fb_cmd2 *cmd)
{
	u32 planes, row1, i;
	if (!poulsback_bo_is_display_source(obj) &&
	    (poulsback_bo_is_object(obj) || to_psb_gem_object(obj)->stolen))
		return POULSBACK_REFUSE(-EINVAL);
	if (yuv_layout(cmd->pixel_format, cmd->width, &planes, &row1) || !cmd->width ||
	    !cmd->height || (cmd->width | cmd->height) & 1)
		return POULSBACK_REFUSE(-EINVAL);
	for (i = 0; i < ARRAY_SIZE(cmd->handles); i++) {
		u32 row = i ? row1 : (planes == 1 ? cmd->width * 2 : cmd->width);
		u32 rows = i ? cmd->height / 2 : cmd->height;
		if (cmd->modifier[i])
			return POULSBACK_REFUSE(-EINVAL);
		if (i >= planes) {
			if (cmd->handles[i] || cmd->pitches[i] || cmd->offsets[i])
				return POULSBACK_REFUSE(-EINVAL);
			continue;
		}
		if (cmd->handles[i] != cmd->handles[0] || cmd->pitches[i] % 64 ||
		    cmd->offsets[i] % 64 || cmd->pitches[i] > YUV_PITCH_MAX ||
		    cmd->pitches[i] < row || cmd->offsets[i] > obj->size ||
		    (u64)cmd->pitches[i] * rows > obj->size - cmd->offsets[i])
			return POULSBACK_REFUSE(-EINVAL);
	}
	return 0;
}

bool poulsback_framebuffer_yuv(u32 format)
{
	u32 planes, row1;
	return !yuv_layout(format, 2, &planes, &row1);
}

static int command_matches(struct drm_gem_object *obj, const struct drm_mode_fb_cmd2 *cmd)
{
	u32 i;
	if (cmd->flags & ~DRM_MODE_FB_MODIFIERS)
		return POULSBACK_ERRSITE(-EINVAL);
	if (cmd->pixel_format != DRM_FORMAT_XRGB8888 && cmd->pixel_format != DRM_FORMAT_ARGB8888)
		return yuv_matches(obj, cmd);
	if (!poulsback_bo_is_scanout(obj) &&
	    (cmd->pixel_format != DRM_FORMAT_XRGB8888 || !poulsback_bo_is_display_source(obj)))
		return POULSBACK_REFUSE(-EINVAL);
	if (!poulsback_vm_scanout_view_ok(cmd->width, cmd->height, cmd->pitches[0], obj->size))
		return POULSBACK_ERRSITE(-EINVAL);
	for (i = 0; i < ARRAY_SIZE(cmd->handles); i++)
		if (cmd->offsets[i] || cmd->modifier[i] ||
		    (i && (cmd->handles[i] || cmd->pitches[i])))
			return POULSBACK_ERRSITE(-EINVAL);
	return 0;
}

static atomic_t fb_created, fb_destroyed, fb_retire_queued, fb_freed, fb_held;
void poulsback_framebuffer_counts(u32 out[5])
{
	out[0] = atomic_read(&fb_created);
	out[1] = atomic_read(&fb_destroyed);
	out[2] = atomic_read(&fb_retire_queued);
	out[3] = atomic_read(&fb_freed);
	out[4] = atomic_read(&fb_held);
}

static void framebuffer_free(struct poulsback_framebuffer *o)
{
	if (o->gem)
		psb_gem_unpin(to_psb_gem_object(o->base.obj[0]));
	atomic_inc(&fb_freed);
	drm_gem_object_put(o->base.obj[0]);
	kfree(o);
}

/* At 50 Hz the two frames before a retirement are 40 ms; the polls cover 200 ms. A retirement that
 * fails keeps the image mapped and its owner retained for the boot. A pending one holds a display
 * user, so system sleep's park waits for it: a flush cannot wait for a delayed or requeued work. */
#define RETIRE_POLL_MS 5
#define RETIRE_POLLS 40
static void framebuffer_retire(struct work_struct *work)
{
	struct poulsback_framebuffer *o =
		container_of(to_delayed_work(work), struct poulsback_framebuffer, retire);
	struct drm_device *dev = o->base.dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	int ret = poulsback_display_psb_retire(&o->image);

	if (ret == -EAGAIN && o->polls++ < RETIRE_POLLS) {
		queue_delayed_work(p->poulsback_display_wq, &o->retire,
				   msecs_to_jiffies(RETIRE_POLL_MS));
		return;
	}
	if (ret) {
		atomic_inc(&fb_held);
		drm_err(dev, "framebuffer kept mapped (%d)\n", POULSBACK_ERRSITE(ret));
	} else {
		framebuffer_free(o);
	}
	gma_display_put(dev);
}

/* The unpin takes the SGX source's admission and the object's reservation, and the put's caller may
 * hold the overlay's locks, so it runs here. */
static void framebuffer_unpin(struct work_struct *work)
{
	struct poulsback_framebuffer *o =
		container_of(to_delayed_work(work), struct poulsback_framebuffer, retire);
	struct drm_device *dev = o->base.dev;

	framebuffer_free(o);
	gma_display_put(dev);
}

static void framebuffer_destroy(struct drm_framebuffer *fb)
{
	struct poulsback_framebuffer *o = container_of(fb, struct poulsback_framebuffer, base);
	struct drm_psb_private *p = to_drm_psb_private(fb->dev);
	unsigned long flags;

	atomic_inc(&fb_destroyed);
	drm_framebuffer_cleanup(fb);
	if (!smp_load_acquire(&o->image.window) && !o->gem) {
		framebuffer_free(o);
		return;
	}
	atomic_inc(&fb_retire_queued);
	/* Not gma_display_get: the framebuffer is already gone, so its retirement cannot be
	 * refused. With the gate closed, sleep's prepare waits for this user. */
	spin_lock_irqsave(&fb->dev->event_lock, flags);
	p->poulsback_display_users++;
	spin_unlock_irqrestore(&fb->dev->event_lock, flags);
	queue_delayed_work(p->poulsback_display_wq, &o->retire, 0);
}

static const struct drm_framebuffer_funcs framebuffer_funcs = {
	.destroy = framebuffer_destroy,
	.create_handle = drm_gem_fb_create_handle,
};

struct drm_framebuffer *poulsback_framebuffer_create(struct drm_device *dev,
						     struct drm_gem_object *obj,
						     const struct drm_mode_fb_cmd2 *cmd)
{
	struct poulsback_framebuffer *o;
	int ret = command_matches(obj, cmd);
	u32 i;

	if (ret)
		return ERR_PTR(ret);
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return ERR_PTR(-ENOMEM);
	o->gem = !poulsback_bo_is_object(obj);
	if (o->gem) {
		ret = psb_gem_pin(to_psb_gem_object(obj));
		if (ret) {
			kfree(o);
			return ERR_PTR(ret);
		}
	}
	INIT_DELAYED_WORK(&o->retire, o->gem ? framebuffer_unpin : framebuffer_retire);
	poulsback_fill_fb(dev, &o->base, cmd);
	/* DRM's prepare_fb helper reads each plane's object; the one reference is on obj[0]. */
	for (i = 0; i < ARRAY_SIZE(o->base.obj) && (!i || cmd->pitches[i]); i++)
		o->base.obj[i] = obj;
	ret = drm_framebuffer_init(dev, &o->base, &framebuffer_funcs);
	if (ret) {
		if (o->gem)
			psb_gem_unpin(to_psb_gem_object(obj));
		kfree(o);
		return ERR_PTR(ret);
	}
	drm_gem_object_get(obj);
	atomic_inc(&fb_created);
	return &o->base;
}

bool poulsback_framebuffer_is_object(const struct drm_framebuffer *fb)
{
	return fb && fb->funcs == &framebuffer_funcs;
}

bool poulsback_framebuffer_scanout(const struct drm_framebuffer *fb)
{
	return poulsback_framebuffer_is_object(fb) && poulsback_bo_is_scanout(fb->obj[0]);
}

int poulsback_framebuffer_legacy_check(const struct drm_framebuffer *next,
				       const struct drm_framebuffer *previous)
{
	const struct drm_framebuffer *frames[] = {next, previous};
	u32 i;
	for (i = 0; i < ARRAY_SIZE(frames); i++) {
		const struct drm_framebuffer *fb = frames[i];
		if (!fb)
			continue;
		if (poulsback_framebuffer_is_object(fb))
			return POULSBACK_ERRSITE(-EOPNOTSUPP);
		if (!fb->obj[0])
			return POULSBACK_ERRSITE(-EINVAL);
		if (poulsback_bo_is_object(fb->obj[0]))
			return POULSBACK_ERRSITE(-EOPNOTSUPP);
	}
	return 0;
}

int poulsback_framebuffer_cursor_copy(struct drm_framebuffer *fb, void *dst)
{
	const u32 row = fb->width * 4;
	u32 y;
	int ret = 0;
	if (!poulsback_framebuffer_is_object(fb))
		return POULSBACK_ERRSITE(-EINVAL);
	for (y = 0; !ret && y < fb->height; y++)
		ret = poulsback_bo_read(fb->obj[0], (u64)y * fb->pitches[0], (u8 *)dst + y * row,
					row);
	return ret;
}

int poulsback_framebuffer_gem_offset(const struct drm_framebuffer *fb, u32 *offset)
{
	const struct poulsback_framebuffer *o =
		poulsback_framebuffer_is_object(fb)
			? container_of(fb, const struct poulsback_framebuffer, base)
			: NULL;
	if (!o || !o->gem)
		return -ENOENT;
	*offset = to_psb_gem_object(fb->obj[0])->offset;
	return 0;
}

struct poulsback_display_image *poulsback_framebuffer_image(struct drm_framebuffer *fb)
{
	return poulsback_framebuffer_is_object(fb)
		       ? &container_of(fb, struct poulsback_framebuffer, base)->image
		       : NULL;
}
