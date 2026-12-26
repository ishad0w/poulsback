// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2006-2011 Intel Corporation
 *
 * Authors:
 *	Eric Anholt <eric@anholt.net>
 *	Patrik Jakobsson <patrik.r.jakobsson@gmail.com>
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The connectors' state: the driver's own properties, staged by a commit and applied
 * before its state swap (docs/internals/kernel/display.md, Connector properties). */
#include "poulsback_connector.h"

#include <linux/slab.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_print.h>

#include "psb_intel_drv.h"

/* The driver's own connector properties keep their committed values in the
 * object's legacy store: drm_object_property_get/set_value WARN for an atomic
 * driver, and the atomic core sends these properties to the connector's
 * atomic_get/set_property. A commit's new values wait in its state (struct
 * gma_connector_state). */
static int gma_connector_slot(struct drm_connector *connector, struct drm_property *property)
{
	struct drm_object_properties *props = connector->base.properties;
	int i;

	for (i = 0; i < props->count; i++)
		if (props->properties[i] == property)
			return i;
	return -1;
}

u64 *gma_connector_property(struct drm_connector *connector, struct drm_property *property)
{
	int i = gma_connector_slot(connector, property);

	return i < 0 ? NULL : &connector->base.properties->values[i];
}

int gma_connector_atomic_get_property(struct drm_connector *connector,
				      const struct drm_connector_state *state,
				      struct drm_property *property, u64 *val)
{
	const struct gma_connector_state *s = to_gma_connector_state(state);
	int i = gma_connector_slot(connector, property);

	if (i < 0)
		return -EINVAL;
	*val = test_bit(i, s->set) ? s->values[i] : connector->base.properties->values[i];
	return 0;
}

int gma_connector_atomic_set_value(struct drm_connector *connector,
				   struct drm_connector_state *state, struct drm_property *property,
				   u64 val)
{
	struct gma_connector_state *s = to_gma_connector_state(state);
	int i = gma_connector_slot(connector, property);

	if (i < 0)
		return -EINVAL;
	__set_bit(i, s->set);
	s->values[i] = val;
	return 0;
}

void gma_connector_reset(struct drm_connector *connector)
{
	struct gma_connector_state *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (connector->state)
		gma_connector_destroy_state(connector, connector->state);
	__drm_atomic_helper_connector_reset(connector, s ? &s->base : NULL);
}

/* A duplicate sets nothing: the committed values are in the store. */
struct drm_connector_state *gma_connector_duplicate_state(struct drm_connector *connector)
{
	struct gma_connector_state *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (!s)
		return NULL;
	__drm_atomic_helper_connector_duplicate_state(connector, &s->base);
	return &s->base;
}

void gma_connector_destroy_state(struct drm_connector *connector, struct drm_connector_state *state)
{
	__drm_atomic_helper_connector_destroy_state(state);
	kfree(to_gma_connector_state(state));
}

/* A value a connector refused: the values the commit applied before it go back
 * to the store and to their connectors, each connector's in reverse order (an
 * SDVO margin also writes its pair's slot). */
void gma_connector_unapply(struct drm_atomic_state *state)
{
	struct drm_connector_state *new_state;
	struct drm_connector *connector;
	int i, ret;

	for_each_new_connector_in_state(state, connector, new_state, i)
	{
		struct gma_connector_state *s = to_gma_connector_state(new_state);
		unsigned int slot;

		for (slot = DRM_OBJECT_MAX_PROPERTY; slot-- > 0;) {
			struct drm_property *property;

			if (!test_bit(slot, s->applied))
				continue;
			property = connector->base.properties->properties[slot];
			connector->base.properties->values[slot] = s->undo[slot];
			ret = to_gma_connector(connector)->apply(connector, property,
								 s->undo[slot]);
			if (ret)
				drm_err(connector->dev, "connector %s: %s not restored (%d)\n",
					connector->name, property->name, ret);
		}
		bitmap_zero(s->applied, DRM_OBJECT_MAX_PROPERTY);
	}
}

/* The commit, before its state swap (a nonblocking flip included, so its
 * connector values apply at ioctl time): each value a connector's state sets
 * goes to the store, then to the connector (the backlight, an SDVO command).
 * A refusal leaves every store and connector as before the commit. */
int gma_connector_apply(struct drm_atomic_state *state)
{
	struct drm_connector_state *new_state;
	struct drm_connector *connector;
	int i, ret;

	for_each_new_connector_in_state(state, connector, new_state, i)
	{
		struct gma_connector *gma = to_gma_connector(connector);
		struct gma_connector_state *s;
		unsigned int slot;

		if (!gma->apply)
			continue;
		s = to_gma_connector_state(new_state);
		bitmap_zero(s->applied, DRM_OBJECT_MAX_PROPERTY);
		for_each_set_bit(slot, s->set, DRM_OBJECT_MAX_PROPERTY)
		{
			struct drm_property *property =
				connector->base.properties->properties[slot];
			u64 *stored = &connector->base.properties->values[slot];
			u64 old = *stored;

			*stored = s->values[slot];
			ret = gma->apply(connector, property, s->values[slot]);
			if (ret) {
				*stored = old;
				drm_err(connector->dev, "connector %s: %s not applied (%d)\n",
					connector->name, property->name, ret);
				gma_connector_unapply(state);
				return ret;
			}
			s->undo[slot] = old;
			__set_bit(slot, s->applied);
		}
	}
	return 0;
}
