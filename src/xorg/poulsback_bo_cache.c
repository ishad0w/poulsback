// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_bo_cache.h"
#include <stdio.h>
#include <string.h>

static size_t pages(size_t size)
{
    return (size + 4095u) >> 12;
}

void poulsback_bo_cache_init(struct poulsback_bo_cache *cache,
                             void (*free)(void *owner, const struct poulsback_cached_bo *),
                             void *owner)
{
    memset(cache, 0, sizeof(*cache));
    cache->free = free;
    cache->owner = owner;
}

struct bounds {
    unsigned slots;
    size_t bytes;
    uint32_t age_ms;
};

static const struct bounds small_bounds = {POULSBACK_BO_CACHE_SLOTS, POULSBACK_BO_CACHE_BYTES,
                                           POULSBACK_BO_CACHE_AGE_MS},
                           big_bounds = {POULSBACK_BO_CACHE_BIG_SLOTS, POULSBACK_BO_CACHE_BIG_BYTES,
                                         POULSBACK_BO_CACHE_BIG_AGE_MS};

static struct poulsback_bo_pool *pool_of(struct poulsback_bo_cache *cache, size_t size,
                                         const struct bounds **bounds)
{
    /* by pages, as take() compares: put() gets the page-rounded size, take() the request's */
    const bool big = pages(size) >= pages(POULSBACK_BO_CACHE_BIG_MIN);
    *bounds = big ? &big_bounds : &small_bounds;
    return big ? &cache->big : &cache->small;
}

_Static_assert(POULSBACK_BO_CACHE_BIG_SLOTS <= POULSBACK_BO_CACHE_SLOTS,
               "a pool holds at most SLOTS BOs");

static void drop(struct poulsback_bo_cache *cache, struct poulsback_bo_pool *pool, unsigned i)
{
    const struct poulsback_cached_bo bo = pool->kept[i];
    pool->count--;
    memmove(&pool->kept[i], &pool->kept[i + 1], (pool->count - i) * sizeof(bo));
    pool->bytes -= bo.size;
    cache->free(cache->owner, &bo);
    poulsback_bo_cache_freed(cache, bo.size);
}

static void expire(struct poulsback_bo_cache *cache, uint32_t now_ms)
{
    while (cache->small.count && now_ms - cache->small.kept[0].kept_ms > small_bounds.age_ms)
        drop(cache, &cache->small, 0);
    while (cache->big.count && now_ms - cache->big.kept[0].kept_ms > big_bounds.age_ms)
        drop(cache, &cache->big, 0);
}

static void count_size(struct poulsback_bo_cache *cache, size_t size)
{
    for (unsigned i = 0; i < POULSBACK_BO_CACHE_SIZES; i++) {
        if (!cache->sizes[i].count)
            cache->sizes[i].size = size;
        if (cache->sizes[i].size == size) {
            cache->sizes[i].count++;
            return;
        }
    }
    cache->other_sizes++;
}

bool poulsback_bo_cache_take(struct poulsback_bo_cache *cache, size_t size, uint32_t now_ms,
                             struct poulsback_cached_bo *out)
{
    const struct bounds *bounds;
    struct poulsback_bo_pool *pool = pool_of(cache, size, &bounds);
    cache->asked++;
    count_size(cache, size);
    expire(cache, now_ms);
    for (unsigned i = pool->count; i-- > 0;) {
        if (pages(pool->kept[i].size) == pages(size)) {
            *out = pool->kept[i];
            pool->count--;
            memmove(&pool->kept[i], &pool->kept[i + 1], (pool->count - i) * sizeof(*out));
            pool->bytes -= out->size;
            cache->reused++;
            return true;
        }
    }
    return false;
}

void poulsback_bo_cache_created(struct poulsback_bo_cache *cache, size_t size)
{
    cache->created++;
    cache->created_bytes += size;
}

bool poulsback_bo_cache_put(struct poulsback_bo_cache *cache, const struct poulsback_cached_bo *bo,
                            unsigned held, uint32_t now_ms)
{
    if (held) {
        cache->held++;
        return false;
    }
    const struct bounds *bounds;
    struct poulsback_bo_pool *pool = pool_of(cache, bo->size, &bounds);
    expire(cache, now_ms);
    if (bo->size > bounds->bytes) {
        cache->free(cache->owner, bo);
        poulsback_bo_cache_freed(cache, bo->size);
        return true;
    }
    while (pool->count == bounds->slots || pool->bytes + bo->size > bounds->bytes)
        drop(cache, pool, 0);
    pool->kept[pool->count] = *bo;
    pool->kept[pool->count++].kept_ms = now_ms;
    pool->bytes += bo->size;
    return true;
}

void poulsback_bo_cache_freed(struct poulsback_bo_cache *cache, size_t size)
{
    cache->freed++;
    cache->freed_bytes += size;
}

void poulsback_bo_cache_finish(struct poulsback_bo_cache *cache)
{
    while (cache->small.count)
        drop(cache, &cache->small, cache->small.count - 1);
    while (cache->big.count)
        drop(cache, &cache->big, cache->big.count - 1);
}

int poulsback_bo_cache_line(const struct poulsback_bo_cache *cache, char *out, size_t size)
{
    bool shown[POULSBACK_BO_CACHE_SIZES] = {false};
    int n = snprintf(out, size,
                     "Pixmap BOs: %lu asked, %lu reused, %lu created (%llu bytes), %lu freed "
                     "(%llu bytes), %lu held; sizes:",
                     cache->asked, cache->reused, cache->created,
                     (unsigned long long)cache->created_bytes, cache->freed,
                     (unsigned long long)cache->freed_bytes, cache->held);
    for (unsigned k = 0; k < 8; k++) {
        unsigned best = POULSBACK_BO_CACHE_SIZES;
        for (unsigned i = 0; i < POULSBACK_BO_CACHE_SIZES; i++)
            if (cache->sizes[i].count && !shown[i] &&
                (best == POULSBACK_BO_CACHE_SIZES ||
                 cache->sizes[i].count > cache->sizes[best].count))
                best = i;
        if (best == POULSBACK_BO_CACHE_SIZES)
            break;
        shown[best] = true;
        n += snprintf(out + ((size_t)n < size ? (size_t)n : size),
                      (size_t)n < size ? size - (size_t)n : 0, " %zu x%lu", cache->sizes[best].size,
                      cache->sizes[best].count);
    }
    n += snprintf(out + ((size_t)n < size ? (size_t)n : size),
                  (size_t)n < size ? size - (size_t)n : 0, ", %lu other", cache->other_sizes);
    return n;
}
