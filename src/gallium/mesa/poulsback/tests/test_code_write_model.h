// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* BO_CODE_WRITE for the fixtures' kernels, with the kernel's own check: every program a fixture
 * submits goes through it. */
#ifndef CODE_WRITE_MODEL_H
#define CODE_WRITE_MODEL_H
#include "poulsback_bo_uapi.h"
#include "poulsback_code_check.c"
#include <errno.h>
#include <string.h>

/* The request on a CODE buffer of SIZE bytes, stored in BYTES unless that is NULL, after the check
 * by a core's RULES; NULL: unchecked. drmIoctl's result, with errno. As in the kernel, the words are
 * read only once the request's fields are checked. The kernel stores the pages before a refused
 * one, this nothing. */
static inline int code_write_model(const struct poulsback_code_rules *rules,
                                   struct poulsback_bo_code_write *w, uint8_t *bytes, uint64_t size)
{
    if (w->abi != POULSBACK_BO_ABI || w->refused_offset || w->refused_word || w->reserved ||
        !w->size || ((w->offset | w->size) & 7u) || w->offset > size ||
        w->size > size - w->offset) {
        errno = EINVAL;
        return -1;
    }
    const uint32_t *words = (const uint32_t *)(uintptr_t)w->data;
    const uint32_t count = (uint32_t)(w->size / 8u),
                   bad = rules
                             ? poulsback_code_check(rules, words, count, (uint32_t)(w->offset / 8u),
                                                    (uint32_t)(size / 8u))
                             : count;
    if (bad < count) {
        w->refused_offset = w->offset + bad * 8u;
        w->refused_word = words[2u * bad + 1u];
        errno = EINVAL;
        return -1;
    }
    if (bytes)
        memcpy(bytes + w->offset, words, (size_t)w->size);
    return 0;
}
#endif
