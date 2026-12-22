// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_colour.h"
#include "poulsback_wcpool.h"

#ifdef __KERNEL__
#include <drm/drm_debugfs.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_print.h>
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/dmi.h>
#include <linux/gfp.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/ratelimit.h>
#include <linux/seq_file.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#else
#include <stdlib.h>
#include <string.h>
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif
#define __GFP_DIRECT_RECLAIM 0x400U
#define __GFP_KSWAPD_RECLAIM 0x800U
#define __GFP_NOWARN 0x200U
#define __GFP_NORETRY 0x1000U
#define __GFP_ACCOUNT 0x2000U
#endif

#define PCI_VENDOR_INTEL 0x8086U
#define PCI_DEVICE_SCH_US15W 0x8100U

#define TOM_512M (512ULL << 20)
#define TOM_1G (1024ULL << 20)
#define TOM_2G (2048ULL << 20)

#define PFN_BIT(pa_bit) (1ULL << ((pa_bit) - 12))

static bool is_sch(u16 vendor, u16 device)
{
	return vendor == PCI_VENDOR_INTEL && device == PCI_DEVICE_SCH_US15W;
}

void poulsback_colour_resolve(u16 bridge_vendor, u16 bridge_device, u64 tom_bytes,
			      u64 lowmem_end_bytes, bool measured_1g_placement,
			      struct poulsback_colour_policy *out)
{
	u64 pmask;

	memset(out, 0, sizeof(*out));
	out->bridge_vendor = bridge_vendor;
	out->bridge_device = bridge_device;
	out->tom_bytes = tom_bytes;
	out->lowmem_end_bytes = lowmem_end_bytes;

	if (!is_sch(bridge_vendor, bridge_device) || lowmem_end_bytes <= (TOM_512M >> 1))
		return;
	if (tom_bytes != TOM_512M && tom_bytes != TOM_1G && tom_bytes != TOM_2G)
		return;

	/* Intel SCH 319537-003US Table 21: A18 is bank bit B1 in each documented rank layout, A28
	 * is B2 across the 2 GiB layouts. Boards with measured 1 GiB preferences use A28, and A29
	 * for the DPM pool. */
	measured_1g_placement = measured_1g_placement && tom_bytes == TOM_1G;
	out->enabled = true;
	out->primary_bit = (tom_bytes == TOM_2G || measured_1g_placement) ? 28 : 18;
	pmask = PFN_BIT(out->primary_bit);
	out->rules[POULSBACK_COLOUR_DISPLAY] = (struct poulsback_colour_rule){pmask, pmask};
	out->rules[POULSBACK_COLOUR_GPU].pfn_mask = pmask;
	out->rules[POULSBACK_COLOUR_DPM] = out->rules[POULSBACK_COLOUR_GPU];
	if (measured_1g_placement && lowmem_end_bytes > (1ULL << 29)) {
		out->secondary_bit = 29;
		out->rules[POULSBACK_COLOUR_DPM].pfn_mask |= PFN_BIT(29);
		out->rules[POULSBACK_COLOUR_DPM].pfn_value = PFN_BIT(29);
	}
}

u64 poulsback_colour_derive_tom(u32 bsm, u32 gms_bytes, u64 total_ram_bytes)
{
	static const u64 valid_toms[] = {TOM_512M, TOM_1G, TOM_2G};
	u64 top = (u64)(bsm & ~0xFFFFFU) + (u64)gms_bytes;
	unsigned int i;

	if (!bsm || !gms_bytes || gms_bytes > (8U << 20))
		return 0;
	for (i = 0; i < ARRAY_SIZE(valid_toms); i++) {
		u64 t = valid_toms[i];

		/* BSM + GMS equals TOM or lies at most 16 MiB below it. */
		if (top > t || t - top > (16ULL << 20))
			continue;
		/* Usable RAM leaves out firmware, kernel and reserved regions: up to 128 MiB. */
		if (total_ram_bytes > t || t - total_ram_bytes > (128ULL << 20))
			return 0;
		return t;
	}
	return 0;
}

/* --- Shared pool / cache / graded-fallback core (kernel + host tests) --- */

struct cached_block {
	void *blk;
	u8 order;
	bool prezeroed;
	bool page; /* order-0 pages, released one by one */
	/* RUN pages from FIRST of the split block BLK; false: BLK is one recycled page (run 1) */
	bool split;
	u16 first, run;
};

static inline u32 entry_pages(const struct cached_block *c)
{
	return c->page ? c->run : 1U << c->order;
}

struct colour_bucket {
	struct cached_block items[POULSBACK_COLOUR_CACHE_MAX_BLOCKS];
	u32 count;
};

struct poulsback_colour_pool {
	struct poulsback_colour_policy policy;
	struct poulsback_page_ops ops;
	void *ctx;
	u32 max_cache_pages;
#ifdef __KERNEL__
	spinlock_t lock;
#endif
	struct colour_bucket buckets[2];
	u64 bucket_pages[2];
	struct poulsback_colour_cache_snapshot cache;
	struct poulsback_colour_stats_snapshot stats[POULSBACK_COLOUR_CLASSES];
	u32 gpu_skip_left; /* GPU allocations left that skip the buddy search */
	u32 gpu_skip_next; /* length of the last skip run; 0 after a search without fallback */
};

static inline void pool_lock(struct poulsback_colour_pool *pool)
{
#ifdef __KERNEL__
	spin_lock(&pool->lock);
#else
	(void)pool;
#endif
}

