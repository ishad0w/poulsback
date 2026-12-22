// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "poulsback_colour.h"

#define MiB(x) ((u64)(x) << 20)
#define GiB(x) ((u64)(x) << 30)

#define FAKE_GFP_DIRECT_RECLAIM 0x400U
#define FAKE_GFP_KSWAPD 0x800U
#define FAKE_GFP_ACCOUNT 0x2000U

/* --- Placement policy and TOM derivation tests --- */

static void test_unknown_sch_geometry(void)
{
    static const struct {
        u32 ranks;
        u32 chip_width;
        u32 chip_mbit;
    } layouts[] = {
        {1, 16, 1024}, /* 512 MiB, A28 is B2. */
        {2, 16, 512},  /* 512 MiB, A28 depends on rank selection. */
        {1, 8, 512},   /* 512 MiB, A28 is R13. */
        {2, 8, 512},   /* 1 GiB, A28 is R13 within each rank. */
        {1, 16, 2048}, /* 1 GiB, A28 is B2 and A29 is R13. */
    };
    struct poulsback_colour_policy pol;
    size_t i;

    for (i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        u32 chips = 64 / layouts[i].chip_width;
        u64 tom = MiB(layouts[i].ranks * chips * (layouts[i].chip_mbit / 8));

        poulsback_colour_resolve(0x8086, 0x8100, tom, tom - MiB(32), false, &pol);
        assert(pol.enabled && pol.primary_bit == 18 && pol.secondary_bit == 0);
        assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x1003f));
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x10040));
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x00040));
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x00080));
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x00080));
        assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x0007f));
    }
}

static void test_policy_bits(void)
{
    struct poulsback_colour_policy pol;

    /* SCH 256 MiB is outside the supported RAM range. */
    poulsback_colour_resolve(0x8086, 0x8100, MiB(256), MiB(256), true, &pol);
    assert(!pol.enabled);
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x01000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x11000));

    /* A known board gets the coarse preferences only at 1 GiB. */
    poulsback_colour_resolve(0x8086, 0x8100, MiB(512), MiB(504), true, &pol);
    assert(pol.enabled && pol.primary_bit == 18 && pol.secondary_bit == 0);

    /* Measured 1 GiB SCH: A28 for DISPLAY and GPU, A29 only for DPM. */
    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    assert(pol.enabled);
    assert(pol.primary_bit == 28);
    assert(pol.secondary_bit == 29);
    /* DISPLAY = bit28=1 -> q1, q3 */
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x05000)); /* q0 */
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x15000));  /* q1 */
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x25000)); /* q2 */
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x35000));  /* q3 */
    /* GPU = primary bit28=0 only -> q0 and q2 */
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x05000));  /* q0 */
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x15000)); /* q1 */
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x25000));  /* q2 */
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x35000)); /* q3 */
    /* DPM = bit28=0, bit29=1 -> q2 (primary fallback matches q0 too) */
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x05000));
    assert(poulsback_colour_match_primary(&pol, POULSBACK_COLOUR_DPM, 0x05000));
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x15000));
    assert(!poulsback_colour_match_primary(&pol, POULSBACK_COLOUR_DPM, 0x15000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x25000));
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x35000));

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(512), true, &pol);
    assert(pol.enabled && pol.primary_bit == 28 && pol.secondary_bit == 0);

    /* SCH 2 GiB on 32-bit PAE (lowmem ~880 MiB < 1 GiB): A28 only. */
    poulsback_colour_resolve(0x8086, 0x8100, GiB(2), MiB(880), false, &pol);
    assert(pol.enabled);
    assert(pol.primary_bit == 28);
    assert(pol.secondary_bit == 0);
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, 0x15000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x05000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, 0x25000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x05000));

    /* SCH 2 GiB has no secondary preference even with more than 1 GiB lowmem. */
    poulsback_colour_resolve(0x8086, 0x8100, GiB(2), MiB(1536), true, &pol);
    assert(pol.enabled);
    assert(pol.primary_bit == 28);
    assert(pol.secondary_bit == 0);
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x45000));
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DPM, 0x05000));

    /* Non-SCH host bridges (e.g. 8086:4110), unsupported TOM, tiny lowmem -> OFF. */
    poulsback_colour_resolve(0x8086, 0x4110, GiB(2), MiB(880), false, &pol);
    assert(!pol.enabled);
    poulsback_colour_resolve(0x8086, 0x27a0, GiB(1), MiB(880), true, &pol);
    assert(!pol.enabled);
    poulsback_colour_resolve(0x8086, 0x8100, GiB(4), MiB(880), false, &pol);
    assert(!pol.enabled);
    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(256), false, &pol);
    assert(!pol.enabled);
}

