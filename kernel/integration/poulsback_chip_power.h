/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2011, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* Oak Trail's power islands, and what the chips' sleeps share. */
#ifndef POULSBACK_CHIP_POWER_H
#define POULSBACK_CHIP_POWER_H

#include <linux/types.h>

struct drm_device;

/* Poulsbo and Cedarview. */
int psb_sleep_blank(struct drm_device *dev);
/* Poulsbo. */
int psb_sleep_window(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
		     bool *unknown);

/* Oak Trail and Cedarview: the graphics control word and the stolen base across a sleep. */
int gmch_sleep_config(struct drm_device *dev, bool resume, bool *unknown);
int gmch_sleep_gtt_wake(struct drm_device *dev, u32 root, bool *unknown);

/* Oak Trail: load, and the engines' islands (its psb_ops). */
void oaktrail_init_pm(struct drm_device *dev);
int oaktrail_sgx_power(struct drm_device *dev, bool on);
int oaktrail_msvdx_power(struct drm_device *dev, bool on);
/* Nonzero OFF cuts both video islands, 0 puts both on. */
int oaktrail_video_islands(struct drm_device *dev, u32 off);
/* The display island and system sleep. */
bool oaktrail_sleep_supported(struct drm_device *dev);
bool oaktrail_sleep_admitted(struct drm_device *dev);
void oaktrail_sleep_note(struct drm_device *dev);
int oaktrail_sleep_window(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
			  bool *unknown);
int oaktrail_sleep_ports(struct drm_device *dev, bool resume, bool *unknown);
void oaktrail_sleep_islands_note(struct drm_device *dev);
int oaktrail_sleep_blank(struct drm_device *dev);
int oaktrail_display_island(struct drm_device *dev, bool on);
int oaktrail_wait_panel(struct drm_device *dev, bool on);

#endif
