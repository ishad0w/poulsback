// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 * Copyright (c) 2008, Tungsten Graphics, Inc. Cedar Park, TX., USA.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <linux/aperture.h>
#include <linux/cpu.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>
#include <linux/version.h>
#include <linux/rcupdate.h>
#include <linux/workqueue.h>
#include <linux/delay.h>

#include <asm/set_memory.h>

#include <acpi/video.h>

#include <drm/drm.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
#include <drm/drm_aperture.h>
#endif
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "framebuffer.h"
#include "gem.h"
#include "intel_bios.h"
#include "power.h"
#include "poulsback_tunnel_creek.h"
#include "psb_drv.h"
#include "poulsback_source_epoch.h"
#include "poulsback_debug.h"
#include "poulsback_hdmi.h"
#include "poulsback_sleep.h"
#include "poulsback_metrics.h"
#include "poulsback_cpu_power_control.h"
#include "poulsback_colour.h"
#include "poulsback_bo.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_engine.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_overlay.h"
#include "poulsback_sgx.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_video.h"
#include "poulsback_video_uapi.h"
#include "poulsback_display_psb_source.h"
#include <drm/drm_prime.h>
#include "psb_intel_reg.h"
#include "psb_irq.h"
#include "psb_reg.h"

static struct drm_driver driver;
/*
 * Hardware for gma500 is a hybrid device, which both acts as a PCI
 * device (for legacy vga functionality) but also more like an
 * integrated display on a SoC where the framebuffer simply
 * resides in main memory and not in a special PCI bar (that
 * internally redirects to a stolen range of main memory) like all
 * other integrated PCI display devices implement it.
 *
 * To catch all cases we need to remove conflicting firmware devices
 * for the stolen system memory and for the VGA functionality. As we
 * currently cannot easily find the framebuffer's location in stolen
 * memory, we remove all framebuffers here.
 *
 * TODO: Refactor psb_driver_load() to map vdc_reg earlier. Then
 *       we might be able to read the framebuffer range from the
 *       device.
 */
static int gma_remove_conflicting_framebuffers(struct pci_dev *pdev,
					       const struct drm_driver *req_driver)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	resource_size_t base = 0;
	resource_size_t size = U32_MAX; /* 4 GiB HW limit */
	const char *name = req_driver->name;
	int ret;

	ret = aperture_remove_conflicting_devices(base, size, name);
	if (ret)
		return ret;

	return __aperture_remove_legacy_vga_devices(pdev);
#else
	int ret = drm_aperture_remove_framebuffers(req_driver);

	if (ret)
		return ret;
	return drm_aperture_remove_conflicting_pci_framebuffers(pdev, req_driver);
#endif
}

static int psb_pci_probe(struct pci_dev *pdev, const struct pci_device_id *ent);

/*
 * The table below contains a mapping of the PCI vendor ID and the PCI Device ID
 * to the different groups of PowerVR 5-series chip designs
 *
 * 0x8086 = Intel Corporation
 *
 * PowerVR SGX535    - Poulsbo    - Intel GMA 500, Intel Atom Z5xx
 * PowerVR SGX535    - Moorestown - Intel GMA 600
 * PowerVR SGX535    - Oaktrail   - Intel GMA 600, Intel Atom Z6xx
 * PowerVR SGX535    - Tunnel Creek - Intel GMA 600, Intel Atom E6xx
 * PowerVR SGX545    - Cedartrail - Intel GMA 3600, Intel Atom D2500, N2600
 * PowerVR SGX545    - Cedartrail - Intel GMA 3650, Intel Atom D2550, D2700,
 *                                  N2800
 */
