// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_wcpool.h"
#include "poulsback_errsite.h"

#ifdef __KERNEL__
#include <asm/set_memory.h>
#include <linux/memcontrol.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#else
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#define wmb() ((void)0)
#endif

/* --- Shared pool core (kernel + host tests) --- */

struct wc_entry {
	void *page;
	u64 added_ns;
	u8 key; /* colour class, or POULSBACK_COLOUR_NONE when colour is off */
};

/* The lock guards ready, the ring and the counters only; it is never held across
 * page allocation, attribute calls, zeroing or a free. The ring is a FIFO of
 * st.pages entries from head (oldest), capacity bound. */
struct poulsback_wcpool {
	const struct poulsback_wcpool_ops *ops;
	void *ctx;
	bool ready;	  /* adds and takes only while set */
	bool module_held; /* a failed restore holds pages: module reference taken */
	bool coloured;
	u32 head;
	struct wc_entry *ring;
	/* Pages an age, shrink or teardown release detached; owned under release_lock. */
	void **scratch;
	struct poulsback_wcpool_stats st;
#ifdef __KERNEL__
	spinlock_t lock;
	struct mutex release_lock;
	struct delayed_work age_work;
#endif
};

#ifdef __KERNEL__
#define wc_lock(pool) spin_lock(&(pool)->lock)
#define wc_unlock(pool) spin_unlock(&(pool)->lock)
#define wc_alloc_array(n, size) kvmalloc_array(n, size, GFP_KERNEL)
#define wc_free_array(ptr) kvfree(ptr)
#else
#define wc_lock(pool) ((void)(pool))
#define wc_unlock(pool) ((void)(pool))
#define wc_alloc_array(n, size) calloc(n, size)
#define wc_free_array(ptr) free(ptr)
#endif

/* Caller holds the lock. */
static void arm_age_locked(struct poulsback_wcpool *pool)
{
#ifdef __KERNEL__
	if (pool->ready && pool->st.pages)
		schedule_delayed_work(&pool->age_work, HZ);
#else
	(void)pool;
#endif
}

static void pool_setup(struct poulsback_wcpool *pool, struct wc_entry *ring, void **scratch,
		       u32 bound, bool coloured)
{
	wc_lock(pool);
	pool->ring = ring;
	pool->scratch = scratch;
	pool->coloured = coloured;
	pool->head = 0;
	pool->st.pages = 0;
	pool->st.bound = bound;
	pool->ready = true;
	wc_unlock(pool);
}

static u32 pool_bound(u64 lowmem_pages)
{
	u64 bound = lowmem_pages / POULSBACK_WCPOOL_LOWMEM_DIV;

	return bound < POULSBACK_WCPOOL_MAX_PAGES ? (u32)bound : POULSBACK_WCPOOL_MAX_PAGES;
}

static u8 class_key(const struct poulsback_wcpool *pool, enum poulsback_colour_class cls)
{
	return pool->coloured ? (u8)cls : (u8)POULSBACK_COLOUR_NONE;
}

static struct wc_entry *ring_at(struct poulsback_wcpool *pool, u32 i)
{
	return &pool->ring[(pool->head + i) % pool->st.bound];
}

static void *ring_pop_locked(struct poulsback_wcpool *pool)
{
	void *page = ring_at(pool, 0)->page;

	pool->head = (pool->head + 1) % pool->st.bound;
	pool->st.pages--;
	return page;
}

/* Once full, each add evicts the oldest page into PAGES[0..], a slot already added. Returns the
 * evicted count. */
static u32 ring_add_locked(struct poulsback_wcpool *pool, u8 key, void **pages, u32 count, u64 now)
{
	u32 i, evicted = 0;

	for (i = 0; i < count; i++) {
		void *page = pages[i];

		if (pool->st.pages == pool->st.bound)
			pages[evicted++] = ring_pop_locked(pool);
		*ring_at(pool, pool->st.pages++) = (struct wc_entry){page, now, key};
	}
	return evicted;
}

/* Takes up to COUNT pages of KEY, oldest first, whose memcg is the caller's or none; the rest keep
 * their order. Only the kept entries before the last page taken move. Caller holds the lock and the
 * RCU read lock. */