static void test_tom_derivation(void)
{
    assert(poulsback_colour_derive_tom(0x3f800000, MiB(8), MiB(948)) == GiB(1));
    assert(poulsback_colour_derive_tom(0x1fc00000, MiB(4), MiB(460)) == MiB(512));
    assert(poulsback_colour_derive_tom(0x7f700000, MiB(8), MiB(1950)) == GiB(2));
    assert(poulsback_colour_derive_tom(0x3f800000, MiB(8), MiB(895)) == 0);
    assert(poulsback_colour_derive_tom(0x3f800000, MiB(8), MiB(512)) == 0);
    assert(poulsback_colour_derive_tom(0x3f800000, 0, MiB(948)) == 0);
    assert(poulsback_colour_derive_tom(0x3f800000, MiB(16), MiB(948)) == 0);
    assert(poulsback_colour_derive_tom(0, MiB(8), MiB(948)) == 0);
}

/* --- Fake page source for allocator, cache, shrinker and fallback tests --- */

struct fake_src {
    const u64 *seq;
    u32 seq_len;
    u32 seq_pos;
    bool prezeroed;
    bool fail_high_order;
    bool wrong_colour_stream;
    bool gpu_wrong_order8; /* order-8 blocks all display colour (A28 set), order 0 GPU colour */
    bool fail_order4;
    bool display_only; /* every block display colour (A28 set), as when the stash is full */
    u64 display_blocks;
    u64 order8_calls;
    u64 stream_order0_calls;
    u64 alloc_calls;
    u64 high_order_calls;
    u64 high_order_direct_reclaim;
    u64 high_order_account;
    u64 zero_calls;
    u64 live_pages;
    u64 clock_ns;
};

/* Flat fake page source where every page carries its parent block pointer,
 * so free_page works identically for order-0 and split blocks with zero leaks. */
struct flat_page {
    u64 pfn;
    bool zeroed;
    struct flat_block *owner;
};

struct flat_block {
    struct flat_page *pages;
    u32 count;
    u32 refs;
};

static void *flat_alloc_block(void *ctx, unsigned int order, gfp_t gfp, bool *prezeroed)
{
    struct fake_src *s = (struct fake_src *)ctx;
    struct flat_block *b;
    u32 n = 1U << order, i;
    u64 base_pfn;

    s->alloc_calls++;
    if (order == 8)
        s->order8_calls++;
    if ((s->wrong_colour_stream || s->fail_order4) && order == 4)
        return NULL;
    if (order > 0) {
        s->high_order_calls++;
        if (gfp & FAKE_GFP_DIRECT_RECLAIM)
            s->high_order_direct_reclaim++;
        if (gfp & FAKE_GFP_ACCOUNT)
            s->high_order_account++;
        if (s->fail_high_order)
            return NULL;
    }
    if (s->display_only) {
        /* Separate aligned regions per order, all with A28 set. */
        u64 blk_n = s->display_blocks++;

        base_pfn = order >= 8   ? 0x30000 + blk_n * 256
                   : order >= 4 ? 0x10000 + blk_n * 16
                                : 0x18000 + blk_n;
        assert(order >= 8 || base_pfn < (order >= 4 ? 0x18000U : 0x20000U));
    } else if (s->gpu_wrong_order8) {
        base_pfn =
            order == 8 ? 0x10000 + (s->order8_calls - 1) * 256 : 0x29000 + s->stream_order0_calls++;
    } else if (s->wrong_colour_stream) {
        /* Distinct aligned blocks in q0, then q2; order-0 pages occupy
         * a separate part of q2 beyond the order-8 prefix. */
        if (order == 8) {
            u64 block = s->order8_calls - 1;

            base_pfn = block < 256 ? block * 256 : 0x20000 + (block - 256) * 256;
        } else {
            base_pfn = 0x29000 + s->stream_order0_calls++;
        }
    } else {
        if (s->seq_pos >= s->seq_len)
            return NULL;
        base_pfn = s->seq[s->seq_pos++];
    }
    b = (struct flat_block *)calloc(1, sizeof(*b));
    assert(b != NULL);
    b->count = n;
    b->refs = n;
    b->pages = (struct flat_page *)calloc(n, sizeof(*b->pages));
    assert(b->pages != NULL);
    for (i = 0; i < n; i++) {
        b->pages[i].pfn = base_pfn + i;
        b->pages[i].zeroed = s->prezeroed;
        b->pages[i].owner = b;
    }
    s->live_pages += n;
    *prezeroed = s->prezeroed;
    return &b->pages[0];
}

static void flat_free_block(void *ctx, void *blk, unsigned int order)
{
    struct fake_src *s = (struct fake_src *)ctx;
    struct flat_page *p = (struct flat_page *)blk;
    struct flat_block *b = p->owner;

    assert(b->count == (1U << order));
    assert(b->refs == b->count);
    s->live_pages -= b->count;
    free(b->pages);
    free(b);
}

static void flat_split_block(void *ctx, void *blk, unsigned int order)
{
    struct flat_page *p = (struct flat_page *)blk;

    (void)ctx;
    assert(p->owner->count == (1U << order));
}

static void *flat_nth_page(void *ctx, void *blk, u32 index)
{
    struct flat_page *p = (struct flat_page *)blk;

    (void)ctx;
    assert(index < p->owner->count);
    return &p->owner->pages[index];
}

static void flat_free_page(void *ctx, void *page)
{
    struct fake_src *s = (struct fake_src *)ctx;
    struct flat_page *p = (struct flat_page *)page;
    struct flat_block *b = p->owner;

    assert(b->refs > 0);
    assert(s->live_pages > 0);
    s->live_pages--;
    if (--b->refs == 0) {
        free(b->pages);
        free(b);
    }
}