static const struct pci_device_id pciidlist[] = {
	/* Poulsbo (GMA 500): 8108 US15W/US15L, 8109 UL11L, one SGX535 rev 121
	 * (docs/re/register.md). */
	{ PCI_DEVICE(0x8086, 0x8108), .driver_data = (long)&psb_chip_ops },
	{ PCI_DEVICE(0x8086, 0x8109), .driver_data = (long)&psb_chip_ops },
	/* Oak Trail (GMA 600): the IDs every vendor Moorestown/Oak Trail stack
	 * lists. */
	{ PCI_DEVICE(0x8086, 0x4100), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4101), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4102), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4103), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4104), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4105), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4106), .driver_data = (long)&oaktrail_chip_ops },
	{ PCI_DEVICE(0x8086, 0x4107), .driver_data = (long)&oaktrail_chip_ops },
	/* Tunnel Creek (Atom E6xx), another SoC with the same SGX535 (HW-TNC-002). */
	{ PCI_DEVICE(0x8086, 0x4108), .driver_data = (long)&tnc_chip_ops },
	/* Cedar Trail (GMA 3600/3650): the IDs of Linux's gma500
	 * (docs/internals/kernel/display.md, Cedarview). */
	{ PCI_DEVICE(0x8086, 0x0be0), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be1), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be2), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be3), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be4), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be5), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be6), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be7), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be8), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0be9), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0bea), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0beb), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0bec), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0bed), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0bee), .driver_data = (long)&cdv_chip_ops },
	{ PCI_DEVICE(0x8086, 0x0bef), .driver_data = (long)&cdv_chip_ops },
	{ }
};
MODULE_DEVICE_TABLE(pci, pciidlist);

/*
 * Standard IOCTLs.
 */
static const struct drm_ioctl_desc psb_ioctls[] = {
	DRM_IOCTL_DEF_DRV(PB_BO_CREATE, poulsback_bo_create_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_BO_INFO, poulsback_bo_info_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_CONTEXT_CREATE, poulsback_context_create_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_CONTEXT_DESTROY, poulsback_context_destroy_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_SUBMIT, poulsback_submit_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_DISPLAY_INFO, poulsback_display_info_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_SUBMIT_2D, poulsback_submit_2d_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_CONTEXT_FENCE, poulsback_context_fence_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_VIDEO_INFO, poulsback_video_info_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_VIDEO_SUBMIT, poulsback_video_submit_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_BO_DISPLAY_WAIT, poulsback_bo_display_wait_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_BO_CODE_WRITE, poulsback_bo_code_write_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_BO_BUDGET, poulsback_bo_budget_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_GPU_INFO, poulsback_gpu_info_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PB_CONTEXT_STATUS, poulsback_context_status_ioctl, DRM_RENDER_ALLOW),
};

static int psb_do_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	spin_lock_init(&dev_priv->irqmask_lock);
	spin_lock_init(&dev_priv->poulsback_fifo_lock);
	mutex_init(&dev_priv->poulsback_island_lock);
	poulsback_sgx_reset(dev);
	return poulsback_epoch_bind(dev);
}

/* For what an unload leaves registered: the device's memory and the module's text stay until
 * reboot (psb_exit). */
static void psb_unload_keep(struct drm_device *dev)
{
	drm_dev_get(dev);
	__module_get(THIS_MODULE);
}

