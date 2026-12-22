// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The GEM handles of X's own file that a client can name back (DRI3). The file holds one handle per
 * BO, however often it is imported, so the X pixmaps that name it share a counted reference and the
 * last release closes it. X's own BOs are listed at their first export. */
#ifndef POULSBACK_HANDLES_H
#define POULSBACK_HANDLES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct poulsback_handle_ref;

struct poulsback_handles {
    struct poulsback_handle_ref *list;
    /* In this generation. */
    unsigned long opened, closed;
    void (*close)(void *owner, uint32_t handle);
    void *owner;
};

struct poulsback_handle_count {
    unsigned long opened, closed, left;
};

void poulsback_handles_init(struct poulsback_handles *, void (*close)(void *owner, uint32_t handle),
                            void *owner);

/* Adds a reference, listing the handle if needed. False (no memory): not listed, so its holder must
 * close it itself. */
bool poulsback_handles_ref(struct poulsback_handles *, uint32_t handle);

/* The last reference closes the handle. False: not listed, nothing closed. */
bool poulsback_handles_release(struct poulsback_handles *, uint32_t handle);

/* The generation's end: closes every handle still listed (left: leaked references) and starts
 * over. */
struct poulsback_handle_count poulsback_handles_finish(struct poulsback_handles *);

/* The line logged at a generation's end. Returns snprintf's length. */
int poulsback_handles_line(const struct poulsback_handle_count *, char *out, size_t size);

#endif
