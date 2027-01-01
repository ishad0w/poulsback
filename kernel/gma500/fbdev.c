// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <linux/fb.h>
#include <linux/version.h>

#include <drm/drm_client.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
#include <drm/drm_client_event.h>
#endif
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_print.h>

#include "gem.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_sleep.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"

/* The console as an in-kernel DRM client. Linux 6.1 has fbdev_6_1.c instead. */

/* The helper's own state, then its reference on the framebuffer, whose release
 * drops the object's: a retained display owner or plane state may hold another.
 * There is no framebuffer before the first connected output, nor with
 * drm_kms_helper.fbdev_emulation=0. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
static void psb_fbdev_reset(struct drm_fb_helper *fb_helper)
{
	struct drm_client_buffer *buffer = fb_helper->buffer;

	drm_fb_helper_fini(fb_helper);
	fb_helper->buffer = NULL;
	fb_helper->fb = NULL;
	drm_client_buffer_delete(buffer);
}

static void psb_fbdev_fb_destroy(struct fb_info *info)
{
	struct drm_fb_helper *fb_helper = info->par;

	psb_fbdev_reset(fb_helper);
	drm_client_release(&fb_helper->client);
}
#else
static void psb_fbdev_reset(struct drm_fb_helper *fb_helper)
{
	struct drm_framebuffer *fb = fb_helper->fb;

	drm_fb_helper_fini(fb_helper);
	if (!fb)
		return;
	fb_helper->fb = NULL;
	drm_framebuffer_unregister_private(fb);
	drm_framebuffer_put(fb);
}

static void psb_fbdev_free(struct drm_fb_helper *fb_helper)
{
	psb_fbdev_reset(fb_helper);

	drm_client_release(&fb_helper->client);

	drm_fb_helper_unprepare(fb_helper);
	kfree(fb_helper);
}

static void psb_fbdev_fb_destroy(struct fb_info *info)
{
	psb_fbdev_free(info->par);
}
#endif

static const struct fb_ops psb_fbdev_fb_ops = {
	.owner = THIS_MODULE,
	__FB_DEFAULT_IOMEM_OPS_RDWR,
	DRM_FB_HELPER_DEFAULT_OPS,
	__FB_DEFAULT_IOMEM_OPS_DRAW,
	.fb_mmap = psb_fbdev_mmap,
	.fb_destroy = psb_fbdev_fb_destroy,
};

/* The framebuffer over OBJ, to which it takes a reference of its own; fb_helper->fb names it. */
static int psb_fbdev_fb_create(struct drm_fb_helper *fb_helper, struct drm_gem_object *obj,
			       u32 width, u32 height, u32 fourcc, u32 pitch)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
	struct drm_client_dev *client = &fb_helper->client;
	struct drm_client_buffer *buffer;
	u32 handle;
	int ret;

	ret = drm_gem_handle_create(client->file, obj, &handle);
	if (ret)
		return ret;
	buffer = drm_client_buffer_create(client, width, height, fourcc, handle, pitch);
	/* The handle is only needed for creating the framebuffer. */
	drm_gem_handle_delete(client->file, handle);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer);
	fb_helper->buffer = buffer;
	fb_helper->fb = buffer->fb;
#else
	const struct drm_mode_fb_cmd2 cmd = {
		.width = width,
		.height = height,
		.pixel_format = fourcc,
		.pitches = { pitch },
	};
	struct drm_framebuffer *fb =
		psb_framebuffer_create(fb_helper->dev, drm_format_info(fourcc), &cmd, obj);

	if (IS_ERR(fb))
		return PTR_ERR(fb);
	fb_helper->fb = fb;
#endif
	return 0;
}

/* struct drm_driver's from 6.18 on, before struct drm_fb_helper_funcs'. */
int psb_fbdev_driver_fbdev_probe(struct drm_fb_helper *fb_helper,
				 struct drm_fb_helper_surface_size *sizes)
{
	struct drm_device *dev = fb_helper->dev;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct fb_info *info = fb_helper->info;
	u32 fourcc, pitch;
	u64 size;
	struct psb_gem_object *backing;
	struct drm_gem_object *obj;
	int ret;

