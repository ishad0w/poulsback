// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The WC page pool (kernel/memory/poulsback_wcpool.c) over the real colour pool
 * (SCH 2 GiB placement, recycling on) on a fake page source, with fake page
 * attributes, references, memcgs and clock. Every page has one owner: the page
 * allocator, the colour cache, a test BO, the WC pool, or HOLD after a failed
 * WB restore. After every step the WC pool's pages are exactly the WC pages no
 * one else owns, within the bound. The arrays, the locks and the clock are the
 * kernel model's, which aborts on a sleep under a spinlock. CPU evidence only. */
#define kern_now_ns colour_now_ns /* both files have one */
#include "colour_pool.h"
#undef kern_now_ns
#include "../../kernel/memory/poulsback_wcpool.c"

#define NPAGES 4096U

enum owner { BUDDY, COLOUR, TAKEN, BO, HELD };

struct mpage {
    enum owner owner; /* TAKEN: out of the page allocator, not yet a BO's */
    bool wc;
    bool dirty;
    u32 refs;
    const void *memcg;
};

static struct mpage mp[NPAGES];
static u32 free_stack[NPAGES], free_top;
static int memcg_a, memcg_b;
static const void *cur_memcg;
static u32 colour_fail_in; /* as the model's wc_fail_in and wb_fail_in */
static u64 wc_calls, wb_calls, zeroed;
static u32 module_holds;
static struct poulsback_wcpool *the_pool;
static void (*colour_alloc_hook)(struct poulsback_wcpool *pool); /* another thread, mid-create */

static u32 idx(const void *page)
{
    u32 i = (u32)((const struct mpage *)page - mp);

    assert(i < NPAGES);
    return i;
}

/* --- The colour pool's page source --- */

static void *src_alloc_block(void *ctx, unsigned int order, gfp_t gfp, bool *prezeroed)
{
    struct mpage *p;

    (void)ctx;
    sleeps();
    *prezeroed = false;
    if (order || !free_top)
        return NULL;
    p = &mp[free_stack[--free_top]];
    assert(p->owner == BUDDY && !p->wc);
    p->owner = TAKEN;
    p->refs = 1;
    p->memcg = (gfp & __GFP_ACCOUNT) ? cur_memcg : NULL;
    return p;
}

static void src_release(void *ctx, void *page)
{
    struct mpage *p = page;

    (void)ctx;
    assert(p->owner == TAKEN || p->owner == COLOUR);
    assert(!p->wc);
    p->owner = BUDDY;
    p->memcg = NULL;
    free_stack[free_top++] = idx(p);
}

static void src_free_block(void *ctx, void *blk, unsigned int order)
{
    assert(order == 0);
    src_release(ctx, blk);
}

static void src_split(void *ctx, void *blk, unsigned int order)
{
    (void)ctx, (void)blk, (void)order;
    assert(0);
}

static void *src_subpage(void *ctx, void *blk, u32 index)
{
    (void)ctx;
    assert(index == 0);
    return blk;
}

/* Odd pages carry A28 (DISPLAY colour), even ones not (GPU colour). */
static u64 src_pfn(void *ctx, void *blk)
{
    u32 i = idx(blk);

    (void)ctx;
    return (i & 1U ? 0x10000ULL : 0) | i;
}

static void src_zero(void *ctx, void *page)
{
    (void)ctx;
    ((struct mpage *)page)->dirty = false;
}

static u64 src_now(void *ctx)
{
    (void)ctx;
    return clock_ns;
}

static bool src_recyclable(void *ctx, void *page)
{
    struct mpage *p = page;

    (void)ctx;
    return p->refs == 1 && !p->memcg;
}

static const struct poulsback_page_ops src_ops = {
    .alloc_block = src_alloc_block,
    .free_block = src_free_block,
    .split_block = src_split,
    .subpage = src_subpage,
    .release_page = src_release,
    .pfn_of = src_pfn,
    .zero_page = src_zero,
    .now_ns = src_now,
    .recyclable = src_recyclable,
};

