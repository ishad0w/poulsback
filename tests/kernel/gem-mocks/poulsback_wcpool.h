// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `bo` host suite's stand-in for poulsback_wcpool.h: a pool that keeps no
 * page, so every WC create sets WC and every WC free restores WB, with the
 * suite's attribute faults. The `wcpool` suite covers the pool itself. */
#ifndef POULSBACK_WCPOOL_H
#define POULSBACK_WCPOOL_H

#include "poulsback_colour.h"
#include <asm/set_memory.h>

static inline int poulsback_wcpool_alloc(enum poulsback_colour_class cls, u32 count,
                                         unsigned int gfp, struct page ***out)
{
    struct page **pages = poulsback_colour_alloc_pages(cls, count, gfp);

    if (!pages)
        return -ENOMEM;
    if (set_pages_array_wc(pages, (int)count)) {
        /* As the pool: pages whose WB restore fails are held. */
        if (gem_fail(&gem_wb_fault))
            return -EIO;
        poulsback_colour_free_pages(pages, count);
        return -ENOMEM;
    }
    *out = pages;
    return 0;
}

static inline int poulsback_wcpool_free(enum poulsback_colour_class cls, struct page **pages,
                                        u32 count)
{
    int ret = set_pages_array_wb(pages, (int)count);

    (void)cls;
    if (!ret)
        poulsback_colour_free_pages(pages, count);
    return ret;
}

#endif
