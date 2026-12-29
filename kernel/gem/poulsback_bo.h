/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* GEM buffer objects with a VA in every file that holds a handle
 * (docs/internals/kernel/memory.md, "Buffer objects and per-file address spaces"). */
#ifndef POULSBACK_BO_H
#define POULSBACK_BO_H

#include <linux/types.h>

struct dma_buf;
struct drm_device;
struct drm_file;
struct drm_gem_object;
struct page;
struct poulsback_vm;

int poulsback_bo_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_bo_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
/* Charges a scene's page-rounded backing to the budget it shares with the BOs: may sleep up to 2 s,
 * then -ENOSPC. Uncharge once, after the unmap; a scene in HOLD keeps its charge. */
int poulsback_bo_charge(u64 bytes);
void poulsback_bo_uncharge(u64 bytes);
/* The limit of ordinary charges and the room left in it. */
int poulsback_bo_budget_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
/* Whether only jobs hold a scene of BYTES that a charge over the budget may wait for. True when its
 * context let it go; false at its release or when a recovery retains it. */
void poulsback_bo_scene_jobs_only(u64 bytes, bool only);
/* The loss: freezes the VM layer and ends the waits for backing that jobs hold. */
void poulsback_bo_freeze(void);
/* After the loss, the bytes of the BOs held for good, each once; 0 before it. */
u64 poulsback_bo_held_bytes(void);
/* A BO shared by files counts in each; a 2D view does not count. */
void poulsback_bo_file_usage(struct drm_file *file, u64 *bytes, u32 *objects, u32 *pinned_pages);
/* The BO behind a file's handle, with its VA in that file, for a job: takes a reference and holds
 * the mapping, even past the last handle's close, until poulsback_bo_release with the file's
 * address space. */
int poulsback_bo_resolve(struct drm_file *file, u32 handle, struct drm_gem_object **obj, u64 *va,
			 u64 *size);
void poulsback_bo_release(struct drm_gem_object *obj, struct poulsback_vm *vm);
/* A job an SGX recovery retained keeps its reference and mapping for good: no charge waits for
 * them. */
void poulsback_bo_retain(struct drm_gem_object *obj);
/* A BO of write-back pages, which poulsback_bo_write_u32 needs. */
bool poulsback_bo_cpu_wb(struct drm_gem_object *obj);
/* From any context, the IRQ's too. The caller has checked the BO and that the 4-aligned OFFSET is
 * inside it. */
void poulsback_bo_write_u32(struct drm_gem_object *obj, u64 offset, u32 value);
/* Copies from the pinned pages without a lock or a sleep; -EINVAL outside the BO. */
int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len);
/* Checks a client's words and stores them in its CODE BO
 * (docs/internals/kernel/memory.md#checked-code). */
int poulsback_bo_code_write_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
/* A poulsback BO, not a gma500 psb_gem_object. */
bool poulsback_bo_is_object(const struct drm_gem_object *obj);
/* Created with POULSBACK_BO_SCANOUT, hence CPU_WC. */
bool poulsback_bo_is_scanout(const struct drm_gem_object *obj);
/* A CPU_WC BO of any class with its own pages (no 2D view): what the overlay plane may show. The
 * primary and cursor planes need a SCANOUT BO. */
bool poulsback_bo_is_display_source(const struct drm_gem_object *obj);
/* Pins a display source: one GEM reference and one display pin, which unpin drops. *PAGES stays
 * valid while pinned. A pinned BO may still be mapped, exported or used by the GPU. */
int poulsback_bo_display_pin(struct drm_gem_object *obj, struct page ***pages, u32 *count);
void poulsback_bo_display_unpin(struct drm_gem_object *obj);
int poulsback_bo_display_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file);

/* Imports resolve only this device's own dma-bufs. A page-backed gma500 object exports for this
 * device's import and mmap only; gma500's export refuses stolen-backed ones first. */
struct drm_gem_object *poulsback_prime_import(struct drm_device *dev, struct dma_buf *buf);
struct dma_buf *poulsback_prime_export_legacy(struct drm_gem_object *obj, int flags);
#endif
