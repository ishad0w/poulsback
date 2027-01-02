// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2006-2007 Intel Corporation
 *
 * Authors:
 *	Eric Anholt <eric@anholt.net>
 *	Dave Airlie <airlied@linux.ie>
 *	Jesse Barnes <jesse.barnes@intel.com>
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The panel: its power, its scaling mode and its connector's properties
 * (docs/internals/kernel/display.md). */
#include "poulsback_lvds.h"

#include <linux/delay.h>

#include <drm/drm_atomic.h>
#include <drm/drm_print.h>

#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

int psb_intel_lvds_wait_power(struct drm_device *dev, bool on)
{
	u32 pp_status;
	unsigned int ms;
	int ret = -ETIMEDOUT;

	/* Allow the panel delays and power cycle, up to ~3 s in the known
	 * VBTs (LOOX U/C50N, cycle field 0x1e). */
	for (ms = 0;; ms++) {
		pp_status = REG_READ(PP_STATUS);
		if (pp_status == U32_MAX) {
			ret = -EIO;
			break;
		}
		if (!!(pp_status & PP_ON) == on)
			return 0;
		if (ms == 5000)
			break;
		usleep_range(1000, 2000);
	}
	dev_err(dev->dev, "panel power %s: PP_STATUS 0x%08x\n", on ? "on" : "off", pp_status);
	return ret;
}

#define PSB_LVDS_LIGHT_ON_DELAY 2500 /* 250 ms, in units of 100 us */

/* With a backlight-on delay of zero the sequencer lights the panel with its
 * power, and a panel that starts white flashes at every power on. A delay that
 * the firmware set stays. The delays take a write only under PP_CONTROL's key. */
void psb_intel_lvds_light_on_delay(struct drm_device *dev)
{
	u32 control = REG_READ(PP_CONTROL);
	u32 delays = REG_READ(LVDSPP_ON);

	if (delays & PANEL_LIGHT_ON_DELAY_MASK)
		return;
	REG_WRITE(PP_CONTROL, (control & ~PANEL_UNLOCK_MASK) | PANEL_UNLOCK_REGS);
	REG_WRITE(LVDSPP_ON, delays | PSB_LVDS_LIGHT_ON_DELAY);
	REG_WRITE(PP_CONTROL, control);
}

/* Whether the panel's DPMS is on: the CRTC routed to it lit it. The caller
 * holds the modeset locks, under which blocking commits write the routing and
 * panel_dpms. */
bool psb_intel_lvds_dpms_on(struct drm_device *dev)
{
	struct drm_encoder *encoder;

	drm_for_each_encoder(encoder, dev)
	{
		if (to_gma_encoder(encoder)->type == INTEL_OUTPUT_LVDS)
			return encoder->crtc &&
			       to_gma_crtc(encoder->crtc)->panel_dpms == DRM_MODE_DPMS_ON;
	}
	return false;
}

/* One axis of a picture centred in the panel: the active area of *DISPLAY pixels
 * shrinks to SIZE between two borders. The one after the picture is rounded up to
 * a multiple of STEP (1 or 2) pixels, the one before it takes the rest. Blank and
 * sync keep their widths after the first of them, and the total stays. A picture
 * less than two pixels smaller than the panel keeps the panel's timings. */
static void psb_intel_lvds_centre(int size, int step, u16 *display, u16 *blank_start,
				  u16 *blank_end, u16 *sync_start, u16 *sync_end)
{
	int border = (*display - size + 1) / 2;
	int blank = *blank_end - *blank_start;
	int sync = *sync_end - *sync_start;

	if (size + 2 > *display)
		return;
	border += border % step;
	*display = size;
	*blank_start = size + border;
	*blank_end = *blank_start + blank;
	*sync_start = *blank_start + (blank - sync + 1) / 2;
	*sync_end = *sync_start + sync;
}

/* The picture's width, or its height, on the panel. */
static void psb_intel_lvds_centre_width(int size, struct drm_display_mode *adjusted)
{
	psb_intel_lvds_centre(size, 2, &adjusted->crtc_hdisplay, &adjusted->crtc_hblank_start,
			      &adjusted->crtc_hblank_end, &adjusted->crtc_hsync_start,
			      &adjusted->crtc_hsync_end);
}