static u32 ring_take_locked(struct poulsback_wcpool *pool, u8 key, void **out, u32 count)
{
	const void *caller = pool->ops->caller_memcg(pool->ctx);
	u32 i, end = 0, to, got = 0;

	for (i = 0; i < pool->st.pages && got < count; i++) {
		struct wc_entry *e = ring_at(pool, i);
		const void *memcg;

		if (e->key != key)
			continue;
		memcg = pool->ops->page_memcg(pool->ctx, e->page);
		if (memcg && memcg != caller) {
			pool->st.memcg_skip_pages++;
			continue;
		}
		out[got++] = e->page;
		e->page = NULL; /* taken */
		end = i + 1;
	}
	for (i = end, to = end; i-- > 0;) {
		struct wc_entry *e = ring_at(pool, i);

		if (e->page && --to != i)
			*ring_at(pool, to) = *e;
	}
	if (got) {
		pool->head = (pool->head + got) % pool->st.bound;
		pool->st.pages -= got;
	}
	return got;
}

static u64 wc_now(struct poulsback_wcpool *pool)
{
	return pool->ops->now_ns(pool->ctx);
}

/* Failed calls count too. */
static int set_attr_timed(struct poulsback_wcpool *pool,
			  int (*set)(void *ctx, void **pages, u32 count), void **pages, u32 count,
			  u64 *ns, u64 *done)
{
	u64 t0 = wc_now(pool);
	int ret = set(pool->ctx, pages, count);
	u64 dt = wc_now(pool) - t0;

	wc_lock(pool);
	*ns += dt;
	*done += count;
	wc_unlock(pool);
	return ret;
}

/* One call for all pages (one TLB flush). After a failure they stay WC for good. */
static int restore_wb(struct poulsback_wcpool *pool, void **pages, u32 count)
{
	int ret = set_attr_timed(pool, pool->ops->set_wb, pages, count, &pool->st.wb_ns,
				 &pool->st.wb_pages);

	if (ret) {
		wc_lock(pool);
		pool->st.restore_fail += count;
		wc_unlock(pool);
	}
	return ret;
}

/* Pool pages back to WB, then to the page allocator (TO_ALLOCATOR) or the colour pool. Pages whose
 * restore failed are held for the boot, and no BO holds them any more, so the first such failure
 * takes the module reference that keeps the module from reloading. */
static int release_batch(struct poulsback_wcpool *pool, void **pages, u32 count, u64 *released,
			 bool to_allocator)
{
	int ret = restore_wb(pool, pages, count);
	bool first = false;

	if (ret) {
		ret = POULSBACK_ERRSITE(ret);
		wc_lock(pool);
		first = !pool->module_held;
		pool->module_held = true;
		wc_unlock(pool);
		if (first)
			pool->ops->hold_module(pool->ctx);
#ifdef __KERNEL__
		pr_err("poulsback: %u WC pool pages held, set_pages_array_wb %d\n", count, ret);
#endif
		return ret;
	}
	if (released) {
		wc_lock(pool);
		*released += count;
		wc_unlock(pool);
	}
	if (to_allocator)
		pool->ops->free_pages(pool->ctx, pages, count);
	else
		pool->ops->colour_put(pool->ctx, pages, count);
	return 0;
}

/* The pages enter the pool still WC. False: not ready, a WB restore has failed, or more pages than
 * the bound. ADD: a BO's free, counted in adds; a failed create's put-back is not. */
static bool pool_keep(struct poulsback_wcpool *pool, enum poulsback_colour_class cls, void **pages,
		      u32 count, bool add)
{
	u32 evicted;

	wc_lock(pool);
	if (!pool->ready || pool->st.restore_fail || count > pool->st.bound) {
		wc_unlock(pool);
		return false;
	}
	evicted = ring_add_locked(pool, class_key(pool, cls), pages, count, wc_now(pool));
	if (add)
		pool->st.adds += count;
	arm_age_locked(pool);
	wc_unlock(pool);
	if (evicted)
		release_batch(pool, pages, evicted, &pool->st.rel_evict, false);
	return true;
}

/* Releases up to NR of the oldest pages (AGED: only those older than the age) and returns how many
 * it freed: none when their restore failed. The clock is read under the lock, after every add it
 * could see. Caller owns the scratch array. */
