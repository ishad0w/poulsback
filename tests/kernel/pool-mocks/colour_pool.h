// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* poulsback_colour.c over the kernel model, for the suites that give its pool a page source of
 * their own. */
#ifndef COLOUR_POOL_H
#define COLOUR_POOL_H

#include "../../../kernel/memory/poulsback_colour.c"
#include "pool_model.h"

static struct poulsback_colour_pool *colour_create(const struct poulsback_colour_policy *pol,
                                                   const struct poulsback_page_ops *ops, void *ctx,
                                                   u32 max_cache_pages)
{
    struct poulsback_colour_pool *pool = malloc(sizeof(*pool));

    assert(pool);
    pool_init(pool, pol, ops, ctx, max_cache_pages);
    return pool;
}

static void colour_destroy(struct poulsback_colour_pool *pool)
{
    pool_shrink_pages(pool, U32_MAX, false);
    free(pool);
}

#endif
