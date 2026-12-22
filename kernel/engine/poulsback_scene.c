// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_scene.h"
#include "poulsback_bo.h"
#include "poulsback_errsite.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_colour.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"
#include "sgx535_engine121.h"

#include <asm/cacheflush.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/slab.h>

/* A held address space keeps the scene's PTEs (HOLD): the scene then keeps its pages and its node
 * for good, and drops only its address space. */
static void scene_release(struct kref *ref)
{
	struct poulsback_scene *scene = container_of(ref, struct poulsback_scene, ref);
	if (scene->jobs_only)
		poulsback_bo_scene_jobs_only(scene->accounted_bytes, false);
	if (drm_mm_node_allocated(&scene->node) && !poulsback_vm_unmap(scene->vm, &scene->node)) {
		poulsback_vm_put(scene->vm);
		return;
	}
	poulsback_colour_free_pages(scene->pages, scene->count);
	poulsback_vm_put(scene->vm);
	if (scene->accounted_bytes)
		poulsback_bo_uncharge(scene->accounted_bytes);
	kfree(scene);
}

void poulsback_scene_put(struct poulsback_scene *scene)
{
	if (scene)
		kref_put(&scene->ref, scene_release);
}

/* A context's put (ioctl) and a retained job's free (scheduler thread) may race: jobs_only and
 * retained are decided together. Taken before bo_account_lock. */
static DEFINE_MUTEX(scene_flags_lock);

void poulsback_scene_put_context(struct poulsback_scene *scene)
{
	if (scene && kref_read(&scene->ref) > 1 && scene->accounted_bytes) {
		mutex_lock(&scene_flags_lock);
		if (!scene->retained && !scene->jobs_only) {
			scene->jobs_only = true;
			poulsback_bo_scene_jobs_only(scene->accounted_bytes, true);
		}
		mutex_unlock(&scene_flags_lock);
	}
	poulsback_scene_put(scene);
}

void poulsback_scene_retain(struct poulsback_scene *scene)
{
	if (!scene)
		return;
	mutex_lock(&scene_flags_lock);
	if (!scene->retained) {
		scene->retained = true;
		if (scene->jobs_only) {
			scene->jobs_only = false;
			poulsback_bo_scene_jobs_only(scene->accounted_bytes, false);
		}
	}
	mutex_unlock(&scene_flags_lock);
}

u32 poulsback_scene_state_table(const struct poulsback_scene *scene)
{
	return (u32)(scene->node.start + (u64)(scene->count - 1) * PAGE_SIZE);
}

/* SGX535 region headers, three words per tile. Word 0: EMPTY (bit 27), LASTREGION (bit 31), X
 * (23:16) and Y (7:0) in 8-pixel units (a 16-pixel tile steps 2); word 1 the control-stream base,
 * which the ISP takes only for a region that is not EMPTY (0: the parameter buffer's first page,
 * mapped in every directory); word 2 the ZLS base, unused with ZLSCTL 0. */
#define SCENE_REGION_WORDS 3U
#define SCENE_REGION_EMPTY 0x08000000U
#define SCENE_REGION_LAST 0x80000000U
#define SCENE_TILES_MAX (POULSBACK_SUBMIT_MAX_SIZE / 16U)
#define SCENE_EMPTY_BYTES (SCENE_TILES_MAX * SCENE_TILES_MAX * SCENE_REGION_WORDS * 4U)

u32 poulsback_scene_empty_regions(const struct poulsback_scene *scene)
{
	return (u32)(scene->node.start + scene->empty_offset);
}

/* A cache line; ISP_RGN_BASE takes any word. */
#define SCENE_EMPTY_ALIGN 64U

static u32 scene_empty_bytes(u32 box)
{
	return (box & 0xffffU) * (box >> 16) * SCENE_REGION_WORDS * 4U;
}