static inline void pool_unlock(struct poulsback_colour_pool *pool)
{
#ifdef __KERNEL__
	spin_unlock(&pool->lock);
#else
	(void)pool;
#endif
}

static void *pool_alloc_array(size_t n, size_t elem_size)
{
#ifdef __KERNEL__
	return kvmalloc_array(n, elem_size, GFP_KERNEL);
#else
	return calloc(n, elem_size);
#endif
}

static void pool_free_array(void *ptr)
{
#ifdef __KERNEL__
	kvfree(ptr);
#else
	free(ptr);
#endif
}

static unsigned int primary_bucket_for_pfn(const struct poulsback_colour_policy *pol, u64 pfn)
{
	if (!pol->enabled || pol->primary_bit < 12)
		return 0;
	return (pfn & PFN_BIT(pol->primary_bit)) ? 1U : 0U;
}

static unsigned int primary_bucket_for_class(const struct poulsback_colour_policy *pol,
					     enum poulsback_colour_class cls)
{
	if (!pol->enabled || pol->primary_bit < 12 || cls >= POULSBACK_COLOUR_CLASSES)
		return 0;
	return (pol->rules[cls].pfn_value & PFN_BIT(pol->primary_bit)) ? 1U : 0U;
}

static bool match_level(const struct poulsback_colour_policy *pol, enum poulsback_colour_class cls,
			u64 pfn, unsigned int level)
{
	if (level == 0)
		return poulsback_colour_match(pol, cls, pfn);
	if (level == 1)
		return poulsback_colour_match_primary(pol, cls, pfn);
	return true;
}

static bool pool_stash_block(struct poulsback_colour_pool *pool, void *blk, unsigned int order,
			     bool prezeroed)
{
	u64 pfn = pool->ops.pfn_of(pool->ctx, blk);
	unsigned int b = primary_bucket_for_pfn(&pool->policy, pfn);
	u32 pages = 1U << order;
	bool stored = false;

	pool_lock(pool);
	if (pool->cache.cached_pages + pages <= pool->max_cache_pages &&
	    pool->buckets[b].count < POULSBACK_COLOUR_CACHE_MAX_BLOCKS) {
		struct cached_block *slot = &pool->buckets[b].items[pool->buckets[b].count++];

		slot->blk = blk;
		slot->order = (u8)order;
		slot->prezeroed = prezeroed;
		slot->page = false;
		slot->split = false;
		slot->first = slot->run = 0;
		pool->cache.cached_pages += pages;
		pool->bucket_pages[b] += pages;
		pool->cache.stashed += pages;
		stored = true;
	}
	pool_unlock(pool);
	return stored;
}

static bool pool_pop_block(struct poulsback_colour_pool *pool, unsigned int bucket_idx,
			   enum poulsback_colour_class cls, unsigned int level, u32 max_pages,
			   struct cached_block *out)
{
	struct colour_bucket *b = &pool->buckets[bucket_idx];
	u32 i, pick = 0, pick_pages = 0;

	/* The newest matching entry that fits, else the smallest larger one, which the caller
	 * splits. */
	pool_lock(pool);
	for (i = b->count; i > 0; i--) {
		struct cached_block *cand = &b->items[i - 1];
		u32 blk_pages = entry_pages(cand);

		if (pick_pages && pick_pages <= max_pages)
			break;
		if (pick_pages && blk_pages >= pick_pages && blk_pages > max_pages)
			continue;
		if (!match_level(&pool->policy, cls, pool->ops.pfn_of(pool->ctx, cand->blk), level))
			continue;
		pick = i;
		pick_pages = blk_pages;
	}
	if (pick) {
		*out = b->items[pick - 1];
		b->items[pick - 1] = b->items[--b->count];
		pool->cache.cached_pages -= pick_pages;
		pool->bucket_pages[bucket_idx] -= pick_pages;
		pool->cache.hits += min(pick_pages, max_pages);
	}
	pool_unlock(pool);
	return pick != 0;
}

static void *entry_page(struct poulsback_colour_pool *pool, const struct cached_block *c, u32 i)
{
	if (!c->page)
		return pool->ops.subpage(pool->ctx, c->blk, i);
	return c->split ? pool->ops.subpage(pool->ctx, c->blk, c->first + i) : c->blk;
}

/* What a request leaves of a split entry stays in its bucket as one run: an aligned block's pages
 * share its colour bits. */
static void keep_split_rest(struct poulsback_colour_pool *pool, unsigned int bucket_idx,
			    const struct cached_block *c, u32 taken)
{
	struct colour_bucket *b = &pool->buckets[bucket_idx];
	u32 rest = entry_pages(c) - taken, i;
	bool kept = false;

	pool_lock(pool);
	pool->cache.split++;
	if (b->count < POULSBACK_COLOUR_CACHE_MAX_BLOCKS &&
	    pool->cache.cached_pages + rest <= pool->max_cache_pages) {
		b->items[b->count++] =
			(struct cached_block){.blk = c->blk,
					      .prezeroed = c->prezeroed,
					      .page = true,
					      .split = true,
					      .first = (u16)((c->page ? c->first : 0) + taken),
					      .run = (u16)rest};
		pool->cache.cached_pages += rest;
		pool->bucket_pages[bucket_idx] += rest;
		kept = true;
	} else {
		pool->cache.split_released += rest;
	}
	pool_unlock(pool);
	for (i = 0; !kept && i < rest; i++)
		pool->ops.release_page(pool->ctx, entry_page(pool, c, taken + i));
}