static u64 flat_pfn_of(void *ctx, void *blk)
{
    (void)ctx;
    return ((struct flat_page *)blk)->pfn;
}

static void flat_zero_page(void *ctx, void *page)
{
    struct fake_src *s = (struct fake_src *)ctx;

    s->zero_calls++;
    ((struct flat_page *)page)->zeroed = true;
}

static u64 flat_now_ns(void *ctx)
{
    struct fake_src *s = (struct fake_src *)ctx;

    s->clock_ns += 1000;
    return s->clock_ns;
}

static const struct poulsback_page_ops flat_ops = {
    .alloc_block = flat_alloc_block,
    .free_block = flat_free_block,
    .split_block = flat_split_block,
    .subpage = flat_nth_page,
    .release_page = flat_free_page,
    .pfn_of = flat_pfn_of,
    .zero_page = flat_zero_page,
    .now_ns = flat_now_ns,
};

static void test_policy_off(void)
{
    struct poulsback_colour_policy pol;
    u64 seq[] = {0x10000, 0x20000, 0x30000, 0x05000};
    struct fake_src src = {.seq = seq, .seq_len = 4, .prezeroed = false};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    void **pages;

    poulsback_colour_resolve(0x8086, 0x4110, GiB(2), MiB(880), false, &pol);
    assert(!pol.enabled);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);
    pages =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 4, FAKE_GFP_DIRECT_RECLAIM);
    assert(pages != NULL);
    assert(src.high_order_calls == 0);
    assert(src.alloc_calls == 4);
    assert(src.zero_calls == 4);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 0 && c.hits == 0 && c.stashed == 0);
    poulsback_colour_pool_free_host(pool, pages, 4);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_cache_stash_and_display_hit_and_prezero(void)
{
    struct poulsback_colour_policy pol;
    /* Buddy hands out two q1 (display) order-8 blocks, then one q0 and one q2. */
    u64 seq[] = {0x11000, 0x12000, 0x01000, 0x21000};
    struct fake_src src = {.seq = seq, .seq_len = 4, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    struct poulsback_colour_stats_snapshot st;
    void **gpu_pages, **disp_pages;
    u32 i;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);

    /* GPU requests 512 pages: rejects 0x11000 and 0x12000 into display cache,
	 * accepts both q0 (0x01000) and q2 (0x21000) because GPU is primary-only. */
    gpu_pages =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 512, FAKE_GFP_DIRECT_RECLAIM);
    assert(gpu_pages != NULL);
    assert(src.high_order_direct_reclaim == 0); /* high-order pass strips direct reclaim */
    assert(src.zero_calls == 0);                /* prezeroed -> no double clear_page */
    for (i = 0; i < 512; i++)
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, flat_pfn_of(&src, gpu_pages[i])));
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 512);
    assert(c.stashed == 512);

    /* DISPLAY requests 512 pages: served 100% from cache with ZERO new buddy calls! */
    u64 calls_before = src.alloc_calls;
    disp_pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 512,
                                                  FAKE_GFP_DIRECT_RECLAIM);
    assert(disp_pages != NULL);
    assert(src.alloc_calls == calls_before);
    for (i = 0; i < 512; i++)
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY,
                                      flat_pfn_of(&src, disp_pages[i])));
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 0);
    assert(c.hits == 512);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_DISPLAY, &st);
    assert(st.allocs == 1 && st.pages_matched == 512 && st.fb_primary_pages == 0 &&
           st.fb_any_pages == 0);

    poulsback_colour_pool_free_host(pool, gpu_pages, 512);
    poulsback_colour_pool_free_host(pool, disp_pages, 512);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_graded_fallback_levels(void)
{
    struct poulsback_colour_policy pol;
    /* DPM wants q2 (A28=0, A29=1). Give it:
	 * - 16 pages in q2 (level 0 full match)
	 * - 16 pages in q0 (level 1 primary-only match; stashed during L0, popped at L1)
	 * - 16 pages in q1 (level 2 any-page fallback; stashed during L0, popped at L2) */
    u64 seq[] = {0x22000, 0x02000, 0x12000};
    struct fake_src src = {.seq = seq, .seq_len = 3, .prezeroed = false};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    void **pages;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);

    pages =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DPM, 48, FAKE_GFP_DIRECT_RECLAIM);
    assert(pages != NULL);
    assert(src.zero_calls == 48); /* prezeroed=false -> every page zeroed */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_DPM, &st);
    assert(st.allocs == 1);
    assert(st.pages_matched == 16);
    assert(st.fb_primary_allocs == 1 && st.fb_primary_pages == 16);
    assert(st.fb_any_allocs == 1 && st.fb_any_pages == 16);

    poulsback_colour_pool_free_host(pool, pages, 48);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_cache_bound_and_shrinker(void)
{
    struct poulsback_colour_policy pol;
    /* 4 GPU-colour blocks (1024 pages) rejected while DISPLAY looks for 256 pages,
	 * with cache cap = 512 pages: only 512 pages stashed, excess freed, then shrunk.
	 * (A GPU search would stop at the first refused block.) */
    u64 seq[] = {0x01000, 0x02000, 0x03000, 0x04000, 0x11000};
    struct fake_src src = {.seq = seq, .seq_len = 5, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    void **pages;
    u32 freed;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 512);

    pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 256,
                                             FAKE_GFP_DIRECT_RECLAIM);
    assert(pages != NULL);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 512); /* strictly bounded by max_cache_pages */
    assert(src.live_pages == 768); /* 256 returned + 512 cached; 512 excess already freed */

    freed = poulsback_colour_pool_shrink_host(pool, 256);
    assert(freed == 256);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 256 && c.shrunk == 256);

    poulsback_colour_pool_free_host(pool, pages, 256);
    poulsback_colour_pool_destroy_host(pool); /* drains remaining 256 cached pages */
    assert(src.live_pages == 0);
}

