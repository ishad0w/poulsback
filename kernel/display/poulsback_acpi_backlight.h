/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2009-2011, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The panel's backlight through ACPI. A kernel without ACPI has the functions empty; one
 * without the backlight class built in has only the power switch. */
#ifndef POULSBACK_ACPI_BACKLIGHT_H
#define POULSBACK_ACPI_BACKLIGHT_H

#include <linux/types.h>

struct drm_device;

/* Registers the device, where ACPI video owns the backlight and has none for the panel. */
void gma_acpi_backlight_init(struct drm_device *dev);
void gma_acpi_backlight_restore(struct drm_device *dev);
void gma_acpi_backlight_exit(struct drm_device *dev);
/* True when the firmware has the switch and took ON. */
bool gma_acpi_backlight_power(struct drm_device *dev, bool on);

#endif
