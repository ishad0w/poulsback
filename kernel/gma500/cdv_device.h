/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright © 2011 Intel Corporation
 */

#ifndef _CDV_DEVICE_H_
#define _CDV_DEVICE_H_

#include <linux/types.h>

#include <drm/drm_modes.h>

struct drm_connector;
struct drm_connector_funcs;
struct drm_connector_helper_funcs;
struct drm_connector_state;
struct drm_crtc;
struct drm_crtc_helper_funcs;
struct drm_crtc_state;
struct drm_device;
struct drm_encoder;
struct drm_encoder_helper_funcs;

/* A connector on its own DDC bus with its one encoder (cdv_output_init) */
struct cdv_output {
	u32 ddc_reg;
	const char *ddc_name;
	int type;			/* INTEL_OUTPUT_x */
	int connector_type, encoder_type; /* DRM's */
	const struct drm_connector_funcs *connector_funcs;
	const struct drm_encoder_helper_funcs *encoder_helper_funcs;
};

/* cdv_device.c */
struct gma_encoder *cdv_output_create(struct drm_device *dev, const struct cdv_output *output,
				      void *priv);
void cdv_output_destroy(struct drm_connector *connector);
enum drm_mode_status cdv_output_mode_valid(const struct drm_display_mode *mode, int max_clock);
int cdv_output_atomic_check(struct drm_encoder *encoder, struct drm_crtc_state *crtc_state,
			    struct drm_connector_state *conn_state);

/* cdv_intel_display.c */
extern const struct drm_crtc_helper_funcs cdv_intel_helper_funcs;
extern const struct gma_clock_funcs cdv_clock_funcs;
void cdv_update_wm(struct drm_device *dev, struct drm_crtc *crtc);
void cdv_lit_panel_report(struct drm_device *dev);
struct drm_display_mode *cdv_lit_panel_mode(struct drm_device *dev, struct drm_crtc *crtc);

/* cdv_intel_crt.c, cdv_intel_hdmi.c */
void cdv_intel_crt_init(struct drm_device *dev);
void cdv_hdmi_init(struct drm_device *dev, u32 reg);

#endif
