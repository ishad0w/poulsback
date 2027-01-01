// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <drm/drm_fb_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper.h>

#include "framebuffer.h"
#include "gem.h"
#include "poulsback_bo.h"
#include "poulsback_framebuffer.h"
#include "poulsback_overlay.h"
#include "psb_drv.h"

static const struct drm_framebuffer_funcs psb_fb_funcs = {
	.destroy = drm_gem_fb_destroy,
	.create_handle = drm_gem_fb_create_handle,
};

bool psb_framebuffer_is_legacy(const struct drm_framebuffer *fb)
{
	return fb && fb->funcs == &psb_fb_funcs;
}

/* The framebuffer of an object that passed psb_user_framebuffer_create's
 * checks, or of the console (fbdev.c before 7.3, fbdev_6_1.c), with its own
 * reference. Not the core's helper, which looks the handle up again: once
 * drm_framebuffer_init ran, any commit can name the framebuffer, and a handle
 * that meanwhile names another object must not have put that one under it. */
struct drm_framebuffer *psb_framebuffer_create(struct drm_device *dev,
					       const struct drm_format_info *info,
					       const struct drm_mode_fb_cmd2 *cmd,
					       struct drm_gem_object *obj)
{
	struct drm_framebuffer *fb = kzalloc_obj(*fb);
	int ret;

	if (!fb)
		return ERR_PTR(-ENOMEM);
	drm_helper_mode_fill_fb_struct(dev, fb, info, cmd);
	drm_gem_object_get(obj);
	fb->obj[0] = obj;
	ret = drm_framebuffer_init(dev, fb, &psb_fb_funcs);
	if (ret) {
		dev_err(dev->dev, "framebuffer init failed: %d\n", ret);
		drm_gem_object_put(obj);
		kfree(fb);
		return ERR_PTR(ret);
	}
	return fb;
}

static vm_fault_t psb_fbdev_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct drm_framebuffer *fb = vma->vm_private_data;
	unsigned long address = vmf->address - (vmf->pgoff << PAGE_SHIFT);
	unsigned long pfn = (to_drm_psb_private(fb->dev)->stolen_base +
			     to_psb_gem_object(fb->obj[0])->offset) >> PAGE_SHIFT;
	vm_fault_t err = VM_FAULT_SIGBUS;
	unsigned long page_num = vma_pages(vma);
	unsigned long i;

	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);

	for (i = 0; i < page_num; ++i) {
		err = vmf_insert_mixed(vma, address, pfn);
		if (unlikely(err & VM_FAULT_ERROR))
			break;
		address += PAGE_SIZE;
		++pfn;
	}

	return err;
}

static const struct vm_operations_struct psb_fbdev_vm_ops = {
	.fault	= psb_fbdev_vm_fault,
};

/* The mapping of either console (fbdev.c, fbdev_6_1.c): the stolen memory of
 * its framebuffer. */
int psb_fbdev_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	struct drm_fb_helper *fb_helper = info->par;

	if (vma->vm_pgoff != 0)
		return -EINVAL;
	/* The fault maps every page of the area, from the console's first. */
	if (vma->vm_end - vma->vm_start > PAGE_ALIGN(info->fix.smem_len))
		return -EINVAL;

	vma->vm_ops = &psb_fbdev_vm_ops;
	vma->vm_private_data = fb_helper->fb;
	vm_flags_set(vma, VM_IO | VM_MIXEDMAP | VM_DONTEXPAND | VM_DONTDUMP);

	return 0;
}

/*
 * Blank the console's stolen memory, whose content a restore from hibernation
 * does not bring back.
 */
void psb_fbdev_clear(struct drm_device *dev)
{
	struct drm_fb_helper *fb_helper = dev->fb_helper;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	struct fb_info *info = fb_helper ? fb_helper->info : NULL;
#else
	struct fb_info *info = fb_helper ? fb_helper->fbdev : NULL;
#endif

	if (info && info->screen_base)
		memset_io(info->screen_base, 0, info->screen_size);
}

