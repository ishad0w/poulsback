/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2006-2011 Intel Corporation
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* A connector's state with the driver's own property values. */
#ifndef POULSBACK_CONNECTOR_H
#define POULSBACK_CONNECTOR_H

#include "poulsback_compat.h"
#include <linux/types.h>

#include <drm/drm_connector.h>

struct drm_atomic_state;
struct drm_property;

/* A connector's state with the driver's own property values a commit sets:
 * slot i of the object's property list where bit i of set is; the others
 * are the object's store. The commit applies them before its state swap
 * (gma_connector_apply), so a TEST_ONLY or refused commit, and a property the
 * hardware refused, leave the store as it was. */
struct gma_connector_state {
	struct drm_connector_state base;
	DECLARE_BITMAP(set, DRM_OBJECT_MAX_PROPERTY);
	u64 values[DRM_OBJECT_MAX_PROPERTY];
	/* The slots the commit's apply wrote, with their store values before:
	 * a later refusal in the commit puts them back. */
	DECLARE_BITMAP(applied, DRM_OBJECT_MAX_PROPERTY);
	u64 undo[DRM_OBJECT_MAX_PROPERTY];
};
#define to_gma_connector_state(x) container_of(x, struct gma_connector_state, base)

/* The property's committed value in the store; NULL when the connector has no such property. */
u64 *gma_connector_property(struct drm_connector *connector, struct drm_property *property);
int gma_connector_atomic_get_property(struct drm_connector *connector,
				      const struct drm_connector_state *state,
				      struct drm_property *property, u64 *val);
int gma_connector_atomic_set_value(struct drm_connector *connector,
				   struct drm_connector_state *state, struct drm_property *property,
				   u64 val);
void gma_connector_reset(struct drm_connector *connector);
struct drm_connector_state *gma_connector_duplicate_state(struct drm_connector *connector);
void gma_connector_destroy_state(struct drm_connector *connector,
				 struct drm_connector_state *state);
int gma_connector_apply(struct drm_atomic_state *state);
void gma_connector_unapply(struct drm_atomic_state *state);

#endif
