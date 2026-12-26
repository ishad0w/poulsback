// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's idle pixmap BO cache (src/xorg/poulsback_bo_cache.c): a kept BO of the same size class
 * is reused instead of a fresh one, the newest first; the slot, byte and age bounds of each pool
 * (small, and big from POULSBACK_BO_CACHE_BIG_MIN) free its oldest; a big BO never evicts a small
 * one; a BO over its pool's byte bound is never kept; a held BO (busy, exported, imported, scanout)
 * is never kept or handed out; a generation's end frees all; the counts and sizes reach the
 * logged line. CPU only. */
#include "poulsback_bo_cache.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The owner's file: the handles it was told to free, in order. */
static uint32_t freed[256];
static unsigned freed_count;

static void free_in_file(void *owner, const struct poulsback_cached_bo *bo)
{
    CHECK(owner == freed);
    CHECK(freed_count < sizeof(freed) / sizeof(freed[0]));
    freed[freed_count++] = bo->handle;
}

static struct poulsback_cached_bo bo(uint32_t handle, size_t size)
{
    return (struct poulsback_cached_bo){handle, (void *)(uintptr_t)(handle << 12), size,
                                        0x1000000u + handle * 0x10000u, 0};
}

static struct poulsback_bo_cache cache;

static void reuse(void)
{
    struct poulsback_cached_bo b = bo(1, 8192), c = bo(2, 8192), out;
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    CHECK(!poulsback_bo_cache_take(&cache, 8000, 0, &out)); /* empty: a fresh create */
    poulsback_bo_cache_created(&cache, 8192);
    poulsback_bo_cache_put(&cache, &b, 0, 10);
    poulsback_bo_cache_put(&cache, &c, 0, 20);
    CHECK(cache.small.count == 2 && cache.small.bytes == 16384 && freed_count == 0);
    CHECK(!poulsback_bo_cache_take(&cache, 4096, 30, &out)); /* another class */
    CHECK(!poulsback_bo_cache_take(&cache, 8193, 30, &out));
    CHECK(poulsback_bo_cache_take(&cache, 4097, 30, &out)); /* two pages, as kept */
    CHECK(out.handle == 2 && out.map == c.map && out.size == 8192 && out.gpu_va == c.gpu_va);
    CHECK(poulsback_bo_cache_take(&cache, 8192, 30, &out) && out.handle == 1);
    CHECK(!poulsback_bo_cache_take(&cache, 8192, 30, &out) && cache.small.count == 0 &&
          !cache.small.bytes);
    CHECK(cache.asked == 6 && cache.reused == 2 && cache.created == 1 && cache.freed == 0);
}

static void bounds(void)
{
    struct poulsback_cached_bo b, out;
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    /* Slots: the 33rd frees the oldest. */
    for (uint32_t h = 1; h <= POULSBACK_BO_CACHE_SLOTS + 1; h++) {
        b = bo(h, 4096);
        poulsback_bo_cache_put(&cache, &b, 0, 0);
    }
    CHECK(cache.small.count == POULSBACK_BO_CACHE_SLOTS && freed_count == 1 && freed[0] == 1);
    /* Bytes: four BOs of 1 MiB - 4 KiB and one page fit the small pool's 4 MiB; a fifth large one
     * frees the oldest until the total is within 4 MiB. */
    const size_t s = POULSBACK_BO_CACHE_BIG_MIN - 4096;
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    for (uint32_t h = 100; h < 104; h++) {
        b = bo(h, s);
        poulsback_bo_cache_put(&cache, &b, 0, 0);
    }
    b = bo(104, 4096);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(cache.small.count == 5 && cache.small.bytes == 4 * s + 4096 && freed_count == 0);
    b = bo(105, s);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(cache.small.bytes <= POULSBACK_BO_CACHE_BYTES && cache.small.count == 5);
    CHECK(freed_count == 1 && freed[0] == 100 && cache.small.kept[0].handle == 101);
    /* Over the big pool's byte bound: freed at once, nothing else goes. */
    unsigned before = freed_count, count = cache.small.count;
    b = bo(202, POULSBACK_BO_CACHE_BIG_BYTES + 4096);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(freed_count == before + 1 && freed[before] == 202 && cache.small.count == count &&
          cache.big.count == 0);
    poulsback_bo_cache_finish(&cache);
    /* Age: kept at 0, still there at the limit, gone after it. */
    b = bo(103, 4096);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(poulsback_bo_cache_take(&cache, 4096, POULSBACK_BO_CACHE_AGE_MS, &out) &&
          out.handle == 103);
    CHECK(!poulsback_bo_cache_take(&cache, 8192, POULSBACK_BO_CACHE_AGE_MS + 1, &out));
    CHECK(cache.small.count == 0 && cache.small.bytes == 0);
    /* Age across the 32-bit millisecond wrap. */
    b = bo(200, 4096);
    poulsback_bo_cache_put(&cache, &b, 0, UINT32_MAX - 10);
    CHECK(poulsback_bo_cache_take(&cache, 4096, 20, &out) && out.handle == 200);
    CHECK(cache.freed == freed_count);
}