static void consume_block(struct poulsback_colour_pool *pool, void *blk, unsigned int order,
			  bool prezeroed, void **pages, u32 *got, u32 count)
{
	u32 chunk = 1U << order;
	u32 take = min(chunk, count - *got);
	u32 i;

	if (order == 0) {
		if (!prezeroed)
			pool->ops.zero_page(pool->ctx, blk);
		pages[(*got)++] = blk;
		return;
	}

	pool->ops.split_block(pool->ctx, blk, order);
	for (i = 0; i < take; i++) {
		void *pg = pool->ops.subpage(pool->ctx, blk, i);

		if (!prezeroed)
			pool->ops.zero_page(pool->ctx, pg);
		pages[(*got)++] = pg;
	}
	for (i = take; i < chunk; i++)
		pool->ops.release_page(pool->ctx, pool->ops.subpage(pool->ctx, blk, i));
}

static void drain_cache_for_level(struct poulsback_colour_pool *pool,
				  enum poulsback_colour_class cls, unsigned int level, void **pages,
				  u32 *got, u32 count)
{
	unsigned int b_start = level < 2 ? primary_bucket_for_class(&pool->policy, cls) : 0;
	unsigned int b_end = level < 2 ? b_start : 1;
	unsigned int b;

	for (b = b_start; b <= b_end && *got < count; b++) {
		struct cached_block blk;

		while (*got < count && pool_pop_block(pool, b, cls, level, count - *got, &blk)) {
			u32 take = min(entry_pages(&blk), count - *got), i;

			if (!blk.page && take == entry_pages(&blk)) {
				consume_block(pool, blk.blk, blk.order, blk.prezeroed, pages, got,
					      count);
				continue;
			}
			if (!blk.page)
				pool->ops.split_block(pool->ctx, blk.blk, blk.order);
			for (i = 0; i < take; i++) {
				void *pg = entry_page(pool, &blk, i);

				if (!blk.prezeroed)
					pool->ops.zero_page(pool->ctx, pg);
				pages[(*got)++] = pg;
			}
			if (take < entry_pages(&blk))
				keep_split_rest(pool, b, &blk, take);
		}
	}
}

static void alloc_buddy_pass(struct poulsback_colour_pool *pool, enum poulsback_colour_class cls,
			     unsigned int level, unsigned int order, gfp_t gfp, u32 max_rejects,
			     u32 max_iters, void **pages, u32 *got, u32 count)
{
	void **reject = NULL;
	u32 nrej = 0, iters = 0, i;
	u64 rejected = 0;

	if (max_rejects) {
		reject = pool_alloc_array(max_rejects, sizeof(*reject));
		if (!reject)
			return;
	}

	while (count - *got >= (1U << order) && nrej < max_rejects && iters < max_iters) {
		bool prezeroed = false;
		void *blk = pool->ops.alloc_block(pool->ctx, order, gfp, &prezeroed);

		if (!blk)
			break;
		iters++;
		if (match_level(&pool->policy, cls, pool->ops.pfn_of(pool->ctx, blk), level)) {
			consume_block(pool, blk, order, prezeroed, pages, got, count);
			continue;
		}
		rejected += 1ULL << order;
		if (order >= 4 && !(gfp & __GFP_ACCOUNT) &&
		    pool_stash_block(pool, blk, order, prezeroed)) {
			/* Stashed in the bucket of its colour. */
		} else {
			reject[nrej++] = blk;
			/* The buddy allocator hands a given-back reject out again first, so a GPU
			 * pass whose rejects the stash refuses stops early: order 8 at the first,
			 * order 4 after 4. */
			if (cls == POULSBACK_COLOUR_GPU && order >= 4U &&
			    (order == 8U || nrej >= 4U))
				break;
		}
	}

	for (i = 0; i < nrej; i++)
		pool->ops.free_block(pool->ctx, reject[i], order);
	pool_free_array(reject);
	if (rejected) {
		pool_lock(pool);
		pool->stats[cls].rejected_pages += rejected;
		pool_unlock(pool);
	}
}

/* The stash is stuck when it cannot take one more order-8 reject and holds more of the other colour
 * than of the GPU's: a GPU search then gets its given-back rejects again and ends in the any-page
 * fallback. Caller holds the pool lock. */
static bool gpu_stash_stuck(const struct poulsback_colour_pool *pool, unsigned int own)
{
	return pool->cache.cached_pages + 256U > pool->max_cache_pages &&
	       pool->bucket_pages[own ^ 1U] > pool->bucket_pages[own];
}

