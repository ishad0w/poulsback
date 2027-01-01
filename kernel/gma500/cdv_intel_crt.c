/*
 * Copyright © 2006-2007 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *	Eric Anholt <eric@anholt.net>
 */

#include <linux/delay.h>
#include <linux/iopoll.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_modeset_helper_vtables.h>

#include "cdv_device.h"
#include "poulsback_connector.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

static void cdv_intel_crt_dpms(struct drm_encoder *encoder, int mode)
{
	struct drm_device *dev = encoder->dev;
	u32 temp;

	temp = REG_READ(ADPA);
	temp &= ~(ADPA_HSYNC_CNTL_DISABLE | ADPA_VSYNC_CNTL_DISABLE | ADPA_DAC_ENABLE);
	if (mode == DRM_MODE_DPMS_ON)
		temp |= ADPA_DAC_ENABLE;
	else
		temp |= ADPA_HSYNC_CNTL_DISABLE | ADPA_VSYNC_CNTL_DISABLE;
	REG_WRITE(ADPA, temp);
}

static enum drm_mode_status cdv_intel_crt_mode_valid(struct drm_encoder *encoder,
						     const struct drm_display_mode *mode)
{
	return cdv_output_mode_valid(mode, 355000);
}

static void cdv_intel_crt_mode_set(struct drm_encoder *encoder,
				   struct drm_display_mode *mode,
				   struct drm_display_mode *adjusted_mode)
{
	struct drm_device *dev = encoder->dev;
	u32 adpa = to_gma_crtc(encoder->crtc)->pipe ? ADPA_PIPE_B_SELECT : ADPA_PIPE_A_SELECT;

	if (adjusted_mode->flags & DRM_MODE_FLAG_PHSYNC)
		adpa |= ADPA_HSYNC_ACTIVE_HIGH;
	if (adjusted_mode->flags & DRM_MODE_FLAG_PVSYNC)
		adpa |= ADPA_VSYNC_ACTIVE_HIGH;
	REG_WRITE(ADPA, adpa);
}

/*
 * Uses CRT_HOTPLUG_EN and CRT_HOTPLUG_STAT to detect CRT presence.
 */
static enum drm_connector_status cdv_intel_crt_detect(struct drm_connector *connector, bool force)
{
	struct drm_device *dev = connector->dev;
	enum drm_connector_status status = connector_status_disconnected;
	u32 orig, hotplug_en, temp;
	int i;

	if (gma_display_get(dev))
		return connector_status_unknown;

	orig = REG_READ(PORT_HOTPLUG_EN);
	hotplug_en = (orig & ~CRT_HOTPLUG_DETECT_MASK) | CRT_HOTPLUG_FORCE_DETECT |
		     CRT_HOTPLUG_ACTIVATION_PERIOD_64 | CRT_HOTPLUG_VOLTAGE_COMPARE_50;

	/*
	 * On Cedarview the CRT detect sequence needs to be done twice
	 * to get a reliable result.
	 */
	for (i = 0; i < 2; i++) {
		REG_WRITE(PORT_HOTPLUG_EN, hotplug_en);
		/* FORCE_DETECT goes off at the end; a timeout keeps the last result. */
		read_poll_timeout(REGISTER_READ, temp, !(temp & CRT_HOTPLUG_FORCE_DETECT),
				  1000, 1000000, false, dev, PORT_HOTPLUG_EN);
	}

	if ((REG_READ(PORT_HOTPLUG_STAT) & CRT_HOTPLUG_MONITOR_MASK) != CRT_HOTPLUG_MONITOR_NONE)
		status = connector_status_connected;

	/* clear the interrupt we just generated, if any */
	REG_WRITE(PORT_HOTPLUG_STAT, CRT_HOTPLUG_INT_STATUS);

	/* and put the bits back */
	REG_WRITE(PORT_HOTPLUG_EN, orig);
	gma_display_put(dev);
	return status;
}

static const struct drm_encoder_helper_funcs cdv_intel_crt_helper_funcs = {
	.dpms = cdv_intel_crt_dpms,
	.mode_valid = cdv_intel_crt_mode_valid,
	.atomic_check = cdv_output_atomic_check,
	.prepare = gma_encoder_prepare,
	.commit = gma_encoder_commit,
	.mode_set = cdv_intel_crt_mode_set,
};

static const struct drm_connector_funcs cdv_intel_crt_connector_funcs = {
	.dpms = drm_helper_connector_dpms,
	.detect = cdv_intel_crt_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = cdv_output_destroy,
	.reset = gma_connector_reset,
	.atomic_duplicate_state = gma_connector_duplicate_state,
	.atomic_destroy_state = gma_connector_destroy_state,
};

void cdv_intel_crt_init(struct drm_device *dev)
{
	static const struct cdv_output crt = {
		.ddc_reg = GPIOA,
		.ddc_name = "CRTDDC_A",
		.type = INTEL_OUTPUT_ANALOG,
		.connector_type = DRM_MODE_CONNECTOR_VGA,
		.encoder_type = DRM_MODE_ENCODER_DAC,
		.connector_funcs = &cdv_intel_crt_connector_funcs,
		.encoder_helper_funcs = &cdv_intel_crt_helper_funcs,
	};

	cdv_output_create(dev, &crt, NULL);
}