static void finish_and_line(void)
{
    struct poulsback_cached_bo b, out;
    char line[320];
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    for (uint32_t h = 1; h <= 20; h++) {
        size_t size = h <= 3 ? 143360 : 4096 * h;
        if (!poulsback_bo_cache_take(&cache, size, h, &out))
            poulsback_bo_cache_created(&cache, size);
        b = bo(h, size);
        poulsback_bo_cache_put(&cache, &b, 0, h);
    }
    poulsback_bo_cache_freed(&cache, 4096); /* a BO the DDX released itself */
    poulsback_bo_cache_finish(&cache);
    CHECK(cache.small.count == 0 && cache.small.bytes == 0);
    CHECK(cache.freed == freed_count + 1);
    poulsback_bo_cache_line(&cache, line, sizeof(line));
    CHECK(strstr(line, "Pixmap BOs: 20 asked, 2 reused, 18 created") == line);
    CHECK(strstr(line, "; sizes: 143360 x3 ") != NULL);
    CHECK(strstr(line, ", 2 other") != NULL); /* 1 + 17 sizes in 16 slots */
    /* A short buffer still returns the full length and stays terminated. */
    char small[16];
    CHECK(poulsback_bo_cache_line(&cache, small, sizeof(small)) == (int)strlen(line));
    CHECK(strlen(small) == sizeof(small) - 1);
}

/* Big BOs (window- and screen-sized) have their own pool: three slots, a byte bound and a longer age;
 * one never evicts the small BOs, and the small pool's age does not expire it. */
static void big(void)
{
    const size_t screen = 4096000; /* 1280x800 at 4 bytes */
    struct poulsback_cached_bo b, out;
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    for (uint32_t h = 1; h <= 10; h++) {
        b = bo(h, 4096);
        poulsback_bo_cache_put(&cache, &b, 0, 0);
    }
    /* The threshold: one page under it is small, at it big. */
    b = bo(20, POULSBACK_BO_CACHE_BIG_MIN - 4096);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(cache.small.count == 11 && cache.big.count == 0);
    CHECK(poulsback_bo_cache_take(&cache, POULSBACK_BO_CACHE_BIG_MIN - 4096, 0, &out) &&
          out.handle == 20);
    b = bo(21, POULSBACK_BO_CACHE_BIG_MIN);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(cache.small.count == 10 && cache.big.count == 1 &&
          cache.big.bytes == POULSBACK_BO_CACHE_BIG_MIN);
    CHECK(poulsback_bo_cache_take(&cache, POULSBACK_BO_CACHE_BIG_MIN, 0, &out) && out.handle == 21);
    /* a request that ends in the big pool's first page finds the BO that was made for it */
    b = bo(22, POULSBACK_BO_CACHE_BIG_MIN);
    CHECK(poulsback_bo_cache_put(&cache, &b, 0, 0));
    CHECK(poulsback_bo_cache_take(&cache, POULSBACK_BO_CACHE_BIG_MIN - 256, 0, &out) &&
          out.handle == 22);
    /* Four screen-sized BOs: three slots, the oldest goes; the small ones stay. */
    for (uint32_t h = 31; h <= 34; h++) {
        b = bo(h, screen);
        poulsback_bo_cache_put(&cache, &b, 0, 0);
    }
    CHECK(cache.big.count == 3 && cache.big.bytes == 3 * screen && freed_count == 1 &&
          freed[0] == 31);
    CHECK(cache.small.count == 10 && cache.small.bytes == 10 * 4096);
    /* Past the small pool's age the small BOs go, the big ones stay until theirs. */
    CHECK(!poulsback_bo_cache_take(&cache, 4096, POULSBACK_BO_CACHE_AGE_MS + 1, &out));
    CHECK(cache.small.count == 0 && cache.big.count == 3 && freed_count == 11);
    CHECK(poulsback_bo_cache_take(&cache, screen, POULSBACK_BO_CACHE_BIG_AGE_MS, &out) &&
          out.handle == 34);
    CHECK(!poulsback_bo_cache_take(&cache, screen, POULSBACK_BO_CACHE_BIG_AGE_MS + 1, &out));
    CHECK(cache.big.count == 0 && cache.big.bytes == 0 && freed_count == 13 && freed[11] == 32 &&
          freed[12] == 33);
    /* Bytes: two BOs over half the bound do not fit together; the older goes. */
    const size_t half = POULSBACK_BO_CACHE_BIG_BYTES / 2 + 4096;
    b = bo(40, half);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    b = bo(41, half);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    CHECK(cache.big.count == 1 && cache.big.kept[0].handle == 41 && freed[freed_count - 1] == 40);
    /* A generation's end frees both pools. */
    b = bo(50, 4096);
    poulsback_bo_cache_put(&cache, &b, 0, 0);
    poulsback_bo_cache_finish(&cache);
    CHECK(cache.small.count == 0 && cache.big.count == 0 && cache.freed == freed_count);
}

/* A held BO (a GPU job named it, a client can reach it, scanout, closing) is neither kept nor
 * freed: the caller releases it, and no later take hands it out. */
static void held(void)
{
    static const unsigned reasons[] = {POULSBACK_BO_HELD_GPU, POULSBACK_BO_HELD_CLIENT,
                                       POULSBACK_BO_HELD_SCANOUT, POULSBACK_BO_HELD_CLOSING,
                                       POULSBACK_BO_HELD_GPU | POULSBACK_BO_HELD_CLIENT};
    struct poulsback_cached_bo b, out;
    poulsback_bo_cache_init(&cache, free_in_file, freed);
    freed_count = 0;
    for (unsigned i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        b = bo(300 + i, 4096);
        CHECK(!poulsback_bo_cache_put(&cache, &b, reasons[i], 0));
    }
    CHECK(cache.small.count == 0 && freed_count == 0 && cache.held == 5 && cache.freed == 0);
    CHECK(!poulsback_bo_cache_take(&cache, 4096, 0, &out));
    b = bo(400, 4096);
    CHECK(poulsback_bo_cache_put(&cache, &b, 0, 0));
    CHECK(poulsback_bo_cache_take(&cache, 4096, 0, &out) && out.handle == 400);
}

int main(void)
{
    reuse();
    bounds();
    big();
    finish_and_line();
    held();
    printf("poulsback BO cache: %lu checks passed\n", checks);
    return 0;
}