static void fill_colour_level(struct poulsback_colour_pool *pool, enum poulsback_colour_class cls,
			      unsigned int level, gfp_t gfp, void **pages, u32 *got, u32 count)
{
	/* High orders: without __GFP_ACCOUNT, so that no stashed block is charged to one process's
	 * memcg, and without __GFP_DIRECT_RECLAIM, so that only kswapd reclaims. */
	gfp_t gfp_hi = (gfp & ~(__GFP_DIRECT_RECLAIM | __GFP_ACCOUNT)) | __GFP_KSWAPD_RECLAIM |
		       __GFP_NOWARN | __GFP_NORETRY;
	gfp_t gfp_o0 = gfp | __GFP_NOWARN | __GFP_NORETRY;
	bool stuck = false;

	drain_cache_for_level(pool, cls, level, pages, got, count);
	if (*got >= count)
		return;
	/* A stuck stash: no order-8 pass, and 4 rejects at order 4
	 * (docs/internals/kernel/memory.md, "Stuck stash"). */
	if (cls == POULSBACK_COLOUR_GPU) {
		pool_lock(pool);
		stuck = gpu_stash_stuck(pool, primary_bucket_for_class(&pool->policy, cls));
		pool_unlock(pool);
	}

	/* The primary bit is the lowest tested bit: an aligned block no larger than the span of
	 * that bit has one colour, which its head PFN gives. */
	{
		static const unsigned int hi_orders[2] = {8U, 4U};
		unsigned int k;

		for (k = 0; k < ARRAY_SIZE(hi_orders) && *got < count; k++) {
			unsigned int ord = hi_orders[k];
			u32 block_pages = 1U << ord;
			u32 rem = count - *got;
			/* A rejected order-8 block is 1 MiB that init_on_alloc zeroed: the GPU
			 * class stops after 8 and goes on at order 4 and 0. */
			u32 rej = ord == 8U ? (cls == POULSBACK_COLOUR_DPM	 ? 512U
					       : cls == POULSBACK_COLOUR_DISPLAY ? 320U
										 : 8U)
					    : 32U;
			u32 iters = (rem >> ord) + rej + 64U;

			if (block_pages > PFN_BIT(pool->policy.primary_bit) || rem < block_pages ||
			    (stuck && ord == 8U))
				continue;
			if (stuck) {
				rej = 4U;
				iters = (rem >> ord) + rej;
			}
			if (ord == 8U && cls == POULSBACK_COLOUR_DISPLAY &&
			    is_sch(pool->policy.bridge_vendor, pool->policy.bridge_device) &&
			    pool->policy.tom_bytes == TOM_2G)
				iters = (rem >> ord) + 32U;
			/* Stashed rejects do not count against rej: the GPU's order-8 pass is
			 * bounded by its allocations. */
			if (ord == 8U && cls != POULSBACK_COLOUR_DPM &&
			    cls != POULSBACK_COLOUR_DISPLAY)
				iters = (rem >> ord) + rej;
			alloc_buddy_pass(pool, cls, level, ord, gfp_hi, rej, iters, pages, got,
					 count);
		}
	}

	/* Rejects go back at the end of the pass and come first on the next one, so a larger budget
	 * buys little. */
	if (*got < count) {
		u32 rem = count - *got;
		u32 rej = min(256U, 4U * rem);
		u32 iters = min(rem + rej, 4096U);

		alloc_buddy_pass(pool, cls, level, 0U, gfp_o0, rej, iters, pages, got, count);
	}
}

static bool alloc_raw_pages(struct poulsback_colour_pool *pool, gfp_t gfp, void **pages, u32 *got,
			    u32 count)
{
	while (*got < count) {
		bool prezeroed = false;
		void *p = pool->ops.alloc_block(pool->ctx, 0U, gfp, &prezeroed);

		if (!p)
			return false;
		if (!prezeroed)
			pool->ops.zero_page(pool->ctx, p);
		pages[(*got)++] = p;
	}
	return true;
}

/* Whether this allocation belongs to the skip run a futile search started
 * (docs/internals/kernel/memory.md, "Stuck stash"). */
static bool gpu_search_skipped(struct poulsback_colour_pool *pool, enum poulsback_colour_class cls)
{
	unsigned int own = primary_bucket_for_class(&pool->policy, cls);
	bool skip = false;

	if (cls != POULSBACK_COLOUR_GPU)
		return false;
	pool_lock(pool);
	if (pool->gpu_skip_left && gpu_stash_stuck(pool, own)) {
		pool->gpu_skip_left--;
		pool->stats[cls].skipped_allocs++;
		skip = true;
	} else {
		pool->gpu_skip_left = 0;
	}
	pool_unlock(pool);
	return skip;
}

static void gpu_search_result(struct poulsback_colour_pool *pool, enum poulsback_colour_class cls,
			      bool fell_back)
{
	unsigned int own = primary_bucket_for_class(&pool->policy, cls);

	pool_lock(pool);
	if (!fell_back) {
		pool->gpu_skip_next = pool->gpu_skip_left = 0;
	} else if (gpu_stash_stuck(pool, own)) {
		pool->gpu_skip_next =
			pool->gpu_skip_next ? min(pool->gpu_skip_next * 2U, 1024U) : 16U;
		pool->gpu_skip_left = pool->gpu_skip_next;
	}
	pool_unlock(pool);
}