static void test_small_bo_splits_order8_cache_and_skips_order4(void)
{
    struct poulsback_colour_policy pol;
    /* First GPU 256-page alloc stashes one display order-8 block (0x11000) into cache.
     * Then small DISPLAY BOs (count=1 and count=4) take their pages from that cached
     * block, keep the rest cached as one run, and issue no allocation at all (no
     * order-4 one either). */
    u64 seq[] = {0x11000, 0x01000, 0x15000, 0x15001, 0x15002, 0x15003, 0x15004};
    struct fake_src src = {.seq = seq, .seq_len = 7, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    void **gpu_pages, **small1, **small4;
    u64 hi_before, calls;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);

    gpu_pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 256,
                                                 FAKE_GFP_DIRECT_RECLAIM | FAKE_GFP_ACCOUNT);
    assert(gpu_pages != NULL);
    assert(src.high_order_direct_reclaim == 0);
    assert(src.high_order_account == 0); /* __GFP_ACCOUNT stripped on high-order scan */
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 256);

    hi_before = src.high_order_calls;
    calls = src.alloc_calls;
    small1 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 1,
                                              FAKE_GFP_DIRECT_RECLAIM | FAKE_GFP_ACCOUNT);
    assert(small1 != NULL);
    small4 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 4,
                                              FAKE_GFP_DIRECT_RECLAIM | FAKE_GFP_ACCOUNT);
    assert(small4 != NULL);
    /* No allocator call: both come from the cached block, whose other 251 pages stay. */
    assert(src.high_order_calls == hi_before && src.alloc_calls == calls);
    assert(flat_pfn_of(&src, small1[0]) == 0x11000 && flat_pfn_of(&src, small4[0]) == 0x11001 &&
           flat_pfn_of(&src, small4[3]) == 0x11004);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 251 && c.split == 2 && c.split_released == 0);

    poulsback_colour_pool_free_host(pool, small1, 1);
    poulsback_colour_pool_free_host(pool, small4, 4);
    poulsback_colour_pool_free_host(pool, gpu_pages, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_fragmented_400p_order0_no_truncation(void)
{
    struct poulsback_colour_policy pol;
    u64 seq[400];
    struct fake_src src = {.seq = seq, .seq_len = 400, .prezeroed = true, .fail_high_order = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    void **pages;
    u32 i;

    for (i = 0; i < 400; i++)
        seq[i] = 0x04000 + i; /* all matching GPU (q0) order-0 pages */

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);

    pages =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 400, FAKE_GFP_DIRECT_RECLAIM);
    assert(pages != NULL);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.allocs == 1);
    assert(st.pages_matched == 400);
    assert(st.fb_primary_pages == 0 && st.fb_any_pages == 0);

    poulsback_colour_pool_free_host(pool, pages, 400);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_display_order8_budget(u64 tom, u64 expected_calls)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.wrong_colour_stream = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot cache;
    struct poulsback_colour_stats_snapshot stats;
    void **pages;
    u32 i;

    poulsback_colour_resolve(0x8086, 0x8100, tom, MiB(880), tom == GiB(1), &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 120000);
    assert(pool != NULL);
    pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 1200,
                                             FAKE_GFP_DIRECT_RECLAIM | FAKE_GFP_ACCOUNT);
    assert(pages != NULL);
    assert(src.order8_calls == expected_calls);
    assert(src.high_order_direct_reclaim == 0 && src.high_order_account == 0);
    assert(src.zero_calls == 1200);
    for (i = 0; i < 1200; i++) {
        assert(((struct flat_page *)pages[i])->zeroed);
        assert(
            !poulsback_colour_match(&pol, POULSBACK_COLOUR_DISPLAY, flat_pfn_of(&src, pages[i])));
    }
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_DISPLAY, &stats);
    assert(stats.pages_matched == 0 && stats.fb_any_pages == 1200);
    poulsback_colour_pool_cache_host(pool, &cache);
    /* level 2 takes four cached blocks whole and splits a fifth for the last 176 pages */
    assert(cache.stashed == expected_calls * 256 && cache.hits == 1200 && cache.split == 1);
    poulsback_colour_pool_free_host(pool, pages, 1200);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void test_a18_block_boundaries(void)
{
    struct poulsback_colour_cache_snapshot cache;
    struct poulsback_colour_policy pol;
    u64 seq[17] = {0x10000, 0x10040};
    struct fake_src src = {.seq = seq, .seq_len = sizeof(seq) / sizeof(seq[0])};
    struct poulsback_colour_pool *pool;
    void **gpu, **display;
    u32 i;

    for (i = 1; i < 16; i++)
        seq[i + 1] = 0x10000 + (i / 4) * 128 + (i % 4) * 16;

    /* This order-8-aligned head matches GPU, while its 65th page matches DISPLAY. */
    poulsback_colour_resolve(0x8086, 0x8100, MiB(512), MiB(480), false, &pol);
    assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, seq[0]));
    assert(!poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, seq[0] + 64));
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);
    assert(pool != NULL);

    gpu = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 256, FAKE_GFP_ACCOUNT);
    assert(gpu != NULL && src.order8_calls == 0 && src.high_order_calls == 17);
    for (i = 0; i < 256; i++)
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, flat_pfn_of(&src, gpu[i])));

    display =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 16, FAKE_GFP_ACCOUNT);
    assert(display != NULL && src.alloc_calls == 17);
    for (i = 0; i < 16; i++)
        assert(flat_pfn_of(&src, display[i]) == seq[1] + i);
    poulsback_colour_pool_cache_host(pool, &cache);
    assert(cache.stashed == 16 && cache.hits == 16 && cache.cached_pages == 0);
    poulsback_colour_pool_free_host(pool, display, 16);
    poulsback_colour_pool_free_host(pool, gpu, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* --- Freed pages recycled into their colour --- */

static u64 charged_pfn = ~0ULL; /* a page the fake memcg charged: never kept */

static bool flat_recyclable(void *ctx, void *page)
{
    (void)ctx;
    return ((struct flat_page *)page)->pfn != charged_pfn;
}

static struct poulsback_page_ops recycle_ops(void)
{
    struct poulsback_page_ops ops = flat_ops;

    ops.recyclable = flat_recyclable;
    return ops;
}

static void dirty(void **pages, u32 n)
{
    for (u32 i = 0; i < n; i++)
        ((struct flat_page *)pages[i])->zeroed = false;
}

/* A freed GPU BO's pages serve the next GPU BO, zeroed again, with no search; a wrong-colour
 * page is never handed to a class; a charged page returns to the allocator. */
static void test_recycle_reuse(void)
{
    struct poulsback_colour_policy pol;
    /* one GPU (q0) and one display (q1) order-4 block, then a second GPU block */
    u64 seq[] = {0x01000, 0x11000, 0x02000};
    struct fake_src src = {.seq = seq, .seq_len = 3, .prezeroed = false};
    const struct poulsback_page_ops ops = recycle_ops();
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    struct poulsback_colour_stats_snapshot st;
    void **gpu, **display, **again;
    u64 calls;
    u32 i;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &ops, &src, 1024);
    gpu = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 16, FAKE_GFP_ACCOUNT);
    display =
        poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 16, FAKE_GFP_ACCOUNT);
    assert(gpu && display && src.alloc_calls == 2 && src.zero_calls == 32);
    dirty(gpu, 16), dirty(display, 16);
    poulsback_colour_pool_free_host(pool, gpu, 16);
    poulsback_colour_pool_free_host(pool, display, 16);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.recycled == 32 && c.cached_pages == 32 && src.live_pages == 32);

    /* the next GPU BO: the freed GPU pages, zeroed, no allocator call */
    calls = src.alloc_calls;
    again = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 16, FAKE_GFP_ACCOUNT);
    assert(again && src.alloc_calls == calls && src.zero_calls == 48);
    for (i = 0; i < 16; i++) {
        struct flat_page *p = again[i];
        assert(p->zeroed && p->pfn >= 0x01000 && p->pfn < 0x01010);
    }
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.hits == 16 && c.cached_pages == 16);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.pages_matched == 32 && st.rejected_pages == 0);

    /* the display pages left in the pool are never a GPU BO's: the next one searches */
    gpu = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 16, FAKE_GFP_ACCOUNT);
    assert(gpu && src.alloc_calls == calls + 1);
    for (i = 0; i < 16; i++)
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, flat_pfn_of(&src, gpu[i])));

    /* a charged page returns to the allocator */
    charged_pfn = 0x02003;
    poulsback_colour_pool_free_host(pool, gpu, 16);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.recycle_charged == 1 && !c.recycle_released && c.recycled == 32 + 15);
    charged_pfn = ~0ULL;

    poulsback_colour_pool_free_host(pool, again, 16);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* The cap holds: a freed page of one colour evicts the other colour's cached pages only while
 * that colour holds more; the shrinker drains recycled pages; policy off keeps nothing. */