/* --- The WC pool's backend: attributes, memcg, clock and the colour pool --- */

static struct poulsback_colour_pool *colour;

/* A failure leaves the pages WC, as x86 can (UC- set first, then WC, and its
 * error path restores no attribute): only a WB restore returns them. */
static int wc_set_wc(void *ctx, void **pages, u32 count)
{
    u32 i;

    (void)ctx;
    sleeps();
    wc_calls++;
    for (i = 0; i < count; i++) {
        struct mpage *p = pages[i];

        assert(p->owner == TAKEN && !p->wc);
        p->wc = true;
    }
    return ends(&wc_fail_in) ? -12 : 0;
}

/* A failed restore leaves the pages WC: they are held for good. */
static int wc_set_wb(void *ctx, void **pages, u32 count)
{
    bool fail = ends(&wb_fail_in);
    u32 i;

    (void)ctx;
    sleeps();
    wb_calls++;
    for (i = 0; i < count; i++) {
        struct mpage *p = pages[i];

        assert(p->wc && p->owner != BUDDY && p->owner != COLOUR);
        if (fail)
            p->owner = HELD;
        else
            p->wc = false;
    }
    return fail ? -12 : 0;
}

/* The WC zero of a reused page. */
static void wc_zero(void *ctx, void *page)
{
    struct mpage *p = page;

    (void)ctx;
    assert(p->wc);
    p->dirty = false;
    zeroed++;
}

static bool wc_sole_ref(void *ctx, void *page)
{
    (void)ctx;
    return ((struct mpage *)page)->refs == 1;
}

static const void *wc_page_memcg(void *ctx, void *page)
{
    (void)ctx;
    return ((struct mpage *)page)->memcg;
}

static const void *wc_caller_memcg(void *ctx)
{
    (void)ctx;
    return cur_memcg;
}

/* Clock reads only see time pass when a test moves it. */
static u64 wc_clock(void *ctx)
{
    (void)ctx;
    return clock_ns;
}

static void **wc_colour_alloc(void *ctx, enum poulsback_colour_class cls, u32 count, gfp_t gfp)
{
    void **pages;
    u32 i;

    (void)ctx;
    if (colour_alloc_hook) {
        void (*hook)(struct poulsback_wcpool *pool) = colour_alloc_hook;

        colour_alloc_hook = NULL;
        hook(the_pool);
    }
    if (ends(&colour_fail_in))
        return NULL;
    pages = pool_alloc_pages(colour, cls, count, gfp);
    for (i = 0; pages && i < count; i++) {
        struct mpage *p = pages[i];

        assert(!p->wc && (p->owner == TAKEN || p->owner == COLOUR));
        p->owner = TAKEN;
    }
    return pages;
}

/* A page reaches the colour pool only after its WB restore. */
static void wc_colour_put(void *ctx, void **pages, u32 count)
{
    u32 i;

    (void)ctx;
    for (i = 0; i < count; i++) {
        struct mpage *p = pages[i];

        assert(!p->wc && p->owner != BUDDY && p->owner != COLOUR && p->owner != HELD);
        p->owner = COLOUR;
    }
    pool_put_pages(colour, pages, count);
}

/* Shrinker batches go to the page allocator, after their WB restore. */
static void wc_free_pages(void *ctx, void **pages, u32 count)
{
    u32 i;

    for (i = 0; i < count; i++)
        src_release(ctx, pages[i]);
}

static void wc_hold_module(void *ctx)
{
    (void)ctx;
    module_holds++;
}

static const struct poulsback_wcpool_ops wc_ops = {
    .set_wc = wc_set_wc,
    .set_wb = wc_set_wb,
    .zero_wc = wc_zero,
    .sole_ref = wc_sole_ref,
    .page_memcg = wc_page_memcg,
    .caller_memcg = wc_caller_memcg,
    .now_ns = wc_clock,
    .colour_alloc = wc_colour_alloc,
    .colour_put = wc_colour_put,
    .free_pages = wc_free_pages,
    .hold_module = wc_hold_module,
};