static void **pool_alloc_pages(struct poulsback_colour_pool *pool, enum poulsback_colour_class cls,
			       u32 count, gfp_t gfp)
{
	void **pages;
	u32 got = 0, got_l0 = 0, got_l1 = 0, got_l2 = 0, i;
	u64 t0, dt;
	bool skip;

	if (!pool || !count || cls >= POULSBACK_COLOUR_CLASSES)
		return NULL;

	pages = pool_alloc_array(count, sizeof(*pages));
	if (!pages)
		return NULL;

	if (!pool->policy.enabled || cls == POULSBACK_COLOUR_NONE) {
		if (!alloc_raw_pages(pool, gfp, pages, &got, count))
			goto fail;
		return pages;
	}

	t0 = pool->ops.now_ns ? pool->ops.now_ns(pool->ctx) : 0;

	/* Level 0: the class's full rule. A skipped search takes only the cached pages of its
	 * colour. */
	skip = gpu_search_skipped(pool, cls);
	if (skip)
		drain_cache_for_level(pool, cls, 0U, pages, &got, count);
	else
		fill_colour_level(pool, cls, 0U, gfp, pages, &got, count);
	got_l0 = got;

	/* Level 1: the primary bit alone, for a class with a secondary bit. */
	if (!skip && got < count && pool->policy.primary_bit >= 12 &&
	    pool->policy.rules[cls].pfn_mask != PFN_BIT(pool->policy.primary_bit)) {
		fill_colour_level(pool, cls, 1U, gfp, pages, &got, count);
		got_l1 = got - got_l0;
	}

	/* Level 2: any lowmem page, cached ones first. */
	if (got < count) {
		u32 before_l2 = got;

		drain_cache_for_level(pool, cls, 2U, pages, &got, count);
		if (!alloc_raw_pages(pool, gfp, pages, &got, count))
			goto fail;
		got_l2 = got - before_l2;
	}

	if (!skip && cls == POULSBACK_COLOUR_GPU)
		gpu_search_result(pool, cls, got_l2 != 0);
	dt = pool->ops.now_ns ? (pool->ops.now_ns(pool->ctx) - t0) : 0;

	pool_lock(pool);
	pool->stats[cls].allocs++;
	pool->stats[cls].pages_matched += got_l0;
	if (got_l1) {
		pool->stats[cls].fb_primary_allocs++;
		pool->stats[cls].fb_primary_pages += got_l1;
	}
	if (got_l2) {
		pool->stats[cls].fb_any_allocs++;
		pool->stats[cls].fb_any_pages += got_l2;
	}
	pool->stats[cls].total_ns += dt;
	if (dt > pool->stats[cls].max_ns)
		pool->stats[cls].max_ns = dt;
	pool_unlock(pool);

	return pages;

fail:
	for (i = 0; i < got; i++)
		pool->ops.release_page(pool->ctx, pages[i]);
	pool_free_array(pages);
	return NULL;
}

static void release_cached(struct poulsback_colour_pool *pool, const struct cached_block *c)
{
	u32 i;

	if (!c->page) {
		pool->ops.free_block(pool->ctx, c->blk, c->order);
		return;
	}
	for (i = 0; i < c->run; i++)
		pool->ops.release_page(pool->ctx, entry_page(pool, c, i));
}

/* Keeps a freed order-0 page for the next allocation of its colour. At the cap it evicts an entry
 * of the other colour, if that colour holds more cached pages. False: the caller returns the
 * page. */
static bool recycle_page(struct poulsback_colour_pool *pool, void *page)
{
	unsigned int b = primary_bucket_for_pfn(&pool->policy, pool->ops.pfn_of(pool->ctx, page));
	struct cached_block evicted = {0};
	bool stored = false;

	pool_lock(pool);
	if (pool->buckets[b].count < POULSBACK_COLOUR_CACHE_MAX_BLOCKS &&
	    pool->cache.cached_pages + 1 > pool->max_cache_pages && pool->buckets[b ^ 1U].count &&
	    pool->bucket_pages[b ^ 1U] > pool->bucket_pages[b]) {
		u32 pages;

		evicted = pool->buckets[b ^ 1U].items[--pool->buckets[b ^ 1U].count];
		pages = entry_pages(&evicted);
		pool->cache.cached_pages -= pages;
		pool->bucket_pages[b ^ 1U] -= pages;
		pool->cache.recycle_evicted += pages;
	}
	if (pool->buckets[b].count < POULSBACK_COLOUR_CACHE_MAX_BLOCKS &&
	    pool->cache.cached_pages + 1 <= pool->max_cache_pages) {
		pool->buckets[b].items[pool->buckets[b].count++] = (struct cached_block){
			.blk = page, .order = 0, .prezeroed = false, .page = true, .run = 1};
		pool->cache.cached_pages++;
		pool->bucket_pages[b]++;
		pool->cache.recycled++;
		stored = true;
	} else {
		pool->cache.recycle_released++;
	}
	pool_unlock(pool);
	if (evicted.blk)
		release_cached(pool, &evicted);
	return stored;
}

static void pool_put_pages(struct poulsback_colour_pool *pool, void **pages, u32 count)
{
	const bool recycle = pool->policy.enabled && pool->ops.recyclable;
	u32 i;

	for (i = 0; i < count; i++) {
		if (!pages[i])
			continue;
		if (recycle) {
			if (pool->ops.recyclable(pool->ctx, pages[i])) {
				if (recycle_page(pool, pages[i]))
					continue;
			} else {
				pool_lock(pool);
				pool->cache.recycle_charged++;
				pool_unlock(pool);
			}
		}
		pool->ops.release_page(pool->ctx, pages[i]);
	}
}

static u32 pool_shrink_pages(struct poulsback_colour_pool *pool, u32 nr_pages, bool record_shrunk)
{
	u32 freed_pages = 0;

	while (freed_pages < nr_pages) {
		struct cached_block batch[32];
		u32 n = 0, i;

		pool_lock(pool);
		while (n < ARRAY_SIZE(batch) && freed_pages < nr_pages) {
			/* By pages, not slots: a recycled page fills a slot as a block does. */
			unsigned int b = pool->bucket_pages[1] >= pool->bucket_pages[0] ? 1U : 0U;

			if (!pool->buckets[b].count)
				b ^= 1U;
			if (!pool->buckets[b].count)
				break;
			batch[n] = pool->buckets[b].items[--pool->buckets[b].count];
			pool->cache.cached_pages -= entry_pages(&batch[n]);
			pool->bucket_pages[b] -= entry_pages(&batch[n]);
			freed_pages += entry_pages(&batch[n]);
			if (record_shrunk)
				pool->cache.shrunk += entry_pages(&batch[n]);
			n++;
		}
		pool_unlock(pool);

		if (!n)
			break;
		for (i = 0; i < n; i++)
			release_cached(pool, &batch[i]);
	}
	return freed_pages;
}

