// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `bo`/`engine` host suites' stand-in for poulsback_colour.h's kernel page allocator; the
 * classes come from the real header. */
#ifndef POULSBACK_COLOUR_MOCK_H
#define POULSBACK_COLOUR_MOCK_H

#include "gem_kernel_mocks.h"

#ifndef __GFP_ACCOUNT
#define __GFP_ACCOUNT 0U
#endif

#include "../../../kernel/memory/poulsback_colour.h"

static inline struct page **poulsback_colour_alloc_pages(enum poulsback_colour_class cls, u32 count,
                                                         unsigned int gfp)
{
    struct page **pages;
    u32 i;

    (void)cls;
    if (gem_fail(&gem_pages_fault))
        return NULL;
    pages = kvcalloc(count, sizeof(*pages), GFP_KERNEL);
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

static inline void poulsback_colour_free_pages(struct page **pages, u32 count)
{
    u32 i;

    if (!pages)
        return;
    for (i = 0; i < count; i++)
        if (pages[i])
            __free_page(pages[i]);
    kvfree(pages);
}

#endif