/* --- A pool of the test's own, used as the module uses its one --- */

static void wc_age(struct poulsback_wcpool *pool)
{
    release_oldest(pool, U32_MAX, true, &pool->st.rel_age, false);
}

static void wc_age_due(struct work_struct *work)
{
    wc_age(container_of(work, struct poulsback_wcpool, age_work.work));
}

static struct poulsback_wcpool *wc_create(u64 lowmem_pages, bool coloured)
{
    struct poulsback_wcpool *pool = calloc(1, sizeof(*pool));
    const u32 bound = pool_bound(lowmem_pages);

    assert(pool);
    pool->ops = &wc_ops;
    pool->age_work.work.func = wc_age_due;
    spin_lock_init(&pool->lock);
    pool_setup(pool, kvmalloc_array(bound, sizeof(*pool->ring), GFP_KERNEL),
               kvmalloc_array(bound, sizeof(*pool->scratch), GFP_KERNEL), bound, coloured);
    return pool;
}

static u32 wc_shrink(struct poulsback_wcpool *pool, u32 nr_pages)
{
    return release_oldest(pool, nr_pages, false, &pool->st.rel_shrink, true);
}

static void wc_teardown(struct poulsback_wcpool *pool)
{
    pool->ready = false;
    cancel_delayed_work_sync(&pool->age_work);
    release_oldest(pool, U32_MAX, false, &pool->st.rel_teardown, false);
}

static void wc_destroy(struct poulsback_wcpool *pool)
{
    wc_teardown(pool);
    kvfree(pool->ring);
    kvfree(pool->scratch);
    free(pool);
}

/* Oldest first. */
static u32 wc_pages_of(struct poulsback_wcpool *pool, void **out)
{
    u32 i;

    for (i = 0; i < pool->st.pages; i++)
        out[i] = ring_at(pool, i)->page;
    return pool->st.pages;
}

/* --- Test BOs and the invariant --- */

static struct poulsback_wcpool *setup(u32 bound, bool coloured)
{
    struct poulsback_colour_policy pol;
    struct poulsback_wcpool *pool;
    u32 i;

    memset(mp, 0, sizeof(mp));
    free_top = 0;
    for (i = NPAGES; i > 0; i--)
        free_stack[free_top++] = i - 1;
    cur_memcg = NULL;
    clock_ns = 10 * SEC;
    wc_fail_in = wb_fail_in = colour_fail_in = 0;
    wc_calls = wb_calls = zeroed = 0;
    module_holds = 0;
    colour_alloc_hook = NULL;
    poulsback_colour_resolve(0x8086, 0x8100, 2048ULL << 20, 880ULL << 20, false, &pol);
    assert(pol.enabled && pol.primary_bit == 28);
    colour = colour_create(&pol, &src_ops, NULL, NPAGES);
    pool = wc_create((u64)bound * POULSBACK_WCPOOL_LOWMEM_DIV, coloured);
    assert(colour && pool);
    the_pool = pool;
    return pool;
}

static struct poulsback_wcpool_stats stats(const struct poulsback_wcpool *pool)
{
    return pool->st;
}

/* The pool's pages are the WC pages no BO holds and no failed restore held,
 * each in the ring once; a page in the page allocator or the colour cache is
 * never WC. */
static void check(struct poulsback_wcpool *pool)
{
    struct poulsback_wcpool_stats st = stats(pool);
    static void *ring[NPAGES];
    static bool seen[NPAGES];
    u32 i, pooled = 0, n = wc_pages_of(pool, ring);

    memset(seen, 0, sizeof(seen));
    assert(n == st.pages);
    for (i = 0; i < n; i++) {
        assert(!seen[idx(ring[i])] && mp[idx(ring[i])].owner == TAKEN);
        seen[idx(ring[i])] = true;
    }

    for (i = 0; i < NPAGES; i++) {
        const struct mpage *p = &mp[i];

        if (p->owner == BUDDY || p->owner == COLOUR)
            assert(!p->wc);
        if (p->owner == TAKEN) {
            assert(p->wc);
            pooled++;
        }
    }
    assert(pooled == st.pages && st.pages <= st.bound);
}