static void psb_intel_lvds_centre_height(int size, struct drm_display_mode *adjusted)
{
	psb_intel_lvds_centre(size, 1, &adjusted->crtc_vdisplay, &adjusted->crtc_vblank_start,
			      &adjusted->crtc_vblank_end, &adjusted->crtc_vsync_start,
			      &adjusted->crtc_vsync_end);
}

/* Full aspect on Poulsbo: the active area shrinks to MODE's picture, centred
 * between borders of the border colour (LVDS border bit, psb_intel_crtc_program).
 * The panel fitter scales the pipe's source to that active area with the
 * auto-scaling word Full writes (psb_intel_lvds_mode_set). A MODE narrower than
 * the panel's aspect (pillarbox) keeps the panel's height, and its right border
 * is even. A wider one (letterbox) keeps the panel's width: the frame period does not
 * change, but the vblank starts one border earlier in the panel's scan (the
 * scanout position reads these timings). */
void psb_intel_lvds_keep_aspect(const struct drm_display_mode *mode,
				struct drm_display_mode *adjusted)
{
	int width = mode->hdisplay * adjusted->crtc_vdisplay;
	int height = mode->vdisplay * adjusted->crtc_hdisplay;

	if (width < height)
		psb_intel_lvds_centre_width(width / mode->vdisplay, adjusted);
	else
		psb_intel_lvds_centre_height(height / mode->hdisplay, adjusted);
}

/* Center on Cedarview: the active area is MODE's picture, one pixel for one, so
 * the fitter stays off, but for a side one pixel short of the panel's, which
 * stays the panel's (gma_lvds_fitter). As for Full aspect the blank starts one
 * border earlier. */
void psb_intel_lvds_center(const struct drm_display_mode *mode, struct drm_display_mode *adjusted)
{
	psb_intel_lvds_centre_width(mode->hdisplay, adjusted);
	psb_intel_lvds_centre_height(mode->vdisplay, adjusted);
}

/* A new scaling mode reaches the panel at a mode set: a changed value on a
 * panel whose enabled CRTC shows a mode other than the panel's makes the
 * commit a mode set of that pipe, whose encoder check takes the value. A
 * native mode, whose timings no scaling mode changes, and the backlight need
 * none. */
int psb_intel_lvds_connector_atomic_check(struct drm_connector *connector,
					  struct drm_atomic_state *state)
{
	struct drm_connector_state *new_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_property *scaling = connector->dev->mode_config.scaling_mode_property;
	struct psb_intel_mode_device *mode_dev = &to_drm_psb_private(connector->dev)->mode_dev;
	const struct drm_display_mode *panel =
		gma_attached_encoder(connector)->type == INTEL_OUTPUT_MIPI2
			? mode_dev->panel_fixed_mode2
			: mode_dev->panel_fixed_mode;
	struct drm_crtc_state *crtc_state;
	u64 value;

	if (!new_state->crtc || !panel)
		return 0;
	gma_connector_atomic_get_property(connector, new_state, scaling, &value);
	if (value == *gma_connector_property(connector, scaling))
		return 0;
	crtc_state = drm_atomic_get_crtc_state(state, new_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);
	if (crtc_state->enable && (crtc_state->mode.hdisplay != panel->hdisplay ||
				   crtc_state->mode.vdisplay != panel->vdisplay))
		crtc_state->mode_changed = true;
	return 0;
}

/* The connector's properties under the atomic core: a scaling mode (a mode
 * set's: psb_intel_lvds_fixup, Oak Trail's mode sets) or the backlight, in the
 * commit's state; the commit, before its state swap, stores both and sets the
 * backlight (psb_intel_lvds_apply). Takes every scaling mode that
 * psb_create_scaling_property lists. */
int psb_intel_lvds_atomic_set_property(struct drm_connector *connector,
				       struct drm_connector_state *state,
				       struct drm_property *property, u64 value)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(connector->dev);

	if (property == connector->dev->mode_config.scaling_mode_property) {
		if (value != DRM_MODE_SCALE_FULLSCREEN && value != DRM_MODE_SCALE_NO_SCALE &&
		    value != DRM_MODE_SCALE_ASPECT)
			return -EINVAL;
	} else if (property != dev_priv->backlight_property) {
		return -EINVAL;
	}
	return gma_connector_atomic_set_value(connector, state, property, value);
}

int psb_intel_lvds_apply(struct drm_connector *connector, struct drm_property *property, u64 value)
{
	if (property == to_drm_psb_private(connector->dev)->backlight_property)
		gma_backlight_set(connector->dev, value);
	return 0;
}