static void psb_driver_unload(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	bool video_released, engine_kept;

	/* Failed system restore retains the PM references and all hardware roots;
	 * after the PCI shutdown's teardown nothing is left to release. */
	if (READ_ONCE(dev_priv->poulsback_sleep_prepared) || dev_priv->poulsback_released)
		return;

	psb_lid_fini(dev_priv);

	/* First, on out_err as in the managed release:
	 * the engines' quiesce, power-down and free, while IRQs are installed so
	 * no SGX or MSVDX event arrives unowned (docs/internals/kernel/engine.md). */
	video_released = poulsback_video_unload(dev);
	poulsback_engine_unload(dev);
	/* HOLD is an intentional diagnostic retention until reboot, not recovery:
	 * an engine that keeps its claim, a decoder in HOLD (its space, buffers and
	 * video islands) or a held GEM object keeps the hardware and, but for a
	 * kexec, bus mastering. The second PCI enable outlives the managed one, which
	 * a detach's devres release ends: pcim_pin_device does nothing there before
	 * 6.12. */
	engine_kept = poulsback_epoch_close(dev) != 0;
	if (engine_kept || !video_released || psb_gem_retained(dev))
		WARN_ON(pci_enable_device(to_pci_dev(dev->dev)));
	if (dev_priv->poulsback_display_released)
		return;
	/* A decoder in HOLD or a held GEM object: all is kept, the interrupt handler too. */
	if (!video_released || psb_gem_retained(dev)) {
		psb_unload_keep(dev);
		return;
	}

	/* Close registration before inspecting roots. DRM refs retain managed
	 * CRTC/private storage; a display owner, or an overlay session or hold
	 * (its register page, window and images, which the engine may still
	 * fetch), keeps the manual GTT/MMIO/power and the display workqueue too:
	 * the unload then releases nothing. */
	if (poulsback_display_psb_source_retained(dev) || poulsback_overlay_retained(dev)) {
		psb_unload_keep(dev);
		return;
	}
	/* Before private MMIO/CRTC teardown, quiesce poll/vblank and drain IRQ. */
	if (dev->mode_config.num_crtc) {
		struct drm_crtc *crtc;
		drm_kms_helper_poll_fini(dev);
		drm_for_each_crtc(crtc, dev)
			drm_crtc_vblank_off(crtc);
	}
	psb_intel_opregion_disable_asle(dev);
	gma_irq_uninstall(dev);
	/* No ASLE work runs past here: it updates the backlight device. */
	psb_intel_opregion_asle_pause(dev);
	poulsback_hdmi_quiesce(dev);

	gma_backlight_exit(dev);
	psb_modeset_cleanup(dev);
	poulsback_display_psb_priority_fini(dev);
	poulsback_colour_fini();
	if (dev_priv->poulsback_display_wq) {
		destroy_workqueue(dev_priv->poulsback_display_wq);
		dev_priv->poulsback_display_wq = NULL;
	}

	psb_intel_opregion_fini(dev);
	/* The registers and GMBUS go below, but the connectors' buses stay
	 * registered until the DRM device's release. */
	gma_i2c_close(dev);
	/* Deleting an adapter waits for every open /dev/i2c-N. A reboot or kexec
	 * may leave their processes alive, so the PCI shutdown deletes none
	 * (here, GMBUS, the HDMI unit's DDC): their memory and code stay. */
	if (dev_priv->poulsback_shut_down) {
		psb_unload_keep(dev);
	} else {
		/* Poulsbo's LVDS backlight bus: its users (the backlight device
		 * and the ASLE work) went above; the connector's destroy leaves
		 * it registered. */
		gma_i2c_destroy(dev_priv->lvds_i2c_bus);
		dev_priv->lvds_i2c_bus = NULL;
	}

	/* An engine that refused its unload (an idle readout or free): the IRQ handler
	 * and what else the display side registered went above, through display
	 * registers only, and the chip teardown's i2c adapters (GMBUS, the HDMI
	 * unit's DDC) go here. The claim keeps the DRM device, so its connectors'
	 * adapters stay registered. The SGX keeps its claim, MMU, GTT, stolen memory,
	 * scratch page, islands and mappings until reboot (HOLD). */
	if (engine_kept) {
		if (dev_priv->chip_initialized) {
			poulsback_hdmi_teardown(dev);
			gma_intel_teardown_gmbus(dev);
		}
		dev_priv->poulsback_display_released = true;
		psb_unload_keep(dev);
		return;
	}

	poulsback_sgx_fini(dev);
	if (dev_priv->gem_initialized) {
		psb_gem_mm_fini(dev);
		dev_priv->gem_initialized = false;
	}
	if (dev_priv->gtt_initialized) {
		psb_gtt_fini(dev);
		dev_priv->gtt_initialized = false;
	}
	if (dev_priv->scratch_page) {
		/* Before the takeover the firmware's console stays bound and may
		 * still write through GTT entries that name this page (all of them
		 * after a failed stolen-memory setup): it is kept for the boot. */
		if (dev_priv->taken_over) {
			set_pages_wb(dev_priv->scratch_page, 1);
			__free_page(dev_priv->scratch_page);
		}
		dev_priv->scratch_page = NULL;
	}
	if (dev_priv->chip_initialized && dev_priv->ops->chip_teardown)
		dev_priv->ops->chip_teardown(dev);
	dev_priv->chip_initialized = false;

	/* Oak Trail without an aux display device aliases aux_reg to vdc_reg. */
	if (dev_priv->aux_reg && dev_priv->aux_reg != dev_priv->vdc_reg)
		iounmap(dev_priv->aux_reg);
	dev_priv->aux_reg = NULL;
	if (dev_priv->vdc_reg) {
		iounmap(dev_priv->vdc_reg);
		dev_priv->vdc_reg = NULL;
	}
	if (dev_priv->sgx_reg) {
		iounmap(dev_priv->sgx_reg);
		dev_priv->sgx_reg = NULL;
	}
	pci_dev_put(dev_priv->aux_pdev);
	pci_dev_put(dev_priv->lpc_pdev);

	/* Destroy VBT data */
	psb_intel_destroy_bios(dev);

	gma_power_uninit(dev);
	dev_priv->poulsback_released = true;
}

