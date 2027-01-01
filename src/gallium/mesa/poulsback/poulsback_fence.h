// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_FENCE_H
#define POULSBACK_FENCE_H
#include <stdbool.h>
#include <stdint.h>
struct pipe_screen;
struct pipe_context;
struct pipe_fence_handle;

/* A context's jobs, for its fences (docs/internals/mesa/frames.md#a-jobs-result). It belongs to the
 * engine and outlives every fence of it that has no result yet and is not kept. COUNTED:
 * CONTEXT_STATUS and its numbers tell a job's success; cleared for good by the first failed job, an
 * unclear SUBMIT or a failed CONTEXT_STATUS. ERROR: a failed job's, once CONTEXT_STATUS has told it.
 * The numbers are the kernel's, modulo 2^32: 3D and 2D. */
struct poulsback_jobs {
    int drm;
    uint32_t context;
    bool counted;
    int error;
    uint32_t queued[2], done[2];
};

/* A fence is prepared before its job is submitted and bound once, before it is shared. bind_native
 * takes fd on every path. bind_job is for a job SUBMIT (or, TWOD, SUBMIT_2D) has just queued: the
 * fence reads SYNCOBJ until it has a result, so the caller gives SYNCOBJ no other job and does not
 * destroy it before then, or first has the fence keep it. */
int poulsback_fence_prepare_native(struct pipe_fence_handle **);
int poulsback_fence_bind_native(struct pipe_fence_handle *, int fd);
void poulsback_fence_bind_job(struct pipe_fence_handle *, struct poulsback_jobs *, bool twod,
                              uint32_t syncobj);
/* The syncobj is the fence's from now on, which no longer looks at the context. */
void poulsback_fence_keep_syncobj(struct pipe_fence_handle *);
/* Whether it does. For the job's own engine alone. */
bool poulsback_fence_keeps_syncobj(const struct pipe_fence_handle *);
/* Opens the descriptor kept for a sync-file at the process's limit. */
void poulsback_fence_reserve_fd(void);
void poulsback_fence_reference(struct pipe_fence_handle **, struct pipe_fence_handle *);
/* *STATUS is 0 pending, 1 successful or a negative error. A failed query is the return value and
 * leaves *STATUS as it was. */
int poulsback_fence_completion(struct pipe_fence_handle *, int *status);
/* The same for one of several jobs of one context: *ASKED, false before the first, lets the kernel
 * be asked for its numbers once for all of them. */
int poulsback_fence_completion_of(struct pipe_fence_handle *, bool *asked, int *status);
/* The same after a wait without a deadline. For the job's own engine alone, since the wait reads the
 * syncobj without the fence's lock. */
int poulsback_fence_wait_job(struct pipe_fence_handle *, int *status);
/* The fence's error as far as already observed, else 0, pending included; it reads nothing. */
int poulsback_fence_error(struct pipe_fence_handle *);
/* Notes a job's failure: -EIO as one GPU loss per fence, however often it is read. Without a fence
 * every call counts. Returns error. */
int poulsback_fence_lost(struct pipe_fence_handle *, int error);
/* The error of a wait without a deadline that gave no success, noted by poulsback_fence_lost. A result
 * that stayed unread for want of a descriptor or of memory is the error of its context's failed job
 * where one is known, else -EMFILE, which is no loss and no capacity error. */
int poulsback_fence_failure(struct pipe_fence_handle *);
/* fence_finish without a deadline, for a caller that needs the result: 0 or that error. */
int poulsback_fence_wait(struct pipe_screen *, struct pipe_fence_handle *);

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