static void **create(struct poulsback_wcpool *pool, enum poulsback_colour_class cls, u32 count,
                     gfp_t gfp)
{
    void **pages = NULL;
    u32 i;

    if (pool_alloc(pool, cls, count, gfp, &pages))
        return NULL;
    for (i = 0; i < count; i++) {
        struct mpage *p = pages[i];

        assert(p->wc && !p->dirty && p->owner == TAKEN);
        p->owner = BO;
        p->dirty = true; /* the client writes it */
    }
    check(pool);
    return pages;
}

/* bo_free drops the BO's charge exactly when this returns 0, pool or not. */
static int destroy(struct poulsback_wcpool *pool, enum poulsback_colour_class cls, void **pages,
                   u32 count)
{
    u32 i;
    int ret;

    for (i = 0; i < count; i++)
        ((struct mpage *)pages[i])->owner = TAKEN;
    ret = pool_free(pool, cls, pages, count);
    if (ret) {
        for (i = 0; i < count; i++)
            assert(((struct mpage *)pages[i])->owner == HELD);
        kvfree(pages);
    }
    check(pool);
    return ret;
}

static void finish(struct poulsback_wcpool *pool)
{
    u32 i;

    wc_destroy(pool);
    colour_destroy(colour);
    for (i = 0; i < NPAGES; i++)
        assert(mp[i].owner == BUDDY || mp[i].owner == HELD);
}

static bool same_pages(void **a, const u32 *b, u32 count)
{
    u32 i;

    for (i = 0; i < count; i++)
        if (idx(a[i]) != b[i])
            return false;
    return true;
}

/* --- Tests --- */

static void test_bound(void)
{
    struct poulsback_wcpool *pool = setup(64, true);

    /* 860 MiB lowmem: 4096 pages (16 MiB); 100 MiB: lowmem / 48. */
    assert(stats(pool).bound == 64);
    wc_destroy(pool);
    pool = wc_create(860ULL << 8, true);
    assert(stats(pool).bound == 4096);
    wc_destroy(pool);
    pool = wc_create(100ULL << 8, true);
    assert(stats(pool).bound == (100U << 8) / 48);
    finish(pool);
}

/* A freed WC BO's pages wait WC with no attribute call; the next create of its
 * class takes them with no attribute call, zeroed, and frees succeed. */
static void test_reuse(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    struct poulsback_wcpool_stats st;
    void **bo = create(pool, POULSBACK_COLOUR_GPU, 16, __GFP_ACCOUNT);
    u32 ids[16], i;

    st = stats(pool);
    assert(st.miss_pages == 16 && st.hit_pages == 0 && st.wc_pages == 16 && wc_calls == 1);
    for (i = 0; i < 16; i++)
        ids[i] = idx(bo[i]);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 16) == 0);
    st = stats(pool);
    assert(st.pages == 16 && st.adds == 16 && st.wb_pages == 0 && wb_calls == 0);

    bo = create(pool, POULSBACK_COLOUR_GPU, 16, __GFP_ACCOUNT);
    st = stats(pool);
    assert(st.hit_pages == 16 && st.miss_pages == 16 && st.wc_pages == 16 && wc_calls == 1);
    assert(same_pages(bo, ids, 16) && zeroed == 16 && st.pages == 0);

    /* Part hit, part miss: only the missing pages get set_pages_array_wc. */
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 16) == 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 20, __GFP_ACCOUNT);
    st = stats(pool);
    assert(st.hit_pages == 32 && st.miss_pages == 20 && st.wc_pages == 20 && wc_calls == 2);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 20) == 0);
    finish(pool);
}

/* DISPLAY and GPU pages never serve each other while colour is on; with
 * colour off there is one class. */