static void psb_device_release(void *data)
{
	struct drm_device *dev = data;

	psb_driver_unload(dev);
}

/* The way out of a device whose load lit the console, for a detach and for a
 * load or registration that fails after it: no poll or hotplug lights it
 * again, the CRTCs go off, which releases the connectors' state references,
 * and flip releases drain before REMOVE. The framebuffer unpins need the
 * source epoch's admission. */
static void psb_outputs_off(struct drm_device *dev)
{
	drm_kms_helper_poll_fini(dev);
	if (to_drm_psb_private(dev)->ops->hotplug_flush)
		to_drm_psb_private(dev)->ops->hotplug_flush(dev);
	drm_atomic_helper_shutdown(dev);
	poulsback_display_psb_drain(dev);
}

static int psb_driver_load(struct drm_device *dev, unsigned long flags)
{
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long resource_start;
	unsigned long irqflags;
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	struct gma_encoder *gma_encoder;
	int ret = -ENOMEM;

	/* initializing driver private data */

	dev_priv->ops = (struct psb_ops *)flags;

	pci_set_master(pdev);

	dev_priv->num_pipe = dev_priv->ops->pipes;

	resource_start = pci_resource_start(pdev, PSB_MMIO_RESOURCE);
	dev_priv->vdc_phys_start = resource_start;

	dev_priv->vdc_reg =
	    ioremap(resource_start + PSB_VDC_OFFSET, PSB_VDC_SIZE);
	if (!dev_priv->vdc_reg)
		goto out_err;

	dev_priv->sgx_reg = ioremap(resource_start + dev_priv->ops->sgx_offset,
							PSB_SGX_SIZE);
	if (!dev_priv->sgx_reg)
		goto out_err;

	dev_priv->gmbus_reg = dev_priv->vdc_reg;

	psb_intel_opregion_setup(dev);

	ret = dev_priv->ops->chip_setup(dev);
	if (ret)
		goto out_err;
	dev_priv->chip_initialized = true;

	/* Init OSPM support */
	gma_power_init(dev);

	ret = -ENOMEM;

	dev_priv->scratch_page = alloc_page(GFP_DMA32 | __GFP_ZERO);
	if (!dev_priv->scratch_page)
		goto out_err;

	set_pages_uc(dev_priv->scratch_page, 1);

	ret = psb_gtt_init(dev);
	if (ret)
		goto out_err;
	dev_priv->gtt_initialized = true;
	ret = psb_gem_mm_init(dev);
	if (ret)
		goto out_err;
	dev_priv->gem_initialized = true;
	oaktrail_sleep_note(dev);

	ret = poulsback_sgx_init(dev);
	if (ret)
		goto out_err;

	ret = psb_do_init(dev);
	if (ret)
		goto out_err;

	/* Display GTT was populated independently by psb_gem_mm_init(); SGX
	 * context0 stays empty from allocation (no stolen-memory alias). */
	/* SGX identity gate: a core that the engine does not know keeps its display unbound. */
	if (!poulsback_sgx_known(dev)) {
		ret = -EOPNOTSUPP;
		goto out_err;
	}
	/* The firmware's framebuffer (efifb, vesafb, simpledrm) and vgacon give
	 * way only here, once the load's checks passed: the chip setup and its
	 * VBT, the GTT and stolen memory, the SGX core's identity. A refusal
	 * before keeps their console (an initramfs passphrase prompt included).
	 * Nothing before writes a display pipe or plane; the GTT's takeover maps
	 * stolen memory again from entry 0 (psb_gem_mm_init), and an unwind
	 * restores the GTT control words. */
	ret = gma_remove_conflicting_framebuffers(pdev, &driver);
	if (ret)
		goto out_err;
	dev_priv->taken_over = true;

	poulsback_sgx_bases(dev);

	acpi_video_register();

	/* Setup vertical blanking handling */
	ret = drm_vblank_init(dev, dev_priv->num_pipe);
	if (ret)
		goto out_err;

	/*
	 * Install interrupt handlers prior to powering off SGX or else we will
	 * crash.
	 */
	dev_priv->vdc_irq_mask = 0;
	dev_priv->pipestat[0] = 0;
	dev_priv->pipestat[1] = 0;
	dev_priv->pipestat[2] = 0;
	spin_lock_irqsave(&dev_priv->irqmask_lock, irqflags);
	PSB_WVDC32(0xFFFFFFFF, PSB_HWSTAM);
	PSB_WVDC32(0x00000000, PSB_INT_ENABLE_R);
	PSB_WVDC32(0xFFFFFFFF, PSB_INT_MASK_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, irqflags);

	ret = gma_irq_install(dev);
	if (ret)
		goto out_err;

	dev->max_vblank_count = dev_priv->ops->max_vblank_count;

	poulsback_colour_init(dev);
	dev_priv->poulsback_display_wq =
		alloc_workqueue("poulsback-display", WQ_UNBOUND | WQ_HIGHPRI, 0);
	if (!dev_priv->poulsback_display_wq) {
		ret = -ENOMEM;
		goto out_err;
	}
	ret = psb_modeset_init(dev);
	if (ret)
		goto out_err;
	/* Before the backlight reprograms the panel's PWM and before the
	 * device registers: the console's setup turns the firmware's outputs
	 * off, and no client's commit may precede it. A GTT that the driver
	 * owns (HW-TNC-005) has no stolen memory for a console; from 6.6 on the
	 * client stays for the last close's display finish. */
	ret = psb_fbdev_setup(dev_priv);
	if (ret)
		goto out_err;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
	/* HW-TNC-013: the console's probe has marked the poll as running, and the
	 * core would start none. */
	if (IS_TNC(dev))
		dev->mode_config.poll_running = false;
#endif
	drm_kms_helper_poll_init(dev);

	/* Only add backlight support if we have LVDS or MIPI output */
	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		gma_encoder = gma_attached_encoder(connector);

		/* Tunnel Creek has no backlight hooks (HW-TNC-003). */
		if ((gma_encoder->type == INTEL_OUTPUT_LVDS ||
		     gma_encoder->type == INTEL_OUTPUT_MIPI) && dev_priv->ops->backlight_init) {
			ret = gma_backlight_init(dev);
			if (ret == 0) {
				acpi_video_register_backlight();
				gma_acpi_backlight_init(dev);
			} else {
				/* Not fatal: the panel keeps the firmware's level. */
				drm_warn(dev, "no backlight device (%d)\n", ret);
			}
			break;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	psb_intel_opregion_enable_asle(dev);

	ret = devm_add_action(dev->dev, psb_device_release, dev);
	if (!ret)
		return 0;
	psb_outputs_off(dev);

out_err:
	psb_driver_unload(dev);
	return ret;
}

static int psb_pci_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	struct drm_psb_private *dev_priv;
	struct drm_device *dev;
	int ret;

	/* Only pciidlist's devices bind, with its ops: driver_override offers
	 * any device with no ops, new_id any device with these ops. */
	ent = pci_match_id(pciidlist, pdev);
	if (!ent) {
		dev_warn(&pdev->dev, "refusing %04x:%04x: not in the device table\n",
			 pdev->vendor, pdev->device);
		return -ENODEV;
	}
	/* A retained prior owner still controls this function's hardware. */
	if (poulsback_epoch_pci_bound(pdev))
		return -EBUSY;

	/* The firmware's framebuffer stays until psb_driver_load's checks passed. */
	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	/* Every bus address of the display, SGX and MSVDX is 32 bits wide. */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	dev_priv = devm_drm_dev_alloc(&pdev->dev, &driver, struct drm_psb_private, dev);
	if (IS_ERR(dev_priv))
		return PTR_ERR(dev_priv);
	dev = &dev_priv->dev;

	pci_set_drvdata(pdev, dev);

	ret = psb_driver_load(dev, ent->driver_data);
	if (ret)
		return ret;

	ret = drm_dev_register(dev, ent->driver_data);
	if (ret) {
		psb_outputs_off(dev);
		return ret;
	}

	poulsback_colour_debugfs_init(dev);
	poulsback_video_debugfs_init(dev);
	drm_info(dev, "%s (poulsback)\n", dev_priv->ops->name);

	return 0;
}

