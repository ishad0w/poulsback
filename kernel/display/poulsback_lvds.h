/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2006-2007 Intel Corporation
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The panel's power, scaling mode and connector properties. */
#ifndef POULSBACK_LVDS_H
#define POULSBACK_LVDS_H

#include "poulsback_compat.h"
#include <linux/types.h>

struct drm_atomic_state;
struct drm_connector;
struct drm_connector_state;
struct drm_device;
struct drm_display_mode;
struct drm_property;

/* Polls until the panel's power sequencer reports ON: -ETIMEDOUT after 5000 polls,
 * -EIO for a status that reads as all ones. */
int psb_intel_lvds_wait_power(struct drm_device *dev, bool on);
/* Gives a panel whose firmware set no backlight-on delay one of 250 ms. */
void psb_intel_lvds_light_on_delay(struct drm_device *dev);
bool psb_intel_lvds_dpms_on(struct drm_device *dev);
/* Full aspect: ADJUSTED, the panel's timings, shrinks to MODE's picture. */
void psb_intel_lvds_keep_aspect(const struct drm_display_mode *mode,
				struct drm_display_mode *adjusted);
/* Center: ADJUSTED, the panel's timings, shrinks to MODE itself. */
void psb_intel_lvds_center(const struct drm_display_mode *mode, struct drm_display_mode *adjusted);
/* The connector's callbacks, Oak Trail's panel included. */
int psb_intel_lvds_connector_atomic_check(struct drm_connector *connector,
					  struct drm_atomic_state *state);
int psb_intel_lvds_atomic_set_property(struct drm_connector *connector,
				       struct drm_connector_state *state,
				       struct drm_property *property, u64 value);
int psb_intel_lvds_apply(struct drm_connector *connector, struct drm_property *property, u64 value);

#endif