static void test_class(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **bo = create(pool, POULSBACK_COLOUR_DISPLAY, 8, 0);

    assert(destroy(pool, POULSBACK_COLOUR_DISPLAY, bo, 8) == 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(stats(pool).hit_pages == 0 && stats(pool).pages == 8);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    bo = create(pool, POULSBACK_COLOUR_DISPLAY, 8, 0);
    assert(stats(pool).hit_pages == 8 && stats(pool).pages == 8);
    assert(destroy(pool, POULSBACK_COLOUR_DISPLAY, bo, 8) == 0);
    finish(pool);

    pool = setup(64, false);
    bo = create(pool, POULSBACK_COLOUR_DISPLAY, 8, 0);
    assert(destroy(pool, POULSBACK_COLOUR_DISPLAY, bo, 8) == 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(stats(pool).hit_pages == 8 && stats(pool).pages == 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    finish(pool);
}

/* A charged page serves only its own memcg; an uncharged one any caller. */
static void test_memcg(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    struct poulsback_wcpool_stats st;
    void **bo, **other;
    u32 i;

    cur_memcg = &memcg_a;
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, __GFP_ACCOUNT);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    cur_memcg = &memcg_b;
    other = create(pool, POULSBACK_COLOUR_GPU, 8, __GFP_ACCOUNT);
    st = stats(pool);
    assert(st.hit_pages == 0 && st.memcg_skip_pages == 8 && st.pages == 8);
    for (i = 0; i < 8; i++)
        assert(((struct mpage *)other[i])->memcg == &memcg_b);
    cur_memcg = &memcg_a;
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, __GFP_ACCOUNT);
    assert(stats(pool).hit_pages == 8);
    for (i = 0; i < 8; i++)
        assert(((struct mpage *)bo[i])->memcg == &memcg_a);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, other, 8) == 0);

    /* Uncharged pages (from the colour cache, say) serve anyone. */
    cur_memcg = NULL;
    bo = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 4) == 0);
    cur_memcg = &memcg_b;
    st = stats(pool);
    bo = create(pool, POULSBACK_COLOUR_GPU, 4, __GFP_ACCOUNT);
    assert(stats(pool).hit_pages == st.hit_pages + 4);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 4) == 0);
    finish(pool);
}

/* The bound holds after every add: the oldest pages are restored to WB in one
 * call and freed to the colour pool. A BO larger than the bound, or with a page
 * referenced elsewhere, takes the WB path. */
static void test_eviction_and_bypass(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    struct poulsback_wcpool_stats st;
    void **pages[3], *first[30];
    void **big;
    u32 i, k;

    for (k = 0; k < 3; k++)
        pages[k] = create(pool, POULSBACK_COLOUR_GPU, 30, 0);
    memcpy(first, pages[0], sizeof(first));
    for (k = 0; k < 3; k++)
        assert(destroy(pool, POULSBACK_COLOUR_GPU, pages[k], 30) == 0);
    st = stats(pool);
    assert(st.pages == 64 && st.rel_evict == 26 && st.wb_pages == 26 && wb_calls == 1);
    for (i = 0; i < 26; i++)
        assert(mp[idx(first[i])].owner == COLOUR);
    for (i = 26; i < 30; i++)
        assert(mp[idx(first[i])].owner == TAKEN);

    big = create(pool, POULSBACK_COLOUR_GPU, 65, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, big, 65) == 0);
    st = stats(pool);
    assert(st.pages == 0 && st.hit_pages == 64 && st.wb_pages == 26 + 65 && st.adds == 90);

    big = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    ((struct mpage *)big[2])->refs = 2;
    st = stats(pool);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, big, 4) == 0);
    assert(stats(pool).adds == st.adds && stats(pool).wb_pages == st.wb_pages + 4);
    finish(pool);
}

/* A take from the head leaves the rest in order; one behind kept pages takes
 * the oldest of its class and keeps the others' order. */
