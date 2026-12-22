/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* MSVDX video decode (docs/internals/video/va-driver.md). */
#ifndef POULSBACK_VIDEO_H
#define POULSBACK_VIDEO_H

#include <linux/types.h>

struct drm_device;
struct drm_file;
struct poulsback_vm;
struct seq_file;

int poulsback_video_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_video_submit_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
void poulsback_video_irq(struct drm_device *dev);
void poulsback_video_route_opened(struct drm_device *dev);
void poulsback_video_debugfs_init(struct drm_device *dev);
void poulsback_video_metrics(struct seq_file *m);

int poulsback_video_vm_unmapped(struct poulsback_vm *vm);
void poulsback_video_file_close(struct drm_file *file);
bool poulsback_video_unload(struct drm_device *dev);
bool poulsback_video_held(struct drm_device *dev);
int poulsback_video_sleep_suspend(struct drm_device *dev);
int poulsback_video_sleep_resume(struct drm_device *dev, int restore_error);
int poulsback_video_sleep_prepare(struct drm_device *dev);
void poulsback_video_sleep_complete(struct drm_device *dev);
#endif
