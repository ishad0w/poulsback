/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The Oak Trail HDMI output: the HDMI function (8086:080d) and pipe B. */
#ifndef POULSBACK_HDMI_H
#define POULSBACK_HDMI_H

#include <linux/types.h>

struct drm_crtc;
struct drm_crtc_state;
struct drm_device;
struct drm_display_mode;
struct drm_framebuffer;

/* Without the function there is no HDMI output, which is not an error. */
int poulsback_hdmi_setup(struct drm_device *dev);
void poulsback_hdmi_output_init(struct drm_device *dev);
int poulsback_hdmi_crtc_mode_set(struct drm_crtc *crtc, struct drm_display_mode *mode,
				 struct drm_display_mode *adjusted, int x, int y,
				 struct drm_framebuffer *old_fb);
void poulsback_hdmi_crtc_dpms(struct drm_crtc *crtc, int mode);
void poulsback_hdmi_pipe_stop(struct drm_device *dev);
bool poulsback_hdmi_pipe_held(struct drm_crtc *crtc, const struct drm_crtc_state *cs);
int poulsback_hdmi_hotplug(struct drm_device *dev);
void poulsback_hdmi_hotplug_enable(struct drm_device *dev, bool on);
void poulsback_hdmi_hotplug_flush(struct drm_device *dev);
void poulsback_hdmi_sleep(struct drm_device *dev, bool sleep);
int poulsback_hdmi_cycle(struct drm_device *dev, bool begin);
void poulsback_hdmi_reprobe(struct drm_device *dev);
void poulsback_hdmi_quiesce(struct drm_device *dev);
void poulsback_hdmi_teardown(struct drm_device *dev);

#endif
