/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* An open DRM file: its SGX address space and its contexts
 * (docs/internals/kernel/engine.md#per-file-state). */
#ifndef POULSBACK_FILE_H
#define POULSBACK_FILE_H

#include <linux/mutex.h>
#include <linux/types.h>

struct drm_device;
struct drm_file;
struct poulsback_exec_file;
struct poulsback_video_file;
struct poulsback_vm;
struct seq_file;

/* drm_driver .open and .postclose. Close waits for no 3D or 2D job: queued and running ones
 * keep their context, address space and buffers until their release. */
int poulsback_file_open(struct drm_device *dev, struct drm_file *file);
void poulsback_file_close(struct drm_device *dev, struct drm_file *file);
struct poulsback_vm *poulsback_file_vm(struct drm_file *file);
struct poulsback_exec_file *poulsback_file_exec(struct drm_file *file);
/* The file's own page of kernel memory, where shader code is checked before it is stored: a client
 * whose memory is slow to read delays no other client. LOCK guards the page, made at the first
 * write. */
struct poulsback_code_page {
	struct mutex lock;
	u32 *words;
};
struct poulsback_code_page *poulsback_file_code_page(struct drm_file *file);
/* Allocated at the file's first video use. */
struct poulsback_video_file *poulsback_file_video(struct drm_file *file);
void poulsback_file_set_video(struct drm_file *file, struct poulsback_video_file *video);
void poulsback_video_file_close(struct drm_file *file);
/* note_client makes the calling process the one the metrics name: a DRI3 client's file was opened
 * by the server. */
void poulsback_file_note_client(struct drm_file *file);
/* The metrics' `client.<id>`, never reused this load. */
u32 poulsback_file_id(struct drm_file *file);
void poulsback_file_metrics(struct seq_file *m, struct drm_device *dev);
/* The caller refuses the request otherwise, so that its error site stays its own. */
static inline bool poulsback_reserved_clear(const __u32 *words, size_t count)
{
	size_t i;
	for (i = 0; i < count; i++)
		if (words[i])
			return false;
	return true;
}
#endif