static void test_recycle_cap_and_shrinker(void)
{
    struct poulsback_colour_policy pol, off;
    u64 seq[] = {0x11000, 0x11010, 0x01000, 0x01010};
    struct fake_src src = {.seq = seq, .seq_len = 4, .prezeroed = false};
    const struct poulsback_page_ops ops = recycle_ops();
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    void **d1, **d2, **g1, **g2;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &ops, &src, 32);
    d1 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 16, 0);
    d2 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 16, 0);
    g1 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 16, 0);
    g2 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 16, 0);
    assert(d1 && d2 && g1 && g2 && src.live_pages == 64);
    poulsback_colour_pool_free_host(pool, d1, 16);
    poulsback_colour_pool_free_host(pool, d2, 16);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 32 && c.recycled == 32);
    /* GPU pages evict display pages until both hold 16, then return to the allocator */
    poulsback_colour_pool_free_host(pool, g1, 16);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 32 && c.recycle_evicted == 16 && c.recycled == 48 &&
           c.recycle_released == 0);
    poulsback_colour_pool_free_host(pool, g2, 16);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 32 && c.recycle_evicted == 16 && c.recycle_released == 16);
    assert(src.live_pages == 32);
    /* the shrinker frees recycled pages as it frees blocks */
    assert(poulsback_colour_pool_shrink_host(pool, 64) == 32);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 0 && src.live_pages == 0);
    poulsback_colour_pool_destroy_host(pool);

    /* colouring off (GMA 600): freed pages return at once */
    poulsback_colour_resolve(0x8086, 0x4110, GiB(2), MiB(880), false, &off);
    src = (struct fake_src){.seq = seq, .seq_len = 4, .prezeroed = false};
    pool = poulsback_colour_pool_create_host(&off, &ops, &src, 1024);
    g1 = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 4, 0);
    assert(g1);
    poulsback_colour_pool_free_host(pool, g1, 4);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.recycled == 0 && c.cached_pages == 0 && src.live_pages == 0);
    poulsback_colour_pool_destroy_host(pool);
}