static void test_take_order(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **gpu = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    void **disp = create(pool, POULSBACK_COLOUR_DISPLAY, 4, 0);
    void **gpu2 = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    void *ring[12], *left[12];
    u32 r[12], i;

    assert(destroy(pool, POULSBACK_COLOUR_GPU, gpu, 4) == 0);
    assert(destroy(pool, POULSBACK_COLOUR_DISPLAY, disp, 4) == 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, gpu2, 4) == 0);
    assert(wc_pages_of(pool, ring) == 12);
    for (i = 0; i < 12; i++)
        r[i] = idx(ring[i]);

    gpu = create(pool, POULSBACK_COLOUR_GPU, 2, 0);
    assert(same_pages(gpu, r, 2));
    assert(wc_pages_of(pool, left) == 10 && same_pages(left, r + 2, 10));

    gpu2 = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    assert(same_pages(gpu2, r + 2, 2) && same_pages(gpu2 + 2, r + 8, 2));
    assert(wc_pages_of(pool, left) == 6 && same_pages(left, r + 4, 4) &&
           same_pages(left + 4, r + 10, 2));
    assert(destroy(pool, POULSBACK_COLOUR_GPU, gpu, 2) == 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, gpu2, 4) == 0);
    finish(pool);
}

/* The age work releases pages older than 2 s; the shrinker the oldest first;
 * both drain to 0. */
static void test_age_and_shrinker(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **a = create(pool, POULSBACK_COLOUR_GPU, 10, 0), **b;
    u32 first = idx(a[0]);

    assert(destroy(pool, POULSBACK_COLOUR_GPU, a, 10) == 0);
    clock_ns += SEC;
    b = create(pool, POULSBACK_COLOUR_DISPLAY, 6, 0);
    assert(destroy(pool, POULSBACK_COLOUR_DISPLAY, b, 6) == 0);
    wc_age(pool);
    assert(stats(pool).pages == 16 && stats(pool).rel_age == 0);
    clock_ns += SEC;
    wc_age(pool);
    check(pool);
    assert(stats(pool).pages == 6 && stats(pool).rel_age == 10 && wb_calls == 1);
    assert(mp[first].owner == COLOUR || mp[first].owner == BUDDY);
    clock_ns += SEC;
    wc_age(pool);
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).rel_age == 16);

    a = create(pool, POULSBACK_COLOUR_GPU, 10, 0);
    first = idx(a[0]);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, a, 10) == 0);
    assert(wc_shrink(pool, 3) == 3);
    check(pool);
    assert(mp[first].owner == BUDDY && stats(pool).rel_shrink == 3);
    assert(wc_shrink(pool, 100) == 7);
    assert(wc_shrink(pool, 100) == 0);
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).rel_shrink == 10);
    finish(pool);
}

/* A failed set_pages_array_wc or colour allocation puts the taken pages back
 * in the pool (still WC) and fails the create holding nothing else. */
static void test_create_failures(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    u32 i, held;

    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    wc_fail_in = 1;
    assert(pool_alloc(pool, POULSBACK_COLOUR_GPU, 16, 0, &bo) == -ENOMEM);
    check(pool);
    assert(stats(pool).pages == 8 && stats(pool).wc_pages == 16 && stats(pool).wb_pages == 8);
    for (i = 0; i < NPAGES; i++)
        assert(mp[i].owner != BO);

    colour_fail_in = 1;
    assert(!create(pool, POULSBACK_COLOUR_GPU, 16, 0));
    check(pool);
    /* A put-back is neither a hit nor an add. */
    assert(stats(pool).pages == 8 && stats(pool).hit_pages == 0 && stats(pool).adds == 8);

    /* Nothing short: a pure hit needs neither. */
    colour_fail_in = wc_fail_in = 1;
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(bo && stats(pool).pages == 0);
    colour_fail_in = wc_fail_in = 0;
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);

    /* A failed WC set whose WB restore fails too: its 8 new pages are held, as
     * after any failed restore, and the create says so (the BO keeps its
     * charge); the 8 taken from the pool go back through WB. */
    wc_fail_in = wb_fail_in = 1;
    assert(pool_alloc(pool, POULSBACK_COLOUR_GPU, 16, 0, &bo) == -EIO);
    check(pool);
    assert(stats(pool).restore_fail == 8 && module_holds == 1 && stats(pool).pages == 0);
    for (i = 0, held = 0; i < NPAGES; i++)
        held += mp[i].owner == HELD;
    assert(held == 8);
    finish(pool);
}