static void pool_init(struct poulsback_colour_pool *pool, const struct poulsback_colour_policy *pol,
		      const struct poulsback_page_ops *ops, void *ctx, u32 max_cache_pages)
{
	memset(pool, 0, sizeof(*pool));
	pool->policy = *pol;
	pool->ops = *ops;
	pool->ctx = ctx;
	pool->max_cache_pages = max_cache_pages;
#ifdef __KERNEL__
	spin_lock_init(&pool->lock);
#endif
}

#ifdef __KERNEL__

static void *kern_alloc_block(void *ctx, unsigned int order, gfp_t gfp, bool *prezeroed)
{
	struct page *p;

	(void)ctx;
	*prezeroed = want_init_on_alloc(gfp);
	p = alloc_pages(gfp, order);
	return p;
}

static void kern_free_block(void *ctx, void *blk, unsigned int order)
{
	(void)ctx;
	__free_pages((struct page *)blk, order);
}

static void kern_split_block(void *ctx, void *blk, unsigned int order)
{
	(void)ctx;
	split_page((struct page *)blk, order);
}

static void *kern_nth_page(void *ctx, void *blk, u32 index)
{
	(void)ctx;
	return (struct page *)blk + index;
}

static void kern_free_page(void *ctx, void *page)
{
	(void)ctx;
	__free_page((struct page *)page);
}

static u64 kern_pfn_of(void *ctx, void *blk)
{
	(void)ctx;
	return page_to_pfn((struct page *)blk);
}

static void kern_zero_page(void *ctx, void *page)
{
	(void)ctx;
	clear_page(page_address((struct page *)page));
}

/* The module cannot move a memcg charge (the uncharge is not exported), so a charged page returns
 * to the allocator, which uncharges it. kern_zero_page needs a lowmem address. */
static bool kern_recyclable(void *ctx, void *page)
{
	struct page *p = page;

	(void)ctx;
	return page_ref_count(p) == 1 && !PageMemcgKmem(p) && !PageHighMem(p);
}

static u64 kern_now_ns(void *ctx)
{
	(void)ctx;
	return ktime_get_ns();
}

static const struct poulsback_page_ops kern_page_ops = {
	.alloc_block = kern_alloc_block,
	.free_block = kern_free_block,
	.split_block = kern_split_block,
	.subpage = kern_nth_page,
	.release_page = kern_free_page,
	.pfn_of = kern_pfn_of,
	.zero_page = kern_zero_page,
	.now_ns = kern_now_ns,
	.recyclable = kern_recyclable,
};

static struct poulsback_colour_pool active_pool;
static bool active_pool_ready;
static bool shrinker_registered;

static const char *const class_names[POULSBACK_COLOUR_CLASSES] = {
	[POULSBACK_COLOUR_NONE] = "none",
	[POULSBACK_COLOUR_DISPLAY] = "display",
	[POULSBACK_COLOUR_GPU] = "gpu",
	[POULSBACK_COLOUR_DPM] = "dpm",
};

static unsigned long colour_shrink_count(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long count;

	(void)s;
	(void)sc;
	if (!active_pool_ready)
		return SHRINK_EMPTY;
	pool_lock(&active_pool);
	count = (unsigned long)active_pool.cache.cached_pages;
	pool_unlock(&active_pool);
	return count ? count : SHRINK_EMPTY;
}

static unsigned long colour_shrink_scan(struct shrinker *s, struct shrink_control *sc)
{
	u32 freed;

	(void)s;
	if (!active_pool_ready || !sc->nr_to_scan)
		return SHRINK_STOP;
	freed = pool_shrink_pages(&active_pool,
				  sc->nr_to_scan > U32_MAX ? U32_MAX : (u32)sc->nr_to_scan, true);
	return freed ? freed : SHRINK_STOP;
}

static struct shrinker colour_shrinker = {
	.count_objects = colour_shrink_count,
	.scan_objects = colour_shrink_scan,
	.seeks = DEFAULT_SEEKS,
};

static u32 sch_gms_bytes(u16 gmch_ctrl)
{
	switch ((gmch_ctrl >> 4) & 0x7U) {
	case 1:
		return 1U << 20;
	case 2:
		return 4U << 20;
	case 3:
		return 8U << 20;
	default:
		return 0;
	}
}

/* The boards whose 1 GiB placement preferences were measured (docs/devices/netbooks/dell-inspiron-1210.md,
 * docs/devices/umpc/fujitsu-loox-u-c50n.md). */
static const struct dmi_system_id sch_1g_placement[] = {
	{
		.matches =
			{
				DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Dell Inc."),
				DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "Inspiron 1210   "),
				DMI_EXACT_MATCH(DMI_BOARD_NAME, "0X605H"),
			},
	},
	{
		.matches =
			{
				DMI_EXACT_MATCH(DMI_SYS_VENDOR, "FUJITSU"),
				DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "FMVLUC50N"),
				DMI_EXACT_MATCH(DMI_BOARD_NAME, "FJNB1EE"),
			},
	},
	{},
};

