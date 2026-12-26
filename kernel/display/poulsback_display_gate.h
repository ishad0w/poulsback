/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The display gate: the users of the display and of its I2C buses. */
#ifndef POULSBACK_DISPLAY_GATE_H
#define POULSBACK_DISPLAY_GATE_H

struct drm_device;

/* -EBUSY while the gate is closed: for system sleep, or for an Oak Trail display cycle. */
int gma_display_get(struct drm_device *dev);
void gma_display_put(struct drm_device *dev);
int gma_display_cycle_wait(struct drm_device *dev);
/* A GEM object's GTT binding, which holds its user until its removal. */
void gma_display_bind(struct drm_device *dev);
void gma_display_unbind(struct drm_device *dev);
int gma_i2c_get(struct drm_device *dev);
void gma_i2c_put(struct drm_device *dev);
void gma_i2c_close(struct drm_device *dev);

#endif