	/* No 24-bit packed mode */
	if (sizes->surface_bpp == 24) {
		sizes->surface_bpp = 32;
		sizes->surface_depth = 24;
	}

try_psb_gem_create:
	fourcc = drm_mode_legacy_fb_format(sizes->surface_bpp, sizes->surface_depth);
	pitch = ALIGN(drm_format_info_min_pitch(drm_format_info(fourcc), 0, sizes->surface_width),
		      SZ_64);
	size = ALIGN(pitch * sizes->surface_height, PAGE_SIZE);

	/* Allocate the framebuffer in the GTT with stolen page backing */
	backing = psb_gem_create(dev, size, "fb", true, PAGE_SIZE);
	if (IS_ERR(backing)) {
		ret = PTR_ERR(backing);
		if (ret == -EBUSY && sizes->surface_bpp > 16) {
			/*
			 * If the mode does not fit in 32 bit then switch to 16 bit to
			 * get a console on full resolution. User-space compositors will
			 * allocate their own 32-bit framebuffers.
			 */
			sizes->surface_bpp = 16;
			sizes->surface_depth = 16;
			goto try_psb_gem_create;
		}
		return ret;
	}
	obj = &backing->base;

	ret = psb_fbdev_fb_create(fb_helper, obj, sizes->surface_width, sizes->surface_height,
				  fourcc, pitch);
	/* The framebuffer holds a reference on the object. */
	drm_gem_object_put(obj);
	if (ret)
		return ret;

	info->fbops = &psb_fbdev_fb_ops;

	/* Native clients release scanout during the PM console switch. Devices
	 * without system sleep keep the helper's no-switch default. */
	info->skip_vt_switch = !gma_sleep_supported(dev);

	/* Accessed stolen memory directly */
	info->screen_base = dev_priv->vram_addr + backing->offset;
	info->screen_size = obj->size;

	drm_fb_helper_fill_info(info, fb_helper, sizes);

	info->fix.smem_start = dev_priv->stolen_base + backing->offset;
	info->fix.smem_len = obj->size;
	info->fix.ywrapstep = 0;
	info->fix.ypanstep = 0;
	info->fix.mmio_start = pci_resource_start(pdev, 0);
	info->fix.mmio_len = pci_resource_len(pdev, 0);

	fb_memset_io(info->screen_base, 0, info->screen_size);

	/* Use default scratch pixmap (info->pixmap.flags = FB_PIXMAP_SYSTEM) */

	dev_dbg(dev->dev, "allocated %dx%d fb\n", fb_helper->fb->width, fb_helper->fb->height);

	return 0;
}

static const struct drm_fb_helper_funcs psb_fbdev_fb_helper_funcs = {
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
	.fb_probe = psb_fbdev_driver_fbdev_probe,
#endif
};

