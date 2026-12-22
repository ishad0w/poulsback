// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#ifndef POULSBACK_WCPOOL_H
#define POULSBACK_WCPOOL_H

#include "poulsback_colour.h"

/* Write-combined pages of freed CPU_WC BOs, kept WC for the next CPU_WC create of the same colour
 * class (docs/internals/kernel/memory.md, "WC page pool"). */
#define POULSBACK_WCPOOL_MAX_PAGES 4096U
#define POULSBACK_WCPOOL_LOWMEM_DIV 48U
#define POULSBACK_WCPOOL_AGE_NS 2000000000ULL

/* In pages unless named ns. */
struct poulsback_wcpool_stats {
	u32 pages;
	u32 bound;
	u64 hit_pages;
	u64 miss_pages;
	u64 memcg_skip_pages;
	u64 adds;
	u64 rel_age;
	u64 rel_evict;
	u64 rel_shrink;
	u64 rel_teardown;
	u64 restore_fail;
	u64 wc_ns;
	u64 wc_pages;
	u64 wb_ns;
	u64 wb_pages;
};

/* The pool's page backend, shared by the kernel and host tests. */
struct poulsback_wcpool_ops {
	int (*set_wc)(void *ctx, void **pages, u32 count);
	int (*set_wb)(void *ctx, void **pages, u32 count);
	/* Zero a WC page through its WC direct-map address. */
	void (*zero_wc)(void *ctx, void *page);
	bool (*sole_ref)(void *ctx, void *page);
	/* The page's memcg and the caller's, compared only, both under one RCU read section; NULL:
	 * uncharged. */
	const void *(*page_memcg)(void *ctx, void *page);
	const void *(*caller_memcg)(void *ctx);
	u64 (*now_ns)(void *ctx);
	void **(*colour_alloc)(void *ctx, enum poulsback_colour_class cls, u32 count, gfp_t gfp);
	/* To the colour pool, or to the page allocator; the caller keeps the array. */
	void (*colour_put)(void *ctx, void **pages, u32 count);
	void (*free_pages)(void *ctx, void **pages, u32 count);
	/* Keeps the module loaded for good: pool pages are held (HOLD). */
	void (*hold_module)(void *ctx);
};

#ifdef __KERNEL__

struct page;

void poulsback_wcpool_init(u64 lowmem_pages, bool coloured);
void poulsback_wcpool_fini(void);
/* All-WC pages for a CPU_WC BO of class cls, or an error: -EIO when a failed WB
 * restore holds pages the create allocated or took (HOLD), else with nothing held. */
int poulsback_wcpool_alloc(enum poulsback_colour_class cls, u32 count, gfp_t gfp,
			   struct page ***out);
/* Frees a CPU_WC BO's pages and the array. An error is a failed WB restore: both stay held
 * (HOLD). */
int poulsback_wcpool_free(enum poulsback_colour_class cls, struct page **pages, u32 count);
void poulsback_wcpool_stats(struct poulsback_wcpool_stats *out);

#else

struct poulsback_wcpool;

struct poulsback_wcpool *poulsback_wcpool_create_host(const struct poulsback_wcpool_ops *ops,
						      void *ctx, u64 lowmem_pages, bool coloured);
void poulsback_wcpool_destroy_host(struct poulsback_wcpool *pool);
int poulsback_wcpool_alloc_host(struct poulsback_wcpool *pool, enum poulsback_colour_class cls,
				u32 count, gfp_t gfp, void ***out);
int poulsback_wcpool_free_host(struct poulsback_wcpool *pool, enum poulsback_colour_class cls,
			       void **pages, u32 count);
void poulsback_wcpool_age_host(struct poulsback_wcpool *pool);
u32 poulsback_wcpool_shrink_host(struct poulsback_wcpool *pool, u32 nr_pages);
void poulsback_wcpool_teardown_host(struct poulsback_wcpool *pool);
/* Oldest first. */
u32 poulsback_wcpool_pages_host(struct poulsback_wcpool *pool, void **out);
void poulsback_wcpool_stats_host(const struct poulsback_wcpool *pool,
				 struct poulsback_wcpool_stats *out);

#endif

#endif