static struct drm_framebuffer *
psb_user_framebuffer_create(struct drm_device *dev, struct drm_file *filp,
			    const struct drm_format_info *info,
			    const struct drm_mode_fb_cmd2 *cmd)
{
	struct drm_gem_object *obj;
	struct drm_framebuffer *fb;

	obj = drm_gem_object_lookup(filp, cmd->handles[0]);
	if (!obj)
		return ERR_PTR(-ENOENT);

	/* A poulsback BO is not a psb_gem_object: it becomes a typed framebuffer
	 * (a SCANOUT BO's X/ARGB8888, a CPU_WC BO's overlay YUV, as
	 * poulsback_framebuffer_create admits), which never enters legacy plane
	 * paths. So does an overlay YUV format over gma500's own object (a dumb
	 * buffer, IGT's): gma500's framebuffers are RGB only. */
	if (poulsback_bo_is_object(obj) || poulsback_framebuffer_yuv(cmd->pixel_format))
		fb = poulsback_framebuffer_create(dev, obj, cmd);
	/* RGB of at most 4 bytes per pixel, with a pitch of a multiple of 64.
	 * The object holds every line the framebuffer names, from its offset,
	 * and its only layout is LINEAR: the core checks neither for a driver
	 * that sets no modifiers of its own (IGT kms_addfb_basic too-high,
	 * bo-too-small, bad-pitch-65536, addfb25-bad-modifier). The offset
	 * starts a pixel, so the plane's address (gma_pipe_set_base) takes
	 * the same form as a pan into a framebuffer at offset 0. A format that
	 * no plane shows is refused here from 7.3 on, as the core leaves it to
	 * the driver. */
	else if (!info->depth || info->cpp[0] > 4 ||
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
		 !drm_any_plane_has_format(dev, cmd->pixel_format, cmd->modifier[0]) ||
#endif
		 (cmd->pitches[0] & 63) ||
		 ((cmd->flags & DRM_MODE_FB_MODIFIERS) &&
		  cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR) ||
		 cmd->offsets[0] % info->cpp[0] ||
		 (u64)cmd->offsets[0] + (u64)cmd->pitches[0] * cmd->height > obj->size)
		fb = ERR_PTR(-EINVAL);
	else
		fb = psb_framebuffer_create(dev, info, cmd, obj);
	drm_gem_object_put(obj);

	return fb;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
/* The hook without the format's description, which the core has found valid. */
static struct drm_framebuffer *psb_fb_create(struct drm_device *dev, struct drm_file *filp,
					     const struct drm_mode_fb_cmd2 *cmd)
{
	return psb_user_framebuffer_create(dev, filp, drm_format_info(cmd->pixel_format), cmd);
}
#else
#define psb_fb_create psb_user_framebuffer_create
#endif

static const struct drm_mode_config_funcs psb_mode_funcs = {
	.fb_create = psb_fb_create,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
	.output_poll_changed = drm_fb_helper_output_poll_changed,
#endif
	.atomic_check = psb_intel_atomic_check,
	.atomic_commit = psb_intel_atomic_commit,
};

/* The panel's "scaling mode": only the modes its panel has a path for, as a
 * compositor may set any listed value. Not the core's list: its None, which
 * KWin sets when listed, no panel takes. */
static void psb_create_scaling_property(struct drm_device *dev)
{
	static const struct drm_prop_enum_list scaling_modes[] = {
		{ DRM_MODE_SCALE_FULLSCREEN, "Full" },
		{ DRM_MODE_SCALE_ASPECT, "Full aspect" },
		{ DRM_MODE_SCALE_CENTER, "Center" },
	};
	const struct psb_ops *ops = to_drm_psb_private(dev)->ops;
	int count = ARRAY_SIZE(scaling_modes);

	if (!ops->lvds_center && !ops->center_timings)
		count--;
	dev->mode_config.scaling_mode_property =
		drm_property_create_enum(dev, 0, "scaling mode", scaling_modes, count);
}

static void psb_setup_outputs(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;

	psb_create_scaling_property(dev);

	/* It is ok for this to fail - we just don't get backlight control */
	if (!dev_priv->backlight_property)
		dev_priv->backlight_property = drm_property_create_range(dev, 0,
							"backlight", 0, 100);
	dev_priv->ops->output_init(dev);

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		struct gma_encoder *gma_encoder = gma_attached_encoder(connector);
		struct drm_encoder *encoder = &gma_encoder->base;
		int crtc_mask = 0, clone_mask = 0;

		/* valid crtcs */
		switch (gma_encoder->type) {
		case INTEL_OUTPUT_ANALOG:
			crtc_mask = (1 << 0);
			clone_mask = (1 << INTEL_OUTPUT_ANALOG);
			break;
		case INTEL_OUTPUT_SDVO:
			crtc_mask = dev_priv->ops->sdvo_mask;
			clone_mask = 0;
			break;
		case INTEL_OUTPUT_LVDS:
			crtc_mask = dev_priv->ops->lvds_mask;
			clone_mask = 0;
			break;
		case INTEL_OUTPUT_MIPI:
			crtc_mask = (1 << 0);
			clone_mask = 0;
			break;
		case INTEL_OUTPUT_MIPI2:
			crtc_mask = (1 << 2);
			clone_mask = 0;
			break;
		case INTEL_OUTPUT_HDMI:
			crtc_mask = dev_priv->ops->hdmi_mask;
			clone_mask = (1 << INTEL_OUTPUT_HDMI);
			break;
		case INTEL_OUTPUT_DISPLAYPORT:
			crtc_mask = (1 << 0) | (1 << 1);
			clone_mask = 0;
			break;
		case INTEL_OUTPUT_EDP:
			crtc_mask = (1 << 1);
			clone_mask = 0;
		}
		encoder->possible_crtcs = crtc_mask;
		encoder->possible_clones =
		    gma_connector_clones(dev, clone_mask);
	}
	drm_connector_list_iter_end(&conn_iter);
}

int psb_modeset_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct psb_intel_mode_device *mode_dev = &dev_priv->mode_dev;
	int i, ret;

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;

	dev->mode_config.min_width = 0;
	dev->mode_config.min_height = 0;

	dev->mode_config.funcs = &psb_mode_funcs;

	/* num pipes is 2 for PSB but 1 for Mrst. A CRTC that fails fails the
	 * load: a later one would take its index, and the encoders'
	 * possible_crtcs name CRTC indices (psb_setup_outputs). */
	for (i = 0; i < dev_priv->num_pipe; i++) {
		ret = psb_intel_crtc_init(dev, i, mode_dev);
		if (ret)
			return ret;
	}
	/* The overlay plane, either CRTC's; none is no error. */
	poulsback_overlay_init(dev);

	dev->mode_config.max_width = 4096;	/* HW-DISP-007 */
	dev->mode_config.max_height = 4096;	/* HW-DISP-007 */

	psb_setup_outputs(dev);
	/* The atomic states of every CRTC, plane and connector. */
	drm_mode_config_reset(dev);

	if (dev_priv->ops->errata)
		dev_priv->ops->errata(dev);

	dev_priv->modeset = true;
	return 0;
}

void psb_modeset_cleanup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	if (dev_priv->modeset) {
		psb_fbdev_fini(dev);
	}
}
