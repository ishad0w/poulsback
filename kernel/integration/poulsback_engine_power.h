/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2007-2011, Intel Corporation.
 * Copyright (c) 2008, Tungsten Graphics, Inc. Cedar Park, TX., USA.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The engines' reset, interrupt route and power (docs/internals/kernel/engine.md). */
#ifndef POULSBACK_ENGINE_POWER_H
#define POULSBACK_ENGINE_POWER_H

#include <linux/types.h>

struct drm_device;
struct drm_psb_private;

/* Probe's two steps, which psb_sgx_restore repeats. */
void psb_sgx_bif_reset(struct drm_psb_private *dev_priv);
void psb_sgx_bases(struct drm_device *dev);
/* The engine's idle power-down. */
int psb_sgx_power(struct drm_device *dev, bool on);
int psb_sgx_restore(struct drm_device *dev);
bool psb_sgx_has_island(struct drm_device *dev);
int psb_sgx_island(struct drm_device *dev, bool on);
/* The MSVDX's interrupt route and its Oak Trail island. */
void psb_msvdx_irq(struct drm_psb_private *dev_priv, bool on);
int psb_msvdx_power(struct drm_device *dev, bool on);

#endif