/*
 * struct drm_client_funcs and setup code
 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
static void psb_fbdev_client_free(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);

	drm_fb_helper_unprepare(fb_helper);
	kfree(fb_helper);
}

static void psb_fbdev_client_unregister(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);

	if (fb_helper->info) {
		drm_fb_helper_unregister_info(fb_helper);
	} else {
		psb_fbdev_reset(fb_helper);
		drm_client_release(client);
	}
}
#else
static void psb_fbdev_client_unregister(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);

	if (fb_helper->info)
		drm_fb_helper_unregister_info(fb_helper);
	else
		psb_fbdev_free(fb_helper);
}
#endif

/* The last close: fbdev's mode first, then each pipe's display finish
 * (docs/internals/kernel/display.md). A pipe something outside the driver
 * reprogrammed makes that mode a full mode set (poulsback_display_psb_plane_audit).
 * A forced restore (SysRq-v, from 7.3 on) shows the console over a running master, whose
 * owners stay. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
static int psb_fbdev_client_restore(struct drm_client_dev *client, bool force)
{
	struct drm_device *dev = client->dev;

	if (gma_display_get(dev))
		return 0;
	poulsback_display_psb_plane_audit(dev);
	drm_fb_helper_restore_fbdev_mode_unlocked(dev->fb_helper, force);
	if (!force)
		poulsback_display_psb_finish(dev);
	gma_display_put(dev);

	return 0;
}
#else
static int psb_fbdev_client_restore(struct drm_client_dev *client)
{
	struct drm_device *dev = client->dev;

	if (gma_display_get(dev))
		return 0;
	poulsback_display_psb_plane_audit(dev);
	drm_fb_helper_lastclose(dev);
	poulsback_display_psb_finish(dev);
	gma_display_put(dev);

	return 0;
}
#endif

static int psb_fbdev_client_hotplug(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);
	struct drm_device *dev = client->dev;
	int ret;

	/* HW-TNC-005: no console without stolen memory; the client stays for the last close. */
	if (to_drm_psb_private(dev)->tnc_gtt_table)
		return 0;
	if (dev->fb_helper)
		return drm_fb_helper_hotplug_event(dev->fb_helper);

	ret = drm_fb_helper_init(dev, fb_helper);
	if (ret)
		goto err_drm_err;

	ret = drm_fb_helper_initial_config(fb_helper);
	if (ret)
		goto err_psb_fbdev_reset;

	return 0;

err_psb_fbdev_reset:
	psb_fbdev_reset(fb_helper);
err_drm_err:
	drm_err(dev, "Failed to setup gma500 fbdev emulation (ret=%d)\n", ret);
	return ret;
}

/* 6.6: no owner, whose module reference would refuse rmmod, the driver's only
 * unload (suppress_bind_attrs). The removal unregisters the client, and an open
 * framebuffer device holds the module through its fb_ops. */
static const struct drm_client_funcs psb_fbdev_client_funcs = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	.owner		= THIS_MODULE,
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
	.free		= psb_fbdev_client_free,
#endif
	.unregister	= psb_fbdev_client_unregister,
	.restore	= psb_fbdev_client_restore,
	.hotplug	= psb_fbdev_client_hotplug,
};

/* The console's client also runs the last close's display finish, console or
 * not: no load without it. */
int psb_fbdev_setup(struct drm_psb_private *dev_priv)
{
	struct drm_device *dev = &dev_priv->dev;
	struct drm_fb_helper *fb_helper;
	int ret;

	fb_helper = kzalloc_obj(*fb_helper);
	if (!fb_helper)
		return -ENOMEM;
	drm_fb_helper_prepare(dev, fb_helper, 32, &psb_fbdev_fb_helper_funcs);

	ret = drm_client_init(dev, &fb_helper->client, "fbdev-gma500", &psb_fbdev_client_funcs);
	if (ret) {
		drm_err(dev, "Failed to register client: %d\n", ret);
		goto err_drm_fb_helper_unprepare;
	}

	/* disable all the possible outputs/crtcs before entering KMS mode; once,
	 * as the hotplug callback can run again under another client's display */
	psb_intel_disable_unused(dev);

	drm_client_register(&fb_helper->client);

	return 0;

err_drm_fb_helper_unprepare:
	drm_fb_helper_unprepare(fb_helper);
	kfree(fb_helper);
	return ret;
}

/* A failed load's console: no drm_dev_unregister unregisters its client. */
void psb_fbdev_fini(struct drm_device *dev)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	drm_client_dev_unregister(dev);
#else
	struct drm_client_dev *client, *tmp;

	mutex_lock(&dev->clientlist_mutex);
	list_for_each_entry_safe(client, tmp, &dev->clientlist, list) {
		list_del(&client->list);
		client->funcs->unregister(client);
	}
	mutex_unlock(&dev->clientlist_mutex);
#endif
}
