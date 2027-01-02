// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_SPILL_H
#define SGX535_SPILL_H

#include "util/bitset.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

static inline bool sgx535_spill_ahead(const uint32_t *reads, const BITSET_WORD *condition,
                                      uint32_t x, uint32_t y)
{
    const bool cx = condition && BITSET_TEST(condition, x),
               cy = condition && BITSET_TEST(condition, y);
    return cx != cy ? cx : reads[x] > reads[y];
}

/* Which constant-buffer dwords stay SA registers when SA lacks room for all; SPILL gets the
 * others, read from the draw's copy. READS[w] counts dword w's reads, 0 when it is no candidate, as
 * its value in the copy would be another. The vertex stage's last
 * program counts its literals behind the dwords. The BUDGET first in rank stay: those of
 * CONDITION (may be NULL), which branch conditions are computed from, since a fetch skips the
 * invalid pixels or instances whose values a task-uniform branch may take; then the most read; then
 * the lowest. False without memory. */
static inline bool sgx535_spill_plan(const uint32_t *reads, const BITSET_WORD *condition,
                                     uint32_t dwords, uint32_t budget, BITSET_WORD *spill)
{
    uint32_t n = 0, *word;
    for (uint32_t w = 0; w < dwords; w++)
        n += reads[w] != 0;
    if (n <= budget)
        return true;
    word = malloc(n * sizeof(*word));
    if (!word)
        return false;
    n = 0;
    for (uint32_t w = 0; w < dwords; w++)
        if (reads[w])
            word[n++] = w;
    /* stable, so the lower dword stays first among equals */
    for (uint32_t i = 1; i < n; i++) {
        const uint32_t w = word[i];
        uint32_t j = i;
        for (; j && sgx535_spill_ahead(reads, condition, w, word[j - 1u]); j--)
            word[j] = word[j - 1u];
        word[j] = w;
    }
    for (uint32_t k = budget; k < n; k++)
        BITSET_SET(spill, word[k]);
    free(word);
    return true;
}

#endif