static u32 release_oldest(struct poulsback_wcpool *pool, u32 nr, bool aged, u64 *released,
			  bool to_allocator)
{
	u64 now;
	u32 n = 0;

	wc_lock(pool);
	now = wc_now(pool);
	while (n < nr && pool->st.pages &&
	       (!aged || now - ring_at(pool, 0)->added_ns >= POULSBACK_WCPOOL_AGE_NS))
		pool->scratch[n++] = ring_pop_locked(pool);
	if (aged)
		arm_age_locked(pool);
	wc_unlock(pool);
	if (n && release_batch(pool, pool->scratch, n, released, to_allocator))
		return 0;
	return n;
}

static int pool_alloc(struct poulsback_wcpool *pool, enum poulsback_colour_class cls, u32 count,
		      gfp_t gfp, void ***out)
{
	void **pages = wc_alloc_array(count, sizeof(*pages)), **rest;
	u32 got = 0, i;
	int ret;

	if (!pages)
		return -ENOMEM;
	wc_lock(pool);
#ifdef __KERNEL__
	rcu_read_lock();
#endif
	if (pool->ready)
		got = ring_take_locked(pool, class_key(pool, cls), pages, count);
#ifdef __KERNEL__
	rcu_read_unlock();
#endif
	wc_unlock(pool);

	if (got < count) {
		rest = pool->ops->colour_alloc(pool->ctx, cls, count - got, gfp);
		if (!rest) {
			ret = -ENOMEM;
			goto put_back;
		}
		/* x86 can fail after it switched some pages' linear mapping (UC- first, then
		 * WC). */
		if (set_attr_timed(pool, pool->ops->set_wc, rest, count - got, &pool->st.wc_ns,
				   &pool->st.wc_pages)) {
			/* Pages the restore holds keep the BO's charge (-EIO). */
			ret = release_batch(pool, rest, count - got, NULL, false)
				      ? -EIO
				      : POULSBACK_ERRSITE(-ENOMEM);
			wc_free_array(rest);
			goto put_back;
		}
		memcpy(pages + got, rest, (count - got) * sizeof(*pages));
		wc_free_array(rest);
	}
	/* wmb() drains the write-combining buffers before the BO has a handle. */
	for (i = 0; i < got; i++)
		pool->ops->zero_wc(pool->ctx, pages[i]);
	if (got)
		wmb();
	wc_lock(pool);
	pool->st.hit_pages += got;
	pool->st.miss_pages += count - got;
	wc_unlock(pool);
	*out = pages;
	return 0;

put_back:
	if (got && !pool_keep(pool, cls, pages, got, false) &&
	    release_batch(pool, pages, got, NULL, false))
		ret = -EIO;
	wc_free_array(pages);
	return ret;
}

static int pool_free(struct poulsback_wcpool *pool, enum poulsback_colour_class cls, void **pages,
		     u32 count)
{
	u32 i;
	int ret;

	for (i = 0; i < count && pool->ops->sole_ref(pool->ctx, pages[i]); i++)
		;
	if (i == count && pool_keep(pool, cls, pages, count, true)) {
		wc_free_array(pages);
		return 0;
	}
	ret = restore_wb(pool, pages, count);
	if (ret)
		return ret;
	pool->ops->colour_put(pool->ctx, pages, count);
	wc_free_array(pages);
	return 0;
}

#ifdef __KERNEL__

static int kern_set_wc(void *ctx, void **pages, u32 count)
{
	return set_pages_array_wc((struct page **)pages, (int)count);
}

static int kern_set_wb(void *ctx, void **pages, u32 count)
{
	return set_pages_array_wb((struct page **)pages, (int)count);
}

/* BO pages are lowmem, so the direct map is the page's WC mapping: no WB alias is created. */
static void kern_zero_wc(void *ctx, void *page)
{
	clear_page(page_address((struct page *)page));
}

/* BO user maps are VM_PFNMAP and hold no page reference. */
static bool kern_sole_ref(void *ctx, void *page)
{
	return page_ref_count((struct page *)page) == 1;
}

static const void *kern_page_memcg(void *ctx, void *page)
{
	return folio_memcg(page_folio((struct page *)page));
}

/* The memcg __GFP_ACCOUNT charges. */
static const void *kern_caller_memcg(void *ctx)
{
	return mem_cgroup_from_task(current);
}

