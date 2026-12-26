// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#ifndef POULSBACK_COLOUR_H
#define POULSBACK_COLOUR_H

#include <linux/types.h>
#include <linux/gfp_types.h>
struct drm_device;
struct page;

/* DRAM placement classes on Intel SCH (docs/internals/kernel/memory.md, "SCH DRAM placement"). */
enum poulsback_colour_class {
	POULSBACK_COLOUR_NONE = 0,
	POULSBACK_COLOUR_DISPLAY = 1, /* SCANOUT BOs */
	POULSBACK_COLOUR_GPU = 2,     /* every other BO, and scenes */
	POULSBACK_COLOUR_DPM = 3,     /* the engine's parameter pool */
	POULSBACK_COLOUR_CLASSES = 4,
};

/* The cache's cap, 64 MiB (a sixteenth of low memory if that is less), in at most 1024 entries per
 * colour. */
#define POULSBACK_COLOUR_CACHE_MAX_PAGES 16384U
#define POULSBACK_COLOUR_CACHE_MAX_BLOCKS 1024U

struct poulsback_colour_rule {
	u64 pfn_mask;
	u64 pfn_value;
};

struct poulsback_colour_policy {
	bool enabled;
	u16 bridge_vendor;
	u16 bridge_device;
	u64 tom_bytes;
	u64 lowmem_end_bytes;
	u8 primary_bit;
	u8 secondary_bit;
	struct poulsback_colour_rule rules[POULSBACK_COLOUR_CLASSES];
};

static inline bool poulsback_colour_match(const struct poulsback_colour_policy *pol,
					  enum poulsback_colour_class cls, u64 pfn)
{
	if (!pol || !pol->enabled || cls == POULSBACK_COLOUR_NONE ||
	    cls >= POULSBACK_COLOUR_CLASSES)
		return true;
	return (pfn & pol->rules[cls].pfn_mask) == pol->rules[cls].pfn_value;
}

static inline bool poulsback_colour_match_primary(const struct poulsback_colour_policy *pol,
						  enum poulsback_colour_class cls, u64 pfn)
{
	u64 pmask;

	if (!pol || !pol->enabled || cls == POULSBACK_COLOUR_NONE ||
	    cls >= POULSBACK_COLOUR_CLASSES || pol->primary_bit < 12)
		return true;
	pmask = 1ULL << (pol->primary_bit - 12);
	return (pfn & pmask) == (pol->rules[cls].pfn_value & pmask);
}

/* The pool's page source: the kernel's page allocator, or a host test's. */
struct poulsback_page_ops {
	void *(*alloc_block)(void *ctx, unsigned int order, gfp_t gfp, bool *prezeroed);
	void (*free_block)(void *ctx, void *blk, unsigned int order);
	void (*split_block)(void *ctx, void *blk, unsigned int order);
	void *(*subpage)(void *ctx, void *blk, u32 index);
	void (*release_page)(void *ctx, void *page);
	u64 (*pfn_of)(void *ctx, void *blk);
	void (*zero_page)(void *ctx, void *page);
	u64 (*now_ns)(void *ctx);
	/* Whether the pool may keep a freed order-0 page: no other reference, no memcg charge and
	 * lowmem. NULL: never. */
	bool (*recyclable)(void *ctx, void *page);
};

struct poulsback_colour_stats_snapshot {
	u64 allocs;
	u64 pages_matched;
	u64 fb_primary_allocs;
	u64 fb_primary_pages;
	u64 fb_any_allocs;
	u64 fb_any_pages;
	u64 total_ns;
	u64 max_ns;
	u64 rejected_pages; /* wrong-colour pages the search allocated (stashed or given back) */
	u64 skipped_allocs; /* GPU allocations that skipped the search after a futile one */
};

struct poulsback_colour_cache_snapshot {
	u64 cached_pages;
	u64 hits;
	u64 stashed;
	u64 shrunk;
	u64 recycled;
	u64 recycle_evicted;  /* the other colour's cached pages freed to make room */
	u64 recycle_released; /* returned to the allocator: no room */
	u64 recycle_charged;  /* returned to the allocator: charged, referenced or highmem */
	u64 split;
	u64 split_released; /* the rest of a split block returned to the allocator: no room */
};

void poulsback_colour_init(struct drm_device *dev);
void poulsback_colour_fini(void);
void poulsback_colour_debugfs_init(struct drm_device *dev);

/* COUNT zeroed lowmem pages in a new array; without placement (policy off or class NONE) straight
 * from the page allocator. */
struct page **poulsback_colour_alloc_pages(enum poulsback_colour_class cls, u32 count, gfp_t gfp);
void poulsback_colour_free_pages(struct page **pages, u32 count);
/* As free_pages, but the caller keeps (and frees) the array. */
void poulsback_colour_put_pages(struct page **pages, u32 count);

#endif