/* A request smaller than every cached block of its colour splits one instead of searching:
 * the quake lightmap case (64 pages) beside GPU-colour order-8 blocks that a display search
 * stashed. The rest stays cached as one run in the slot and room the taken entry left; a run
 * serves the next requests and the shrinker frees its pages. */
static void test_split_serves_smaller_requests(void)
{
    struct poulsback_colour_policy pol;
    /* the display search meets two GPU (q0) order-8 blocks, then takes a display one */
    u64 seq[] = {0x01000, 0x02000, 0x11000};
    struct fake_src src = {.seq = seq, .seq_len = 3, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    struct poulsback_colour_stats_snapshot st;
    void **disp, *lm[5];
    u64 calls;
    u32 i, k;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);
    disp = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 256, FAKE_GFP_ACCOUNT);
    assert(disp != NULL);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 512 && c.stashed == 512);

    calls = src.alloc_calls;
    for (k = 0; k < 5; k++) {
        lm[k] = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 64, FAKE_GFP_ACCOUNT);
        assert(lm[k] != NULL);
        for (i = 0; i < 64; i++) {
            struct flat_page *p = ((struct flat_page **)lm[k])[i];
            assert(p->zeroed && poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, p->pfn));
        }
    }
    assert(src.alloc_calls == calls && src.zero_calls == 0);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 512 - 320 && c.split == 4 &&
           c.split_released == 0); /* the 4th takes a 64-page run whole */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.allocs == 5 && st.pages_matched == 320 && st.rejected_pages == 0);
    /* pages handed out are distinct */
    for (k = 0; k < 5; k++)
        for (i = 0; i < 64; i++) {
            u32 k2, j;
            for (k2 = 0; k2 < 5; k2++)
                for (j = 0; j < 64; j++)
                    assert((k2 == k && j == i) || ((void **)lm[k])[i] != ((void **)lm[k2])[j]);
        }
    /* the shrinker frees run pages and split blocks without leaks */
    assert(poulsback_colour_pool_shrink_host(pool, 4096) == 192);
    for (k = 0; k < 5; k++)
        poulsback_colour_pool_free_host(pool, lm[k], 64);
    poulsback_colour_pool_free_host(pool, disp, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);

    /* a full cache: the rest fits in the room the split entry left */
    src = (struct fake_src){.seq = seq, .seq_len = 3, .prezeroed = true};
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 512);
    disp = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 256, FAKE_GFP_ACCOUNT);
    assert(disp != NULL);
    lm[0] = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 64, FAKE_GFP_ACCOUNT);
    assert(lm[0] != NULL);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.split == 1 && c.split_released == 0 && c.cached_pages == 448);
    poulsback_colour_pool_free_host(pool, lm[0], 64);
    poulsback_colour_pool_free_host(pool, disp, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* A GPU-class search allocates at most 8 order-8 blocks beyond the ones it needs (each one
 * 1 MiB the page allocator zeroed), stashed or not, before it goes on at orders 4 and 0;
 * DISPLAY keeps its budget. Every order-8 block here is the other colour, the cache has room. */
static void test_gpu_order8_budget(void)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.gpu_wrong_order8 = true, .fail_order4 = true, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_cache_snapshot c;
    void **pages;
    u32 i;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 120000);
    assert(pool != NULL);
    pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 256, FAKE_GFP_ACCOUNT);
    assert(pages != NULL);
    assert(src.order8_calls == (256 >> 8) + 8);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.stashed == src.order8_calls * 256);
    for (i = 0; i < 256; i++) {
        assert(((struct flat_page *)pages[i])->zeroed);
        assert(poulsback_colour_match(&pol, POULSBACK_COLOUR_GPU, flat_pfn_of(&src, pages[i])));
    }
    poulsback_colour_pool_free_host(pool, pages, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* A split of a block that was not zeroed zeroes the pages it hands out and keeps the rest
 * unzeroed; the next request from that run zeroes its own. */
static void test_split_unzeroed_block(void)
{
    struct poulsback_colour_policy pol;
    u64 seq[] = {0x01000, 0x11000};
    struct fake_src src = {.seq = seq, .seq_len = 2, .prezeroed = false};
    struct poulsback_colour_pool *pool;
    void **disp, **a, **b;
    u32 i;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1024);
    disp = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 256, 0);
    assert(disp != NULL && src.zero_calls == 256);
    a = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 10, 0);
    assert(a != NULL && src.zero_calls == 266);
    assert(src.seq_pos == 2); /* no allocation: the GPU-colour stash split */
    b = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, 20, 0);
    assert(b != NULL && src.zero_calls == 286);
    for (i = 0; i < 20; i++)
        assert(((struct flat_page *)b[i])->zeroed && flat_pfn_of(&src, b[i]) == 0x0100a + i);
    poulsback_colour_pool_free_host(pool, a, 10);
    poulsback_colour_pool_free_host(pool, b, 20);
    poulsback_colour_pool_free_host(pool, disp, 256);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void **gpu_alloc(struct poulsback_colour_pool *pool, u32 count)
{
    void **pages = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_GPU, count, 0);

    assert(pages != NULL);
    return pages;
}