/* A failed WB restore holds its pages (HOLD) and keeps later frees out of the
 * pool; a BO's own failed restore returns the error with its array kept. */
static void test_restore_failure(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);

    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    wb_fail_in = 1;
    clock_ns += 3 * SEC;
    wc_age(pool);
    check(pool);
    assert(stats(pool).restore_fail == 8 && stats(pool).rel_age == 0 && module_holds == 1);

    bo = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 4) == 0);
    assert(stats(pool).pages == 0 && stats(pool).adds == 8);

    bo = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    wb_fail_in = 1;
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 4) == -12);
    /* A BO's own failed restore keeps its own lease: no pool reference. */
    assert(stats(pool).restore_fail == 12 && module_holds == 1);
    finish(pool);

    /* A shrink whose restore fails frees nothing: the pages are held. */
    pool = setup(64, true);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    wb_fail_in = 1;
    assert(wc_shrink(pool, 100) == 0);
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).restore_fail == 8 && stats(pool).rel_shrink == 0 &&
           module_holds == 1);
    finish(pool);
}

/* Directed put-backs: another thread frees or tears down between the take and
 * the failed colour allocation. */
static void **putback_live;

/* A free with no check: the create in flight owns its taken pages. */
static int free_mid_create(struct poulsback_wcpool *pool, u32 count)
{
    u32 i;

    for (i = 0; i < count; i++)
        ((struct mpage *)putback_live[i])->owner = TAKEN;
    return pool_free(pool, POULSBACK_COLOUR_GPU, putback_live, count);
}

static void hook_teardown(struct poulsback_wcpool *pool)
{
    wc_teardown(pool);
}

static void hook_free_live(struct poulsback_wcpool *pool)
{
    assert(free_mid_create(pool, 60) == 0);
}

static void hook_fail_restore(struct poulsback_wcpool *pool)
{
    ((struct mpage *)putback_live[0])->refs = 2;
    wb_fail_in = 1;
    assert(free_mid_create(pool, 4) == -12);
    kvfree(putback_live);
}

static void hook_fail_restores(struct poulsback_wcpool *pool)
{
    hook_fail_restore(pool);
    wb_fail_in = 1;
}

static void test_put_back(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    void *taken[8];
    u32 i;

    /* Torn down meanwhile: the taken pages are restored and leave. */
    memcpy(taken, bo, sizeof(taken));
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    colour_alloc_hook = hook_teardown;
    colour_fail_in = 1;
    assert(!create(pool, POULSBACK_COLOUR_GPU, 16, 0));
    check(pool);
    for (i = 0; i < 8; i++)
        assert(!mp[idx(taken[i])].wc && mp[idx(taken[i])].owner == COLOUR);
    assert(stats(pool).pages == 0 && stats(pool).adds == 8 && stats(pool).rel_teardown == 0);
    finish(pool);

    /* The pool filled meanwhile: the re-add evicts the oldest. */
    pool = setup(64, true);
    putback_live = create(pool, POULSBACK_COLOUR_GPU, 60, 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    colour_alloc_hook = hook_free_live;
    colour_fail_in = 1;
    assert(!create(pool, POULSBACK_COLOUR_GPU, 16, 0));
    check(pool);
    assert(stats(pool).pages == 64 && stats(pool).rel_evict == 4 && stats(pool).adds == 68);
    assert(stats(pool).hit_pages == 0);
    finish(pool);

    /* A restore failed meanwhile: no more adds, the taken pages leave. */
    pool = setup(64, true);
    putback_live = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    colour_alloc_hook = hook_fail_restore;
    colour_fail_in = 1;
    assert(!create(pool, POULSBACK_COLOUR_GPU, 16, 0));
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).restore_fail == 4 && module_holds == 0);
    finish(pool);

    /* ... and the taken pages' own restore fails: held, and the create says so. */
    pool = setup(64, true);
    putback_live = create(pool, POULSBACK_COLOUR_GPU, 4, 0);
    bo = create(pool, POULSBACK_COLOUR_GPU, 8, 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 8) == 0);
    colour_alloc_hook = hook_fail_restores;
    colour_fail_in = 1;
    assert(pool_alloc(pool, POULSBACK_COLOUR_GPU, 16, 0, &bo) == -EIO);
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).restore_fail == 12 && module_holds == 1);
    finish(pool);
}

