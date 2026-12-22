// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Idle pixmap BOs kept for reuse, in two pools (docs/internals/xorg.md#bo-cache). Only a BO that no
 * GPU job, client, CRTC or framebuffer holds may be kept. Expiry runs at a take or a put, so an
 * idle cache keeps its BOs past the age limits. */
#ifndef POULSBACK_BO_CACHE_H
#define POULSBACK_BO_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define POULSBACK_BO_CACHE_SLOTS 32u
#define POULSBACK_BO_CACHE_BYTES (4u << 20)
#define POULSBACK_BO_CACHE_AGE_MS 1000u
#define POULSBACK_BO_CACHE_BIG_MIN (1u << 20)
/* A web browser's frame under a compositor holds three window-sized pixmaps at once. */
#define POULSBACK_BO_CACHE_BIG_SLOTS 3u
#define POULSBACK_BO_CACHE_BIG_BYTES (16u << 20)
#define POULSBACK_BO_CACHE_BIG_AGE_MS 5000u
#define POULSBACK_BO_CACHE_SIZES 16u

/* Why a destroyed pixmap's BO may not be kept. */
enum {
    POULSBACK_BO_HELD_GPU = 1u,     /* queued or unfinished */
    POULSBACK_BO_HELD_CLIENT = 2u,  /* imported or exported */
    POULSBACK_BO_HELD_SCANOUT = 4u, /* scanout memory or a KMS framebuffer */
    POULSBACK_BO_HELD_CLOSING = 8u,
};

struct poulsback_cached_bo {
    uint32_t handle;
    void *map;
    size_t size;
    uint64_t gpu_va;
    uint32_t kept_ms;
};

/* Oldest first. */
struct poulsback_bo_pool {
    struct poulsback_cached_bo kept[POULSBACK_BO_CACHE_SLOTS];
    unsigned count;
    size_t bytes;
};

struct poulsback_bo_cache {
    struct poulsback_bo_pool small, big;
    /* Unmaps and closes one BO. */
    void (*free)(void *owner, const struct poulsback_cached_bo *);
    void *owner;
    /* This generation's; held: destroyed while something held it. */
    unsigned long asked, reused, created, freed, held;
    uint64_t created_bytes, freed_bytes;
    /* The first distinct sizes asked for; the rest go to other_sizes. */
    struct {
        size_t size;
        unsigned long count;
    } sizes[POULSBACK_BO_CACHE_SIZES];
    unsigned long other_sizes;
};

void poulsback_bo_cache_init(struct poulsback_bo_cache *,
                             void (*free)(void *owner, const struct poulsback_cached_bo *),
                             void *owner);

/* The kept BO's contents are undefined. False (a miss) when none has SIZE's page count. */
bool poulsback_bo_cache_take(struct poulsback_bo_cache *, size_t size, uint32_t now_ms,
                             struct poulsback_cached_bo *out);

/* A BO the caller created after a miss. */
void poulsback_bo_cache_created(struct poulsback_bo_cache *, size_t size);

/* HELD is of POULSBACK_BO_HELD_*. False: held, and the caller still owns the BO. True: the cache
 * kept or freed it. */
bool poulsback_bo_cache_put(struct poulsback_bo_cache *, const struct poulsback_cached_bo *,
                            unsigned held, uint32_t now_ms);

/* A pixmap BO the caller freed itself. */
void poulsback_bo_cache_freed(struct poulsback_bo_cache *, size_t size);

void poulsback_bo_cache_finish(struct poulsback_bo_cache *);

/* The line logged at a generation's end, with the eight most asked sizes. Returns snprintf's
 * length. */
int poulsback_bo_cache_line(const struct poulsback_bo_cache *, char *out, size_t size);

#endif