u32 poulsback_scene_empty_pages(const struct poulsback_scene *scene, u32 width, u32 height,
				u32 *box, u32 *first, u32 *offset)
{
	const u32 tiles_x = DIV_ROUND_UP(width, 16U), tiles_y = DIV_ROUND_UP(height, 16U);
	u32 i, at, bytes;

	*box = tiles_x | tiles_y << 16;
	for (i = 0; i < POULSBACK_SCENE_EMPTY_SLOTS; i++)
		if (scene->empty_slot[i].box == *box) {
			*offset = scene->empty_slot[i].offset;
			*first = *offset >> PAGE_SHIFT;
			return 0;
		}
	bytes = scene_empty_bytes(*box);
	at = (scene->empty_end + SCENE_EMPTY_ALIGN - 1U) & ~(SCENE_EMPTY_ALIGN - 1U);
	if (at + bytes > scene->empty_offset + SCENE_EMPTY_BYTES)
		at = scene->empty_offset;
	*offset = at;
	*first = at >> PAGE_SHIFT;
	return ((at + bytes - 1) >> PAGE_SHIFT) - *first + 1U;
}

void *poulsback_scene_empty_page(struct poulsback_scene *scene, u32 box, u32 offset, u32 page)
{
	const u32 tiles_x = box & 0xffffU, tiles = tiles_x * (box >> 16);
	const u32 end = offset + scene_empty_bytes(box);
	u32 at = page << PAGE_SHIFT, stop = (page + 1U) << PAGE_SHIFT, i;
	u32 *words = page_address(scene->pages[page]);

	if (at < offset)
		at = offset;
	if (stop > end)
		stop = end;
	/* forget the tables these stores overwrite */
	for (i = 0; i < POULSBACK_SCENE_EMPTY_SLOTS; i++) {
		u32 from = scene->empty_slot[i].offset;

		if (scene->empty_slot[i].box && from < stop &&
		    at < from + scene_empty_bytes(scene->empty_slot[i].box))
			scene->empty_slot[i].box = 0;
	}
	for (; at < stop; at += 4U) {
		u32 rel = at - offset, tile = rel / (SCENE_REGION_WORDS * 4U);
		u32 value = 0;

		if (!(rel % (SCENE_REGION_WORDS * 4U)))
			value = SCENE_REGION_EMPTY | (tile == tiles - 1U ? SCENE_REGION_LAST : 0) |
				2U * (tile % tiles_x) << 16 | 2U * (tile / tiles_x);
		words[(at & (PAGE_SIZE - 1)) / 4] = value;
	}
	if (stop == end) {
		scene->empty_slot[scene->empty_next].box = box;
		scene->empty_slot[scene->empty_next].offset = offset;
		scene->empty_next = (scene->empty_next + 1U) % POULSBACK_SCENE_EMPTY_SLOTS;
		scene->empty_end = end;
	}
	return words;
}

struct poulsback_scene *poulsback_scene_create(struct poulsback_vm *vm)
{
	struct sgx535_engine121_scene sizes;
	struct poulsback_scene *scene;
	u32 i, count;
	int ret;
	if (sgx535_engine121_scene_build(POULSBACK_SUBMIT_MAX_SIZE, POULSBACK_SUBMIT_MAX_SIZE,
					 &sizes))
		return ERR_PTR(POULSBACK_ERRSITE(-EINVAL));
	scene = kzalloc(sizeof(*scene), GFP_KERNEL);
	if (!scene)
		return ERR_PTR(-ENOMEM);
	kref_init(&scene->ref);
	scene->vm = poulsback_vm_get(vm);
	/* the scene, the raster-only region area, then the DPM state table's page */
	scene->empty_offset =
		(u32)DIV_ROUND_UP(sgx535_engine121_scene_bytes(&sizes, 2), PAGE_SIZE) * PAGE_SIZE;
	scene->empty_end = scene->empty_offset;
	count = (u32)DIV_ROUND_UP(scene->empty_offset + SCENE_EMPTY_BYTES, PAGE_SIZE) + 1;
	ret = poulsback_bo_charge((u64)count * PAGE_SIZE);
	if (ret)
		goto put;
	scene->accounted_bytes = (u64)count * PAGE_SIZE;
	ret = -ENOMEM;
	scene->pages = poulsback_colour_alloc_pages(POULSBACK_COLOUR_GPU, count, GFP_KERNEL);
	if (!scene->pages)
		goto put;
	/* Published only with its array: release walks count entries. */
	scene->count = count;
	for (i = 0; i < count; i++)
		clflush_cache_range(page_address(scene->pages[i]), PAGE_SIZE);
	ret = poulsback_vm_map_scene(vm, scene->pages, count, &scene->node);
	if (ret)
		goto put;
	return scene;
put:
	poulsback_scene_put(scene);
	return ERR_PTR(ret);
}
