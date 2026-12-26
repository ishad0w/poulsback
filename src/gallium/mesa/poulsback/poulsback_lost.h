// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The GPU's loss as Mesa sees it (docs/internals/mesa/index.md#robustness-and-device-loss). The
 * system has one SGX, so the losses are one count per process. A loss that an older context reads
 * late also counts for a context created meanwhile. */
#ifndef POULSBACK_LOST_H
#define POULSBACK_LOST_H
#include "pipe/p_defines.h"
#include "pipe/p_state.h"
#include <stdbool.h>

/* Counts a loss when an engine ioctl returned -EIO, and returns error. For a job's failure:
 * poulsback_fence_lost. */
int poulsback_lost_note(int error);

/* A context's view of the loss, reported once, by its reset status or its callback, whichever comes
 * first. */
struct poulsback_lost_view {
    bool reported;
    unsigned seen; /* the loss count at the context's creation */
    struct pipe_device_reset_callback callback;
};
/* Losses so far do not count for the view. */
void poulsback_lost_view_init(struct poulsback_lost_view *);
/* Whether a loss has been counted since the view's creation, reported or not. */
bool poulsback_lost(const struct poulsback_lost_view *);
/* PIPE_UNKNOWN_CONTEXT_RESET once after a loss: the kernel names no guilty context. */
enum pipe_reset_status poulsback_lost_status(struct poulsback_lost_view *);
/* Copies cb; NULL clears it. */
void poulsback_lost_set_callback(struct poulsback_lost_view *,
                                 const struct pipe_device_reset_callback *cb);
/* Calls the callback if the GPU is lost and the view has not reported it. For a context whose own
 * operation has failed. */
void poulsback_lost_fire(struct poulsback_lost_view *);
#endif
