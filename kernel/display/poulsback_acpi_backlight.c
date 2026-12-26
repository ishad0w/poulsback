// SPDX-License-Identifier: GPL-2.0-only
/*
 * GMA500 Backlight Interface
 *
 * Copyright (c) 2009-2011, Intel Corporation.
 *
 * Authors: Eric Knopp
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The panel's backlight through ACPI: the firmware's power switch, and a backlight
 * device where ACPI video registers none. */
#include "poulsback_acpi_backlight.h"

#include <linux/acpi.h>
#include <linux/backlight.h>
#include <linux/slab.h>
#include <linux/uuid.h>
#include <acpi/video.h>
#include <drm/drm_print.h>

#include "power.h"
#include "psb_drv.h"

#ifdef CONFIG_ACPI
/*
 * Fujitsu Q550/C's GFX0._DSM cuts backlight power through LBKC (SBOF): _BCM
 * only accepts 1..100 and _DSS is a no-op, so DPMS off otherwise leaves the
 * backlight lit behind a blanked panel.
 */
static const guid_t gma_fujitsu_bl_dsm_guid =
	GUID_INIT(0xe85957a3, 0x0dbe, 0x45c5, 0x9f, 0x36, 0xa6, 0x52, 0x29, 0x03, 0xb5, 0x7e);

bool gma_acpi_backlight_power(struct drm_device *dev, bool on)
{
	struct acpi_device *gpu = ACPI_COMPANION(dev->dev);
	union acpi_object arg = {
		.integer =
			{
				.type = ACPI_TYPE_INTEGER,
				.value = on ? 1 : 0,
			},
	};
	union acpi_object *obj;
	bool ok;

	if (!gpu || !acpi_check_dsm(gpu->handle, &gma_fujitsu_bl_dsm_guid, 1, BIT(1)))
		return false;
	obj = acpi_evaluate_dsm(gpu->handle, &gma_fujitsu_bl_dsm_guid, 1, 1, &arg);
	if (!obj)
		return false;
	ok = obj->type == ACPI_TYPE_INTEGER && obj->integer.value == 0;
	ACPI_FREE(obj);
	return ok;
}
#else
bool gma_acpi_backlight_power(struct drm_device *dev, bool on)
{
	return false;
}
#endif

#if defined(CONFIG_ACPI) && defined(CONFIG_BACKLIGHT_CLASS_DEVICE)
/*
 * Firmware brightness through the internal panel's ACPI methods, for a machine
 * whose ACPI video owns the backlight but registered no device for the panel:
 * the Q550/C's _DOD never lists LCD_, so ACPI video skips it, while its _BCM
 * sets the brightness through the EC (HW-GMA600-005). The panel's node is the
 * child of the GPU's whose _ADR display type (bits 11:8) is 4, internal, with
 * _BCL and _BCM; the levels are ACPI video's reading of _BCL, past its AC and
 * battery entries, and brightness N is the N-th lowest.
 */
#define GMA_ACPI_FIRST_LEVEL 2

struct gma_acpi_backlight {
	struct drm_device *dev;
	acpi_handle panel;
	struct acpi_video_device_brightness *br;
};

static int gma_acpi_find_panel(struct acpi_device *adev, void *data)
{
	unsigned long long adr;

	if (ACPI_FAILURE(acpi_evaluate_integer(adev->handle, "_ADR", NULL, &adr)) ||
	    ((adr >> 8) & 0xf) != 4 || !acpi_has_method(adev->handle, "_BCM") ||
	    !acpi_has_method(adev->handle, "_BCL"))
		return 0;
	*(struct acpi_device **)data = adev;
	return 1;
}

/* _BQC's level as a brightness, or -1. */
static int gma_acpi_backlight_query(struct gma_acpi_backlight *bl)
{
	unsigned long long level;
	int i;

	if (ACPI_FAILURE(acpi_evaluate_integer(bl->panel, "_BQC", NULL, &level)))
		return -1;
	for (i = GMA_ACPI_FIRST_LEVEL; i < bl->br->count; i++)
		if (bl->br->levels[i] == level)
			return i - GMA_ACPI_FIRST_LEVEL;
	return -1;
}