void poulsback_colour_init(struct drm_device *dev)
{
	struct pci_dev *bridge, *vga = to_pci_dev(dev->dev);
	struct poulsback_colour_policy pol;
	struct sysinfo si;
	u16 bridge_vendor = 0, bridge_device = 0, gmch_ctrl = 0;
	u32 bsm = 0, gms = 0, cache_cap;
	u64 total_ram, lowmem_end, tom = 0;

	if (active_pool_ready)
		poulsback_colour_fini();

	bridge = pci_get_domain_bus_and_slot(pci_domain_nr(vga->bus), 0, PCI_DEVFN(0, 0));
	if (bridge) {
		bridge_vendor = bridge->vendor;
		bridge_device = bridge->device;
		pci_dev_put(bridge);
	}
	si_meminfo(&si);
	total_ram = (u64)si.totalram << PAGE_SHIFT;
	lowmem_end = (u64)(si.totalram >= si.totalhigh ? si.totalram - si.totalhigh : 0)
		     << PAGE_SHIFT;
	if (is_sch(bridge_vendor, bridge_device)) {
		pci_read_config_word(vga, 0x52, &gmch_ctrl);
		pci_read_config_dword(vga, 0x5c, &bsm);
		gms = sch_gms_bytes(gmch_ctrl);
		tom = poulsback_colour_derive_tom(bsm, gms, total_ram);
	}

	poulsback_colour_resolve(bridge_vendor, bridge_device, tom, lowmem_end,
				 tom == TOM_1G && dmi_first_match(sch_1g_placement), &pol);
	cache_cap = min_t(u32, POULSBACK_COLOUR_CACHE_MAX_PAGES,
			  (u32)((lowmem_end >> PAGE_SHIFT) / 16ULL));
	pool_init(&active_pool, &pol, &kern_page_ops, NULL, cache_cap);
	active_pool_ready = true;
	poulsback_wcpool_init(lowmem_end >> PAGE_SHIFT, pol.enabled);

	if (pol.enabled) {
		int err = register_shrinker(&colour_shrinker, "poulsback-colour");

		if (!err)
			shrinker_registered = true;
		else
			drm_warn(
				dev,
				"poulsback: colour cache shrinker not registered (%d): up to %uMiB of cached pages are not reclaimable under memory pressure\n",
				err, cache_cap >> 8);
		drm_info(
			dev,
			"poulsback: DRAM colour active bridge=%04x:%04x tom=%lluMiB lowmem=%lluMiB primary=A%u secondary=%s%u cache_max=%uMiB\n",
			bridge_vendor, bridge_device, tom >> 20, lowmem_end >> 20, pol.primary_bit,
			pol.secondary_bit ? "A" : "none/", pol.secondary_bit, cache_cap >> 8);
	} else {
		drm_info(
			dev,
			"poulsback: DRAM colour off bridge=%04x:%04x bsm=%#x gms=%uMiB tom=%lluMiB lowmem=%lluMiB\n",
			bridge_vendor, bridge_device, bsm, gms >> 20, tom >> 20, lowmem_end >> 20);
	}
}

void poulsback_colour_fini(void)
{
	poulsback_wcpool_fini();
	if (shrinker_registered) {
		unregister_shrinker(&colour_shrinker);
		shrinker_registered = false;
	}
	if (active_pool_ready) {
		pool_shrink_pages(&active_pool, U32_MAX, false);
		active_pool_ready = false;
	}
}

struct page **poulsback_colour_alloc_pages(enum poulsback_colour_class cls, u32 count, gfp_t gfp)
{
	if (WARN_ON_ONCE(!active_pool_ready)) {
		struct page **pages;
		u32 i;

		if (!count)
			return NULL;
		pages = kvmalloc_array(count, sizeof(*pages), GFP_KERNEL);
		if (!pages)
			return NULL;
		for (i = 0; i < count; i++) {
			pages[i] = alloc_page(gfp | __GFP_ZERO);
			if (!pages[i]) {
				while (i--)
					__free_page(pages[i]);
				kvfree(pages);
				return NULL;
			}
		}
		return pages;
	}
	return (struct page **)pool_alloc_pages(&active_pool, cls, count, gfp);
}

void poulsback_colour_put_pages(struct page **pages, u32 count)
{
	u32 i;

	if (active_pool_ready) {
		pool_put_pages(&active_pool, (void **)pages, count);
		return;
	}
	for (i = 0; i < count; i++)
		if (pages[i])
			__free_page(pages[i]);
}

void poulsback_colour_free_pages(struct page **pages, u32 count)
{
	if (!pages)
		return;
	poulsback_colour_put_pages(pages, count);
	kvfree(pages);
}