/* Teardown drains the pool; a BO alive then frees later through the WB path. */
static void test_teardown(void)
{
    struct poulsback_wcpool *pool = setup(64, true);
    void **live = create(pool, POULSBACK_COLOUR_GPU, 5, 0);
    void **bo = create(pool, POULSBACK_COLOUR_GPU, 7, 0);

    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 7) == 0);
    wc_teardown(pool);
    check(pool);
    assert(stats(pool).pages == 0 && stats(pool).rel_teardown == 7);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, live, 5) == 0);
    assert(stats(pool).pages == 0 && stats(pool).adds == 7 && stats(pool).wb_pages == 12);
    bo = create(pool, POULSBACK_COLOUR_GPU, 3, 0);
    assert(stats(pool).hit_pages == 0);
    assert(destroy(pool, POULSBACK_COLOUR_GPU, bo, 3) == 0);
    finish(pool);
}

/* Random creates, frees, ages and shrinks keep the invariant at every step. */
static void test_random(void)
{
    struct poulsback_wcpool *pool = setup(96, true);
    struct {
        void **pages;
        u32 count;
        enum poulsback_colour_class cls;
    } live[16] = {{0}};
    u32 step, seed = 12345;

    for (step = 0; step < 20000; step++) {
        u32 r, slot;

        seed = seed * 1103515245U + 12345U;
        r = seed >> 8;
        slot = r % 16;
        cur_memcg = (r >> 4) & 1 ? &memcg_a : (r >> 5) & 1 ? &memcg_b : NULL;
        switch ((r >> 6) % 8) {
        case 0:
            clock_ns += SEC / 2;
            wc_age(pool);
            break;
        case 1:
            wc_shrink(pool, (r >> 9) % 40);
            break;
        default:
            if (live[slot].pages) {
                /* One failed restore, late: it ends pooling for good. */
                if (step > 19000 && !stats(pool).restore_fail)
                    wb_fail_in = 1;
                destroy(pool, live[slot].cls, live[slot].pages, live[slot].count);
                wb_fail_in = 0;
                live[slot].pages = NULL;
            } else {
                live[slot].count = 1 + (r >> 9) % 120;
                live[slot].cls = (r >> 16) & 1 ? POULSBACK_COLOUR_GPU : POULSBACK_COLOUR_DISPLAY;
                wc_fail_in = (r >> 17) % 50 == 0;
                live[slot].pages = create(pool, live[slot].cls, live[slot].count,
                                          (r >> 18) & 1 ? __GFP_ACCOUNT : 0);
                wc_fail_in = 0;
            }
        }
        check(pool);
    }
    for (step = 0; step < 16; step++)
        if (live[step].pages)
            destroy(pool, live[step].cls, live[step].pages, live[step].count);
    assert(stats(pool).hit_pages && stats(pool).rel_evict && stats(pool).rel_age &&
           stats(pool).rel_shrink && stats(pool).memcg_skip_pages);
    finish(pool);
}

int main(void)
{
    test_bound();
    test_reuse();
    test_class();
    test_memcg();
    test_eviction_and_bypass();
    test_take_order();
    test_age_and_shrinker();
    test_create_failures();
    test_restore_failure();
    test_put_back();
    test_teardown();
    test_random();
    assert(!arrays);
    puts("test_poulsback_wcpool: OK");
    return 0;
}