static int gma_acpi_backlight_get(struct backlight_device *bd)
{
	struct gma_acpi_backlight *bl = bl_get_data(bd);
	int i = gma_display_get(bl->dev);

	if (i)
		return i;
	i = gma_acpi_backlight_query(bl);
	gma_display_put(bl->dev);
	return i < 0 ? bd->props.brightness : i;
}

static int gma_acpi_backlight_update(struct backlight_device *bd)
{
	struct gma_acpi_backlight *bl = bl_get_data(bd);
	int level, ret = gma_display_get(bl->dev);

	if (ret)
		return ret;
	if (backlight_is_blank(bd)) {
		if (gma_acpi_backlight_power(bl->dev, false))
			goto out;
	} else if (to_drm_psb_private(bl->dev)->is_lvds_on) {
		gma_acpi_backlight_power(bl->dev, true);
	}
	level = bl->br->levels[GMA_ACPI_FIRST_LEVEL + backlight_get_brightness(bd)];
	if (ACPI_FAILURE(acpi_execute_simple_method(bl->panel, "_BCM", level)))
		ret = -EIO;
out:
	gma_display_put(bl->dev);
	return ret;
}

static const struct backlight_ops gma_acpi_backlight_ops = {
	.get_brightness = gma_acpi_backlight_get,
	.update_status = gma_acpi_backlight_update,
};

static void gma_acpi_backlight_free(struct gma_acpi_backlight *bl)
{
	if (bl->br)
		kfree(bl->br->levels);
	kfree(bl->br);
	kfree(bl);
}

void gma_acpi_backlight_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct acpi_device *gpu = ACPI_COMPANION(dev->dev), *panel = NULL;
	struct backlight_properties props = {.type = BACKLIGHT_FIRMWARE};
	struct gma_acpi_backlight *bl;
	struct backlight_device *bd;
	int i;

	if (!gpu || dev_priv->backlight_device ||
	    acpi_video_get_backlight_type() != acpi_backlight_video ||
	    backlight_device_get_by_type(BACKLIGHT_FIRMWARE))
		return;
	acpi_dev_for_each_child(gpu, gma_acpi_find_panel, &panel);
	bl = panel ? kzalloc(sizeof(*bl), GFP_KERNEL) : NULL;
	if (!bl)
		return;
	bl->dev = dev;
	bl->panel = panel->handle;
	if (acpi_video_get_levels(panel, &bl->br, NULL) ||
	    bl->br->count <= GMA_ACPI_FIRST_LEVEL + 1) {
		gma_acpi_backlight_free(bl);
		return;
	}
	props.max_brightness = bl->br->count - GMA_ACPI_FIRST_LEVEL - 1;
	i = gma_acpi_backlight_query(bl);
	props.brightness = i < 0 ? props.max_brightness : i;
	bd = backlight_device_register("poulsback-acpi", dev->dev, bl, &gma_acpi_backlight_ops,
				       &props);
	if (IS_ERR(bd)) {
		gma_acpi_backlight_free(bl);
		return;
	}
	dev_priv->acpi_backlight = bd;
	drm_info(dev, "ACPI video registered no panel backlight: %s's _BCM, %d levels\n",
		 acpi_device_bid(panel), props.max_brightness + 1);
}

/* The firmware's cold boot before a hibernation image's restore forgot the level. */
void gma_acpi_backlight_restore(struct drm_device *dev)
{
	struct backlight_device *bd = to_drm_psb_private(dev)->acpi_backlight;

	if (bd)
		backlight_update_status(bd);
}

void gma_acpi_backlight_exit(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	if (dev_priv->acpi_backlight) {
		struct gma_acpi_backlight *bl = bl_get_data(dev_priv->acpi_backlight);

		backlight_device_unregister(dev_priv->acpi_backlight);
		dev_priv->acpi_backlight = NULL;
		gma_acpi_backlight_free(bl);
	}
}
#else
void gma_acpi_backlight_init(struct drm_device *dev)
{
}

void gma_acpi_backlight_restore(struct drm_device *dev)
{
}

void gma_acpi_backlight_exit(struct drm_device *dev)
{
}
#endif