static int colour_debugfs_show(struct seq_file *m, void *unused)
{
	struct poulsback_colour_policy pol;
	struct poulsback_colour_stats_snapshot st[POULSBACK_COLOUR_CLASSES];
	struct poulsback_colour_cache_snapshot c;
	struct poulsback_wcpool_stats wc;
	u64 bucket_pages[2];
	u32 orders[2][3];
	unsigned int i;

	(void)unused;
	if (!active_pool_ready) {
		seq_puts(m, "enabled 0\n");
		return 0;
	}

	pool_lock(&active_pool);
	pol = active_pool.policy;
	c = active_pool.cache;
	for (i = 0; i < 2; i++) {
		const struct colour_bucket *b = &active_pool.buckets[i];
		u32 j;

		bucket_pages[i] = active_pool.bucket_pages[i];
		orders[i][0] = orders[i][1] = orders[i][2] = 0;
		for (j = 0; j < b->count; j++)
			orders[i][b->items[j].page ? 0 : b->items[j].order >= 8 ? 2 : 1]++;
	}
	memcpy(st, active_pool.stats, sizeof(st));
	pool_unlock(&active_pool);

	seq_printf(
		m,
		"enabled %d bridge %04x:%04x tom_mib %llu lowmem_mib %llu primary A%u secondary A%u\n",
		pol.enabled ? 1 : 0, pol.bridge_vendor, pol.bridge_device, pol.tom_bytes >> 20,
		pol.lowmem_end_bytes >> 20, pol.primary_bit, pol.secondary_bit);
	seq_printf(
		m,
		"cache pages %llu max_pages %u hits %llu stashed %llu shrunk %llu recycled %llu recycle_evicted %llu recycle_released %llu recycle_charged %llu\n",
		c.cached_pages, active_pool.max_cache_pages, c.hits, c.stashed, c.shrunk,
		c.recycled, c.recycle_evicted, c.recycle_released, c.recycle_charged);
	seq_printf(m, "split %llu split_released %llu\n", c.split, c.split_released);
	for (i = 0; i < 2; i++)
		seq_printf(
			m,
			"bucket %u pages %llu entries pages_or_runs %u blocks_o4 %u blocks_o8 %u\n",
			i, bucket_pages[i], orders[i][0], orders[i][1], orders[i][2]);
	for (i = 0; i < POULSBACK_COLOUR_CLASSES; i++) {
		u64 tot_us = div_u64(st[i].total_ns, 1000U);
		u64 max_us = div_u64(st[i].max_ns, 1000U);

		seq_printf(
			m,
			"class %s mask %#llx val %#llx allocs %llu pages %llu fb_primary_allocs %llu fb_primary_pages %llu fb_any_allocs %llu fb_any_pages %llu total_us %llu max_us %llu rejected_pages %llu skipped_allocs %llu\n",
			class_names[i], pol.rules[i].pfn_mask, pol.rules[i].pfn_value, st[i].allocs,
			st[i].pages_matched, st[i].fb_primary_allocs, st[i].fb_primary_pages,
			st[i].fb_any_allocs, st[i].fb_any_pages, tot_us, max_us,
			st[i].rejected_pages, st[i].skipped_allocs);
	}
	poulsback_wcpool_stats(&wc);
	seq_printf(
		m,
		"wcpool pages %u bound %u hit_pages %llu miss_pages %llu memcg_skip_pages %llu adds %llu rel_age %llu rel_evict %llu rel_shrink %llu rel_teardown %llu restore_fail %llu wc_ns %llu wc_pages %llu wb_ns %llu wb_pages %llu\n",
		wc.pages, wc.bound, wc.hit_pages, wc.miss_pages, wc.memcg_skip_pages, wc.adds,
		wc.rel_age, wc.rel_evict, wc.rel_shrink, wc.rel_teardown, wc.restore_fail, wc.wc_ns,
		wc.wc_pages, wc.wb_ns, wc.wb_pages);
	return 0;
}

static int colour_debugfs_open(struct inode *inode, struct file *file)
{
	return single_open(file, colour_debugfs_show, inode->i_private);
}

static const struct file_operations colour_debugfs_fops = {
	.owner = THIS_MODULE,
	.open = colour_debugfs_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void poulsback_colour_debugfs_init(struct drm_device *dev)
{
	if (!dev || !dev->primary || !dev->primary->debugfs_root)
		return;
	debugfs_create_file("poulsback_placement", 0444, dev->primary->debugfs_root, NULL,
			    &colour_debugfs_fops);
}

#else

struct poulsback_colour_pool *
poulsback_colour_pool_create_host(const struct poulsback_colour_policy *pol,
				  const struct poulsback_page_ops *ops, void *ctx,
				  u32 max_cache_pages)
{
	struct poulsback_colour_pool *pool = calloc(1, sizeof(*pool));

	if (!pool)
		return NULL;
	pool_init(pool, pol, ops, ctx, max_cache_pages);
	return pool;
}

void poulsback_colour_pool_destroy_host(struct poulsback_colour_pool *pool)
{
	if (!pool)
		return;
	pool_shrink_pages(pool, ~0U, false);
	free(pool);
}

void **poulsback_colour_pool_alloc_host(struct poulsback_colour_pool *pool,
					enum poulsback_colour_class cls, u32 count, gfp_t gfp)
{
	return pool_alloc_pages(pool, cls, count, gfp);
}

void poulsback_colour_pool_free_host(struct poulsback_colour_pool *pool, void **pages, u32 count)
{
	if (!pages)
		return;
	pool_put_pages(pool, pages, count);
	free(pages);
}

void poulsback_colour_pool_put_host(struct poulsback_colour_pool *pool, void **pages, u32 count)
{
	pool_put_pages(pool, pages, count);
}

u32 poulsback_colour_pool_shrink_host(struct poulsback_colour_pool *pool, u32 nr_pages)
{
	return pool_shrink_pages(pool, nr_pages, true);
}

void poulsback_colour_pool_stats_host(const struct poulsback_colour_pool *pool,
				      enum poulsback_colour_class cls,
				      struct poulsback_colour_stats_snapshot *out)
{
	memset(out, 0, sizeof(*out));
	if (!pool || cls >= POULSBACK_COLOUR_CLASSES)
		return;
	*out = pool->stats[cls];
}

void poulsback_colour_pool_cache_host(const struct poulsback_colour_pool *pool,
				      struct poulsback_colour_cache_snapshot *out)
{
	memset(out, 0, sizeof(*out));
	if (!pool)
		return;
	*out = pool->cache;
}

#endif