static u64 kern_now_ns(void *ctx)
{
	return ktime_get_ns();
}

static void **kern_colour_alloc(void *ctx, enum poulsback_colour_class cls, u32 count, gfp_t gfp)
{
	return (void **)poulsback_colour_alloc_pages(cls, count, gfp);
}

static void kern_free_pages(void *ctx, void **pages, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		__free_page((struct page *)pages[i]);
}

/* In the module-exit drain the reference cannot stop the unload that is
 * already running. */
static void kern_hold_module(void *ctx)
{
	__module_get(THIS_MODULE);
}

static void kern_colour_put(void *ctx, void **pages, u32 count)
{
	poulsback_colour_put_pages((struct page **)pages, count);
}

static void wc_age_work(struct work_struct *work);

static const struct poulsback_wcpool_ops kern_wc_ops = {
	.set_wc = kern_set_wc,
	.set_wb = kern_set_wb,
	.zero_wc = kern_zero_wc,
	.sole_ref = kern_sole_ref,
	.page_memcg = kern_page_memcg,
	.caller_memcg = kern_caller_memcg,
	.now_ns = kern_now_ns,
	.colour_alloc = kern_colour_alloc,
	.colour_put = kern_colour_put,
	.free_pages = kern_free_pages,
	.hold_module = kern_hold_module,
};

static struct poulsback_wcpool wc_pool = {
	.ops = &kern_wc_ops,
	.lock = __SPIN_LOCK_UNLOCKED(wc_pool.lock),
	.release_lock = __MUTEX_INITIALIZER(wc_pool.release_lock),
	.age_work = __DELAYED_WORK_INITIALIZER(wc_pool.age_work, wc_age_work, 0),
};
static bool wc_shrinker_registered;

static void wc_age_work(struct work_struct *work)
{
	(void)work;
	mutex_lock(&wc_pool.release_lock);
	release_oldest(&wc_pool, U32_MAX, true, &wc_pool.st.rel_age, false);
	mutex_unlock(&wc_pool.release_lock);
}

static unsigned long wc_shrink_count(struct shrinker *s, struct shrink_control *sc)
{
	u32 pages;

	(void)s;
	(void)sc;
	spin_lock(&wc_pool.lock);
	pages = wc_pool.st.pages;
	spin_unlock(&wc_pool.lock);
	return pages ? pages : SHRINK_EMPTY;
}

/* The holder may be this reclaim's own caller: skip, never wait. */
static unsigned long wc_shrink_scan(struct shrinker *s, struct shrink_control *sc)
{
	u32 freed;

	(void)s;
	if (!mutex_trylock(&wc_pool.release_lock))
		return SHRINK_STOP;
	freed = release_oldest(&wc_pool, sc->nr_to_scan > U32_MAX ? U32_MAX : (u32)sc->nr_to_scan,
			       false, &wc_pool.st.rel_shrink, true);
	mutex_unlock(&wc_pool.release_lock);
	return freed ? freed : SHRINK_STOP;
}

static struct shrinker wc_shrinker = {
	.count_objects = wc_shrink_count,
	.scan_objects = wc_shrink_scan,
	.seeks = DEFAULT_SEEKS,
};

void poulsback_wcpool_init(u64 lowmem_pages, bool coloured)
{
	u32 bound = pool_bound(lowmem_pages);
	struct wc_entry *ring;
	void **scratch;
	int err;

	if (!bound)
		return;
	ring = kvmalloc_array(bound, sizeof(*ring), GFP_KERNEL);
	scratch = kvmalloc_array(bound, sizeof(*scratch), GFP_KERNEL);
	if (!ring || !scratch) {
		kvfree(ring);
		kvfree(scratch);
		pr_warn("poulsback: WC page pool off: no memory for %u entries\n", bound);
		return;
	}
	pool_setup(&wc_pool, ring, scratch, bound, coloured);
	err = register_shrinker(&wc_shrinker, "poulsback-wcpool");
	wc_shrinker_registered = !err;
	if (err)
		pr_warn("poulsback: WC pool shrinker not registered (%d): up to %u pooled pages wait for the %llu s age\n",
			err, bound, POULSBACK_WCPOOL_AGE_NS / 1000000000ULL);
}

