// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define _POSIX_C_SOURCE 200809L
#include "poulsback_fence.h"
#include "poulsback_lost.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "drm-uapi/drm.h"
#include "util/libsync.h"
#include "util/u_inlines.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct pipe_fence_handle {
    struct pipe_reference reference;
    int fd;
    atomic_int error;
    atomic_int completion;
    atomic_bool loss_counted; /* its -EIO has been counted (poulsback_fence_lost) */
};
static int sync_file_status(int fd, int *status)
{
    struct sync_file_info info = {0};
    int ret;
    if (fd < 0 || !status)
        return -EINVAL;
    ret = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
    if (ret)
        return -errno;
    if (info.flags || !info.num_fences || info.status > 1)
        return -EPROTO;
    *status = info.status;
    return 0;
}
static void completed(struct pipe_fence_handle *f, int status)
{
    int expected = 0;
    if (status)
        atomic_compare_exchange_strong(&f->completion, &expected, status);
}
int poulsback_fence_completion(struct pipe_fence_handle *f, int *status)
{
    int value, ret;
    if (!f || !status)
        return -EINVAL;
    value = atomic_load(&f->completion);
    if (!value) {
        ret = sync_file_status(f->fd, &value);
        if (ret)
            return ret;
        completed(f, value);
        int cached = atomic_load(&f->completion);
        if (cached)
            value = cached;
    }
    *status = value;
    return 0;
}
void poulsback_fence_poll(struct pipe_fence_handle *const *fences, unsigned count, bool *ready)
{
    struct pollfd fds[POULSBACK_FENCE_POLL_MAX];
    unsigned n = 0;
    for (unsigned i = 0; i < count; i++) {
        const struct pipe_fence_handle *f = fences[i];
        ready[i] = !f || f->fd < 0 || atomic_load(&f->completion);
        if (!ready[i])
            fds[n++] = (struct pollfd){.fd = f->fd, .events = POLLIN};
    }
    if (!n)
        return;
    const bool polled = poll(fds, n, 0) >= 0;
    n = 0;
    for (unsigned i = 0; i < count; i++)
        if (!ready[i])
            ready[i] = !polled || fds[n++].revents;
}
int poulsback_fence_error(struct pipe_fence_handle *f)
{
    int error, completion;
    if (!f)
        return -EINVAL;
    error = atomic_load(&f->error);
    completion = atomic_load(&f->completion);
    return error ? error : completion < 0 ? completion : 0;
}
static int sticky(struct pipe_fence_handle *f, int ret)
{
    int expected = 0;
    if (ret < 0)
        atomic_compare_exchange_strong(&f->error, &expected, ret);
    return ret;
}
int poulsback_fence_prepare_native(struct pipe_fence_handle **out)
{
    struct pipe_fence_handle *f;
    if (!out)
        return -EINVAL;
    f = calloc(1, sizeof(*f));
    if (!f)
        return -ENOMEM;
    pipe_reference_init(&f->reference, 1);
    f->fd = -1;
    atomic_init(&f->error, 0);
    atomic_init(&f->completion, 0);
    *out = f;
    return 0;
}
int poulsback_fence_bind_native(struct pipe_fence_handle *f, int fd)
{
    if (!f || fd < 0 || f->fd >= 0 || atomic_load(&f->error) || atomic_load(&f->completion)) {
        if (fd >= 0)
            close(fd);
        return -EINVAL;
    }
    f->fd = fd;
    return 0;
}
int poulsback_fence_lost(struct pipe_fence_handle *f, int error)
{
    if (error == -EIO && f && atomic_exchange(&f->loss_counted, true))
        return error;
    return poulsback_lost_note(error);
}
struct pipe_fence_handle *poulsback_fence_create_failed(int error)
{
    struct pipe_fence_handle *f;
    if (error >= 0)
        return NULL;
    f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    pipe_reference_init(&f->reference, 1);
    f->fd = -1;
    atomic_init(&f->error, error);
    atomic_init(&f->completion, 0);
    return f;
}
struct pipe_fence_handle *poulsback_fence_create_signalled(void)
{
    struct pipe_fence_handle *f = NULL;
    if (!poulsback_fence_prepare_native(&f))
        atomic_store(&f->completion, 1);
    return f;
}
void poulsback_fence_reference(struct pipe_fence_handle **ptr, struct pipe_fence_handle *fence)
{
    struct pipe_fence_handle *old = *ptr;
    if (pipe_reference(old ? &old->reference : NULL, fence ? &fence->reference : NULL)) {
        if (old->fd >= 0)
            close(old->fd);
        free(old);
    }
    *ptr = fence;
}
static void reference(struct pipe_screen *screen, struct pipe_fence_handle **ptr,
                      struct pipe_fence_handle *fence)
{
    (void)screen;
    poulsback_fence_reference(ptr, fence);
}
/* TRUE once the status is terminal, a failure too: poulsback_fence_error tells. A failed query or
 * poll leaves the outcome unknown, so it returns FALSE. */