static void psb_pci_detach(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct drm_psb_private *p = to_drm_psb_private(dev);

	psb_lid_fini(p);
	if (!READ_ONCE(p->poulsback_sleep_prepared))
		psb_outputs_off(dev);
	(void)poulsback_epoch_quiesce(dev, POULSBACK_EPOCH_REMOVE);
	/* Retained owners (HOLD, the executor's claim, a display source) keep
	 * PD/PT/cache/MMIO and module/device refs; unload decides. Unplug drains
	 * any physical operation SRCU without source/engine locks. No callback
	 * may resume after it. */
	drm_dev_unplug(dev);
}

static void psb_pci_remove(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);

	/* After the PCI shutdown the removal already ran. */
	if (!to_drm_psb_private(dev)->poulsback_shut_down)
		psb_pci_detach(pdev);
}

/* Reboot, kexec and power-off: the hardware goes to the platform as an unbind
 * (rmmod) leaves it: display off, engines idle and powered down, interrupts and
 * MSI off, the GTT control as found, no page directory in the BIF, Oak Trail
 * islands as the firmware handed them over; then no more DMA. A HOLD (a failed
 * system restore, held GEM objects, a lost engine, a decoder in HOLD) touches
 * nothing. With DRM files still open (kexec, a forced reboot) only the removal
 * runs: display off and the device unplugged, the hardware roots kept for the
 * open files. A teardown the unload refuses keeps bus mastering on, but for a kexec. */