/* A small request gives up after 4 rejects per page, not 256. */
static void test_order0_reject_budget_scales(void)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.display_only = true, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    void **a, **b;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 120000);
    a = gpu_alloc(pool, 1);
    assert(src.alloc_calls == 4 + 1); /* 4 rejects, then the plain fallback page */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.rejected_pages == 4 && st.fb_any_allocs == 1 && st.skipped_allocs == 0);
    /* The cache holds nothing of the other colour: the next one searches again. */
    b = gpu_alloc(pool, 3);
    assert(src.alloc_calls == 5 + 12 + 3);
    poulsback_colour_pool_free_host(pool, a, 1);
    poulsback_colour_pool_free_host(pool, b, 3);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

static void free_all(struct poulsback_colour_pool *pool, void ***held, const u32 *sizes, u32 n)
{
    u32 i;

    for (i = 0; i < n; i++)
        poulsback_colour_pool_free_host(pool, held[i], sizes[i]);
}

#define HOLD(sz) (sizes[n] = (sz), held[n++] = gpu_alloc(pool, (sz)))

/* A GPU search that falls back with the stash stuck (cap full, mostly the other colour)
 * makes the next GPU allocations skip the search and take the stash: 16 of them, then 32
 * after the next futile search; a search without fallback resets the run length, and
 * DISPLAY never counts a skip. */
static void test_gpu_futile_search_skips(void)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.display_only = true, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    struct poulsback_colour_cache_snapshot c;
    void **held[80], **d;
    u32 sizes[80], i, n = 0;
    u64 calls, seq[] = {0x05000, 0x05010};

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    /* Cap 1,600: the first search's 100 order-4 rejects fill it with display colour. */
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1600);
    HOLD(64);
    assert(src.alloc_calls == 100 + 256); /* 256 order-0 rejects given back */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.fb_any_allocs == 1 && st.fb_any_pages == 64 && st.skipped_allocs == 0);

    calls = src.alloc_calls;
    for (i = 0; i < 16; i++)
        HOLD(4);
    assert(src.alloc_calls == calls); /* served by the stash, no search */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.skipped_allocs == 16 && st.fb_any_allocs == 17 && st.allocs == 17);
    poulsback_colour_pool_cache_host(pool, &c);
    assert(c.cached_pages == 1600 - 64 - 16 * 4);

    /* The 17th searches again (and refills the cap), falls back, and the next run is 32. */
    HOLD(16);
    assert(src.alloc_calls > calls);
    calls = src.alloc_calls;
    for (i = 0; i < 32; i++)
        HOLD(1);
    assert(src.alloc_calls == calls);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.skipped_allocs == 48);

    /* DISPLAY takes its own colour from the stash and never counts a skip. */
    d = poulsback_colour_pool_alloc_host(pool, POULSBACK_COLOUR_DISPLAY, 16, 0);
    assert(d != NULL);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_DISPLAY, &st);
    assert(st.skipped_allocs == 0 && st.pages_matched == 16);

    /* GPU colour offered again: the search needs no fallback and resets the run. */
    src.display_only = false;
    src.seq = seq;
    src.seq_len = 2;
    HOLD(16);
    HOLD(16);
    assert(src.seq_pos == 2); /* both searched */
    src.seq = NULL;
    src.seq_len = 0;

    /* The next futile search starts over at 16. */
    src.display_only = true;
    HOLD(16);
    calls = src.alloc_calls;
    for (i = 0; i < 16; i++)
        HOLD(1);
    assert(src.alloc_calls == calls);
    HOLD(1);
    assert(src.alloc_calls > calls);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.skipped_allocs == 64);

    poulsback_colour_pool_free_host(pool, d, 16);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* No run starts while the stash has room (a fallback alone is not futile), and a run ends
 * as soon as the stash is no longer stuck. The order-0 budget caps at 256 rejects. */