static bool finish(struct pipe_screen *screen, struct pipe_context *ctx,
                   struct pipe_fence_handle *f, uint64_t timeout)
{
    int status, ret;
    (void)screen;
    (void)ctx;
    if (!f)
        return false;
    if (atomic_load(&f->completion) || (f->fd < 0 && atomic_load(&f->error)))
        return true;
    if (atomic_load(&f->error))
        return false;
    while ((ret = sync_file_status(f->fd, &status)) == -EINTR) {
    }
    if (!ret && !status && timeout) {
        const uint64_t ms = timeout / UINT64_C(1000000) + !!(timeout % UINT64_C(1000000));
        if (sync_wait(f->fd, timeout == UINT64_MAX ? -1 : ms >= INT_MAX ? INT_MAX : (int)ms)) {
            if (errno != ETIME)
                sticky(f, -errno);
            return false;
        }
        /* readable is not yet success: the status may be an error */
        while ((ret = sync_file_status(f->fd, &status)) == -EINTR) {
        }
        if (!ret && !status)
            ret = -EPROTO;
    }
    if (ret) {
        sticky(f, ret);
        return false;
    }
    if (!status)
        return false;
    completed(f, status);
    sticky(f, status);
    return true;
}
static int drm_ioctl(int fd, unsigned long request, void *arg)
{
    int ret;
    do
        ret = ioctl(fd, request, arg);
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
}
/* Exports the DRM core's signalled stub fence through a temporary syncobj; -1 on failure. */
static int signalled_sync_file(int drm)
{
    struct drm_syncobj_create create = {.flags = DRM_SYNCOBJ_CREATE_SIGNALED};
    struct drm_syncobj_handle exported = {.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
                                          .fd = -1};
    if (drm_ioctl(drm, DRM_IOCTL_SYNCOBJ_CREATE, &create))
        return -1;
    exported.handle = create.handle;
    if (drm_ioctl(drm, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported))
        exported.fd = -1;
    struct drm_syncobj_destroy destroy = {.handle = create.handle};
    drm_ioctl(drm, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
    return exported.fd;
}
/* The caller owns the fd. The signalled fence has no sync-file, so it gets a new one. A
 * failure-only fence gives -1. */
static int get_fd(struct pipe_screen *screen, struct pipe_fence_handle *f)
{
    if (!f)
        return -1;
    if (f->fd >= 0)
        return fcntl(f->fd, F_DUPFD_CLOEXEC, 3);
    if (atomic_load(&f->error) || atomic_load(&f->completion) != 1)
        return -1;
    return signalled_sync_file(screen->get_screen_fd(screen));
}
struct pipe_fence_handle *poulsback_fence_import(int fd)
{
    struct pipe_fence_handle *f = NULL;
    int status, copy, ret;
    while ((ret = sync_file_status(fd, &status)) == -EINTR) {
    }
    if (ret)
        return NULL;
    copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (copy < 0)
        return NULL;
    if (poulsback_fence_prepare_native(&f)) {
        close(copy);
        return NULL;
    }
    f->fd = copy;
    return f;
}
int poulsback_fence_screen_init(struct pipe_screen *screen)
{
    if (!screen || screen->fence_reference || screen->fence_finish || screen->fence_get_fd)
        return -EINVAL;
    screen->fence_reference = reference;
    screen->fence_finish = finish;
    screen->fence_get_fd = get_fd;
    return 0;
}