static void psb_pci_shutdown(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct drm_psb_private *p;
	int open;

	if (!dev)
		return;
	p = to_drm_psb_private(dev);
	if (p->poulsback_shut_down)
		return;
	p->poulsback_shut_down = true;
	if (READ_ONCE(p->poulsback_sleep_prepared) || psb_gem_retained(dev) ||
	    poulsback_engine_lost(dev) || poulsback_video_held(dev)) {
		drm_info(dev, "shutdown: hardware retained (HOLD)\n");
		return;
	}
	open = atomic_read(&dev->open_count);
	psb_pci_detach(pdev);
	if (open) {
		drm_info(dev, "shutdown: hardware retained, %d file(s) open\n", open);
		return;
	}
	psb_driver_unload(dev);
	if (p->poulsback_released)
		pci_clear_master(pdev);
	drm_info(dev, "shutdown: hardware %s\n", p->poulsback_released ? "released" : "retained");
}

static const struct dev_pm_ops psb_pm_ops = {
	.prepare = gma_system_prepare,
	.complete = gma_system_complete,
	.suspend = gma_system_suspend,
	.resume = gma_system_resume,
	.freeze = gma_system_freeze,
	.thaw = gma_system_resume,
	.poweroff = gma_system_poweroff,
	.restore = gma_system_restore,
};

static const struct file_operations psb_gem_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.mmap = drm_gem_mmap,
	.poll = drm_poll,
	.read = drm_read,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	.fop_flags = FOP_UNSIGNED_OFFSET,
#endif
};

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
/* fbdev's mode first, then each pipe's display finish (docs/internals/kernel/display.md).
 * A pipe something outside the driver reprogrammed makes that mode a full mode
 * set (poulsback_display_psb_plane_audit). From 6.6 on fbdev.c's client does it. */
static void psb_lastclose(struct drm_device *dev)
{
	if (gma_display_get(dev))
		return;
	poulsback_display_psb_plane_audit(dev);
	drm_fb_helper_lastclose(dev);
	poulsback_display_psb_finish(dev);
	gma_display_put(dev);
}
#endif

