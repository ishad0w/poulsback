/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* A context's scene buffer in one 1 MiB slot of the file's scene range
 * (docs/internals/kernel/engine.md#kernel-programs-and-the-scene-buffer). Jobs hold references, so
 * it lives until the last job on it is freed. */
#ifndef POULSBACK_SCENE_H
#define POULSBACK_SCENE_H

#include <drm/drm_mm.h>
#include <linux/atomic.h>
#include <linux/kref.h>
#include <linux/types.h>

struct page;
struct poulsback_vm;

/* Whether the scene's tail-pointer area, the root pages a TA starts from, is zero before its next
 * TA, or why it may hold words. */
enum poulsback_scene_root {
	POULSBACK_SCENE_ROOT_NEW,
	POULSBACK_SCENE_ROOT_ZERO,
	POULSBACK_SCENE_ROOT_PARTIAL, /* its last TA ran a partial render or split */
	POULSBACK_SCENE_ROOT_OOM,     /* its last TA ran out of memory */
	POULSBACK_SCENE_ROOT_TA,      /* a TA started and did not end ordinarily */
};

#define POULSBACK_SCENE_EMPTY_SLOTS 8U

struct poulsback_scene {
	struct kref ref;
	struct poulsback_vm *vm;
	/* The BO budget's charge, taken before the pages. */
	u64 accounted_bytes;
	/* count is set only once pages exists; unallocated slots are NULL. */
	struct page **pages;
	u32 count;
	struct drm_mm_node node;
	atomic_t arrays;
	/* jobs_only: its context let it go while jobs held it; retained: a job a recovery retained holds
	 * it for good. */
	bool jobs_only, retained;
	/* The engine's, under its IRQ lock: the pages from 0 that a ZERO root covers and the engine epoch
	 * it was left in. */
	enum poulsback_scene_root root;
	u32 root_pages, root_epoch;
	/* The raster-only region area, in bytes from the scene's start. Each slot names a complete table:
	 * its tile box (tiles_x | tiles_y << 16; 0: free) and offset. */
	u32 empty_offset, empty_end, empty_next;
	struct {
		u32 box, offset;
	} empty_slot[POULSBACK_SCENE_EMPTY_SLOTS];
};

/* Zeroed, flushed pages for the largest scene with both region-header arrays, then the raster-only
 * region area, then one page whose start is the DPM state table (0x88 bytes) the hardware stores,
 * clears and loads at a partial render's handoff. A failure releases everything it took: -ENOSPC
 * for the budget or with every slot taken, -ENOMEM for an allocation. */
struct poulsback_scene *poulsback_scene_create(struct poulsback_vm *vm);
void poulsback_scene_put(struct poulsback_scene *scene);
/* The context's reference goes; the jobs that still hold the scene own it. */
void poulsback_scene_put_context(struct poulsback_scene *scene);
/* A retained job's scene is never released, so never reclaimable at an admission. */
void poulsback_scene_retain(struct poulsback_scene *scene);
/* GPU address. */
u32 poulsback_scene_state_table(const struct poulsback_scene *scene);
/* The raster-only region area's GPU address, a raster-only job's ISP_RGN_BASE until the engine's
 * raster start points it at the table of the job's tile box. */
u32 poulsback_scene_empty_regions(const struct poulsback_scene *scene);
/* The table for a WIDTH x HEIGHT render (1..2048 each): its tile BOX, its byte *OFFSET in the
 * scene, and the n scene pages from *FIRST to write; n 0 when a complete table of that box is
 * resident. poulsback_scene_empty_page writes page PAGE's share and returns the page for the
 * caller's flush; it first forgets every table its stores overwrite. Only while no raster reads the
 * area. */
u32 poulsback_scene_empty_pages(const struct poulsback_scene *scene, u32 width, u32 height,
				u32 *box, u32 *first, u32 *offset);
void *poulsback_scene_empty_page(struct poulsback_scene *scene, u32 box, u32 offset, u32 page);
#endif
