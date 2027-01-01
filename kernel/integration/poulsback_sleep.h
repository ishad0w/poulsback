/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* System sleep and hibernation. */
#ifndef POULSBACK_SLEEP_H
#define POULSBACK_SLEEP_H

#include <linux/types.h>

struct device;
struct drm_device;

int gma_pm_notifier_register(void);
void gma_pm_notifier_unregister(void);
/* This kernel loads a hibernation image. */
bool gma_loading_image(void);
bool gma_sleep_supported(struct drm_device *dev);

/* The driver's dev_pm_ops. */
int gma_system_prepare(struct device *device);
void gma_system_complete(struct device *device);
int gma_system_suspend(struct device *device);
int gma_system_resume(struct device *device);
int gma_system_freeze(struct device *device);
int gma_system_poweroff(struct device *device);
int gma_system_restore(struct device *device);

#endif