/* A new master's first commit is a full mode set on a pipe something outside
 * the driver reprogrammed while no client held it (poulsback_display_psb_plane_audit). */
static void psb_master_set(struct drm_device *dev, struct drm_file *file, bool from_open)
{
	if (gma_display_get(dev))
		return;
	poulsback_display_psb_plane_audit(dev);
	gma_display_put(dev);
}

/* The master's drop: the overlay's display island cycle (Oak Trail). */
static void psb_master_drop(struct drm_device *dev, struct drm_file *file)
{
	poulsback_overlay_master_drop(dev);
}

/* The file's own state, then the overlay's defaults if it was the last
 * master (poulsback_overlay_master_gone). */
static void psb_postclose(struct drm_device *dev, struct drm_file *file)
{
	poulsback_file_close(dev, file);
	poulsback_overlay_master_gone(dev, file);
}

static struct drm_driver driver = {
	.driver_features = DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_GEM | DRIVER_SYNCOBJ |
			   DRIVER_RENDER,
	.open = poulsback_file_open,
	.postclose = psb_postclose,
	.master_set = psb_master_set,
	.master_drop = psb_master_drop,
	.debugfs_init = poulsback_display_debugfs_init,
	/* PRIME through DRM's helpers: BOs and page-backed gma500 objects export
	 * (psb_gem_export), imports resolve only this device's own dma-bufs. */
	.gem_prime_import = poulsback_prime_import,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
	.prime_handle_to_fd = drm_gem_prime_handle_to_fd,
	.prime_fd_to_handle = drm_gem_prime_fd_to_handle,
	.gem_prime_mmap = drm_gem_prime_mmap,
	.lastclose = psb_lastclose,
#endif

	.num_ioctls = ARRAY_SIZE(psb_ioctls),

	.dumb_create = psb_gem_dumb_create,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
	.fbdev_probe = psb_fbdev_driver_fbdev_probe,
#endif
	.ioctls = psb_ioctls,
	.fops = &psb_gem_fops,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
	.date = DRIVER_DATE,
#endif
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
	.patchlevel = DRIVER_PATCHLEVEL
};

static struct pci_driver psb_pci_driver = {
	.name = DRIVER_NAME,
	.id_table = pciidlist,
	.probe = psb_pci_probe,
	.remove = psb_pci_remove,
	.shutdown = psb_pci_shutdown,
	.driver.pm = &psb_pm_ops,
	/* The claimed SGX has no ordinary unbind/rebind contract. */
	.driver.suppress_bind_attrs = true,
};

static int __init psb_init(void)
{
	int ret;
	if (drm_firmware_drivers_only())
		return -ENODEV;

	ret = poulsback_diag_start();
	if (ret)
		return ret;
	poulsback_metrics_start();
	poulsback_cpu_power_control_start();
	ret = gma_pm_notifier_register();
	if (ret)
		goto stop;
	ret = pci_register_driver(&psb_pci_driver);
	if (!ret)
		return 0;
	gma_pm_notifier_unregister();
stop:
	poulsback_cpu_power_control_stop();
	poulsback_metrics_stop();
	poulsback_diag_stop();
	return ret;
}

static void __exit psb_exit(void)
{
	pci_unregister_driver(&psb_pci_driver);
	gma_pm_notifier_unregister();
	/* A fence's RCU free drops the module reference that kept this module's
	 * text alive (the engine's fences): every pending callback returns
	 * before the text goes. */
	rcu_barrier();
	/* The kernel frees the text once this returns, whatever reference was taken since
	 * it began: a HOLD in the unload left an interrupt handler or adapters registered.
	 * So it does not return. No lock is held here, a restart goes its usual way. */
	if (module_refcount(THIS_MODULE) >= 0) { /* -1: no reference, on its way out */
		pr_err("poulsback: hardware kept at the unload: the module stays, rmmod does not return; restart the machine\n");
		for (;;)
			schedule_timeout_idle(MAX_SCHEDULE_TIMEOUT);
	}
	poulsback_colour_fini();
	poulsback_cpu_power_control_stop();
	poulsback_metrics_stop();
	poulsback_diag_stop();
}

late_initcall(psb_init);
module_exit(psb_exit);

MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
