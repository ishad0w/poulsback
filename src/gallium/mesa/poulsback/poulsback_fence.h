// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_FENCE_H
#define POULSBACK_FENCE_H
#include <stdbool.h>
struct pipe_screen;
struct pipe_context;
struct pipe_fence_handle;

/* A fence is prepared before its job is submitted and bound once, before it is shared. bind takes
 * fd on every path. */
int poulsback_fence_prepare_native(struct pipe_fence_handle **);
int poulsback_fence_bind_native(struct pipe_fence_handle *, int fd);
void poulsback_fence_reference(struct pipe_fence_handle **, struct pipe_fence_handle *);
/* *STATUS is 0 pending, 1 successful or a negative error. A failed query is the return value and
 * leaves *STATUS as it was. */
int poulsback_fence_completion(struct pipe_fence_handle *, int *status);
/* Which of COUNT fences (at most POULSBACK_FENCE_POLL_MAX) are worth a poulsback_fence_completion
 * query, from one poll without a wait: FALSE means pending at the poll. A failed poll makes them all TRUE. */
#define POULSBACK_FENCE_POLL_MAX 64u
void poulsback_fence_poll(struct pipe_fence_handle *const *fences, unsigned count, bool *ready);
/* The fence's error as far as already observed, else 0, pending included; it reads nothing. */
int poulsback_fence_error(struct pipe_fence_handle *);
/* Notes a job's failure: -EIO as one GPU loss per fence, however often it is read. Without a fence
 * every call counts. Returns error. */
int poulsback_fence_lost(struct pipe_fence_handle *, int error);

/* Sets fence_reference, fence_finish (a CPU wait) and fence_get_fd, whose fd the caller owns. */
int poulsback_fence_screen_init(struct pipe_screen *);
/* A finished fence with a negative error and no sync-file; NULL when it cannot be made. A context
 * makes one before it accepts work, so that a later failed flush needs no allocation. */
struct pipe_fence_handle *poulsback_fence_create_failed(int error);
/* A finished, successful fence without a sync-file, for a context without a job: EGL takes a NULL
 * fence for an allocation failure. NULL when it cannot be made. */
struct pipe_fence_handle *poulsback_fence_create_signalled(void);
/* A fence over a duplicate of a foreign sync-file; the caller keeps FD. NULL when it is no
 * sync-file. */
struct pipe_fence_handle *poulsback_fence_import(int fd);
#endif