/* Later frees, of BOs still alive, take the WB path. */
void poulsback_wcpool_fini(void)
{
	struct wc_entry *ring;
	void **scratch;

	spin_lock(&wc_pool.lock);
	wc_pool.ready = false;
	spin_unlock(&wc_pool.lock);
	if (wc_shrinker_registered) {
		unregister_shrinker(&wc_shrinker);
		wc_shrinker_registered = false;
	}
	cancel_delayed_work_sync(&wc_pool.age_work);
	if (!wc_pool.ring)
		return;
	mutex_lock(&wc_pool.release_lock);
	release_oldest(&wc_pool, U32_MAX, false, &wc_pool.st.rel_teardown, false);
	mutex_unlock(&wc_pool.release_lock);
	spin_lock(&wc_pool.lock);
	ring = wc_pool.ring;
	scratch = wc_pool.scratch;
	wc_pool.ring = NULL;
	wc_pool.scratch = NULL;
	wc_pool.st.bound = 0;
	spin_unlock(&wc_pool.lock);
	kvfree(ring);
	kvfree(scratch);
}

int poulsback_wcpool_alloc(enum poulsback_colour_class cls, u32 count, gfp_t gfp,
			   struct page ***out)
{
	void **pages;
	int ret = pool_alloc(&wc_pool, cls, count, gfp, &pages);

	if (!ret)
		*out = (struct page **)pages;
	return ret;
}

int poulsback_wcpool_free(enum poulsback_colour_class cls, struct page **pages, u32 count)
{
	return pool_free(&wc_pool, cls, (void **)pages, count);
}

void poulsback_wcpool_stats(struct poulsback_wcpool_stats *out)
{
	spin_lock(&wc_pool.lock);
	*out = wc_pool.st;
	spin_unlock(&wc_pool.lock);
}

#else

struct poulsback_wcpool *poulsback_wcpool_create_host(const struct poulsback_wcpool_ops *ops,
						      void *ctx, u64 lowmem_pages, bool coloured)
{
	struct poulsback_wcpool *pool = calloc(1, sizeof(*pool));
	u32 bound = pool_bound(lowmem_pages);

	if (!pool)
		return NULL;
	pool->ops = ops;
	pool->ctx = ctx;
	pool_setup(pool, calloc(bound, sizeof(*pool->ring)), calloc(bound, sizeof(void *)), bound,
		   coloured);
	if (!pool->ring || !pool->scratch) {
		poulsback_wcpool_destroy_host(pool);
		return NULL;
	}
	return pool;
}

void poulsback_wcpool_destroy_host(struct poulsback_wcpool *pool)
{
	if (!pool)
		return;
	poulsback_wcpool_teardown_host(pool);
	free(pool->ring);
	free(pool->scratch);
	free(pool);
}

int poulsback_wcpool_alloc_host(struct poulsback_wcpool *pool, enum poulsback_colour_class cls,
				u32 count, gfp_t gfp, void ***out)
{
	return pool_alloc(pool, cls, count, gfp, out);
}

int poulsback_wcpool_free_host(struct poulsback_wcpool *pool, enum poulsback_colour_class cls,
			       void **pages, u32 count)
{
	return pool_free(pool, cls, pages, count);
}

void poulsback_wcpool_age_host(struct poulsback_wcpool *pool)
{
	release_oldest(pool, ~0U, true, &pool->st.rel_age, false);
}

u32 poulsback_wcpool_shrink_host(struct poulsback_wcpool *pool, u32 nr_pages)
{
	return release_oldest(pool, nr_pages, false, &pool->st.rel_shrink, true);
}

void poulsback_wcpool_teardown_host(struct poulsback_wcpool *pool)
{
	pool->ready = false;
	if (pool->ring && pool->scratch)
		release_oldest(pool, ~0U, false, &pool->st.rel_teardown, false);
}

u32 poulsback_wcpool_pages_host(struct poulsback_wcpool *pool, void **out)
{
	u32 i;

	for (i = 0; i < pool->st.pages; i++)
		out[i] = ring_at(pool, i)->page;
	return pool->st.pages;
}

void poulsback_wcpool_stats_host(const struct poulsback_wcpool *pool,
				 struct poulsback_wcpool_stats *out)
{
	*out = pool->st;
}

#endif