static void test_gpu_skip_needs_stuck_stash(void)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.display_only = true, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    void **held[8];
    u32 sizes[8], n = 0;
    u64 calls;

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 120000);
    HOLD(128);
    assert(src.alloc_calls == 104 + 256); /* order-0: min(256, 4 x 128) rejects */
    calls = src.alloc_calls;
    HOLD(16);
    assert(src.alloc_calls > calls); /* the cap had room: searched again */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.fb_any_allocs == 2 && st.skipped_allocs == 0);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);

    n = 0;
    memset(&src, 0, sizeof(src));
    src.display_only = true;
    src.prezeroed = true;
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1600);
    HOLD(64); /* stuck: run of 16 */
    calls = src.alloc_calls;
    HOLD(512); /* skipped; the cache falls to 1,024 of 1,600 */
    assert(src.alloc_calls == calls);
    HOLD(16); /* not stuck any more: searches, the run is over */
    assert(src.alloc_calls > calls);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.skipped_allocs == 1);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

/* With the stash stuck, a large GPU create skips the order-8 pass and its order-4 pass
 * stops after 4 rejects (the cap still takes some of them, so it is bounded by its
 * allocations too). */
static void test_stuck_large_create_bounded(void)
{
    struct poulsback_colour_policy pol;
    struct fake_src src = {.display_only = true, .prezeroed = true};
    struct poulsback_colour_pool *pool;
    struct poulsback_colour_stats_snapshot st;
    void **held[24];
    u32 sizes[24], i, n = 0;
    u64 calls, o8, rej0;
    u64 seq[64];

    poulsback_colour_resolve(0x8086, 0x8100, GiB(1), MiB(880), true, &pol);
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 1600);
    HOLD(64); /* stuck: a run of 16 */
    for (i = 0; i < 16; i++)
        HOLD(1);
    /* Stuck, but the order-4 stream is the GPU's colour: the bound costs nothing. */
    for (i = 0; i < 64; i++)
        seq[i] = 0x05000 + i * 16;
    src.display_only = false;
    o8 = src.order8_calls;
    src.seq = seq;
    src.seq_len = 64;
    src.seq_pos = 0;
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    rej0 = st.rejected_pages;
    HOLD(1024);
    assert(src.seq_pos == 64 && src.order8_calls == o8); /* order 8 skipped, order 4 all GPU */
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.rejected_pages == rej0);
    src.seq = NULL;
    src.seq_len = 0;
    src.display_only = true;
    calls = src.alloc_calls;
    o8 = src.order8_calls;
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    rej0 = st.rejected_pages;
    HOLD(1024); /* searches: the run is over */
    assert(src.order8_calls == o8);
    /* order 4: 5 stashed until the cap, then 4 given back; order 0: 256 rejects */
    assert(src.alloc_calls - calls == 5 + 4 + 256);
    poulsback_colour_pool_stats_host(pool, POULSBACK_COLOUR_GPU, &st);
    assert(st.allocs == 19 && st.rejected_pages - rej0 == 5 * 16 + 4 * 16 + 256);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);

    /* Room for one order-8 block (cap 400): the order-8 pass stops at the first refusal. */
    n = 0;
    memset(&src, 0, sizeof(src));
    src.display_only = true;
    src.prezeroed = true;
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 400);
    HOLD(1024);
    assert(src.order8_calls == 2);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);

    /* Not stuck (room in the cap): the order-8 pass runs as before. */
    n = 0;
    memset(&src, 0, sizeof(src));
    src.display_only = true;
    src.prezeroed = true;
    pool = poulsback_colour_pool_create_host(&pol, &flat_ops, &src, 120000);
    HOLD(1024);
    assert(src.order8_calls == (1024 >> 8) + 8);
    free_all(pool, held, sizes, n);
    poulsback_colour_pool_destroy_host(pool);
    assert(src.live_pages == 0);
}

int main(void)
{
    test_unknown_sch_geometry();
    test_policy_bits();
    test_tom_derivation();
    test_policy_off();
    test_cache_stash_and_display_hit_and_prezero();
    test_graded_fallback_levels();
    test_cache_bound_and_shrinker();
    test_small_bo_splits_order8_cache_and_skips_order4();
    test_fragmented_400p_order0_no_truncation();
    test_display_order8_budget(GiB(2), 36);
    test_display_order8_budget(GiB(1), 388);
    test_a18_block_boundaries();
    test_recycle_reuse();
    test_recycle_cap_and_shrinker();
    test_split_serves_smaller_requests();
    test_gpu_order8_budget();
    test_split_unzeroed_block();
    test_order0_reject_budget_scales();
    test_gpu_futile_search_skips();
    test_gpu_skip_needs_stuck_stash();
    test_stuck_large_create_bounded();
    puts("test_poulsback_colour: OK");
    return 0;
}
