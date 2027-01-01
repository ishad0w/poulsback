// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define _POSIX_C_SOURCE 200809L
#include "poulsback_fence.h"
#include "poulsback_lost.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "poulsback_exec_uapi.h"
#include "util/libsync.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

struct pipe_fence_handle {
    struct pipe_reference reference;
    int fd; /* a foreign fence's or a BO's sync-file, else -1 */
    atomic_int error;
    atomic_int completion;
    atomic_bool loss_counted; /* its -EIO has been counted (poulsback_fence_lost) */
    /* A job's fence: SYNCOBJ holds the job's kernel fence. LOCK is held for each look at the job, and
     * the completion is set under it as the look's last act: once a job has succeeded nothing reads
     * SYNCOBJ or JOBS, and the engine may use both again. */
    pthread_mutex_t lock;
    struct poulsback_jobs *jobs; /* NULL: it keeps its syncobj */
    int drm;
    uint32_t syncobj, number;
    bool twod;
};
/* A descriptor kept for the process: at the fd limit a sync-file is exported in its place, since a
 * job whose result cannot be read stops its context. -1 while it cannot be opened; a later export
 * takes it again. */
static pthread_mutex_t reserve_lock = PTHREAD_MUTEX_INITIALIZER;
static int reserve_fd = -1;
static void reserve_take_locked(void)
{
    if (reserve_fd < 0)
        __atomic_store_n(&reserve_fd, open("/dev/null", O_RDONLY | O_CLOEXEC), __ATOMIC_RELAXED);
}
void poulsback_fence_reserve_fd(void)
{
    if (__atomic_load_n(&reserve_fd, __ATOMIC_RELAXED) >= 0)
        return;
    pthread_mutex_lock(&reserve_lock);
    reserve_take_locked();
    pthread_mutex_unlock(&reserve_lock);
}
/* A new sync-file of F's job, or a negative errno. */
static int job_export(const struct pipe_fence_handle *f)
{
    struct drm_syncobj_handle exported = {
        .handle = f->syncobj, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
    if (!drmIoctl(f->drm, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported)) {
        poulsback_fence_reserve_fd();
        return exported.fd;
    }
    int ret = -errno;
    if (ret != -EMFILE && ret != -ENFILE)
        return ret;
    pthread_mutex_lock(&reserve_lock);
    if (reserve_fd >= 0) {
        close(reserve_fd);
        __atomic_store_n(&reserve_fd, -1, __ATOMIC_RELAXED);
        ret = drmIoctl(f->drm, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported) ? -errno : exported.fd;
        reserve_take_locked();
    }
    pthread_mutex_unlock(&reserve_lock);
    return ret;
}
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
static bool jobs_counted(const struct poulsback_jobs *jobs)
{
    return jobs && __atomic_load_n(&jobs->counted, __ATOMIC_ACQUIRE);
}
static bool job_counted_done(const struct pipe_fence_handle *f)
{
    return (int32_t)(__atomic_load_n(&f->jobs->done[f->twod], __ATOMIC_RELAXED) - f->number) >= 0;
}
static void jobs_ask(struct poulsback_jobs *jobs)
{
    struct poulsback_context_status s = {.abi = POULSBACK_EXEC_ABI, .context = jobs->context};
    if (drmIoctl(jobs->drm, DRM_IOCTL_PB_CONTEXT_STATUS, &s) || s.error) {
        __atomic_store_n(&jobs->error, s.error, __ATOMIC_RELAXED);
        __atomic_store_n(&jobs->counted, false, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&jobs->done[0], (uint32_t)s.done_3d, __ATOMIC_RELAXED);
    __atomic_store_n(&jobs->done[1], (uint32_t)s.done_2d, __ATOMIC_RELAXED);
}
/* With F's lock. ENDED: a wait saw the job end. The numbers tell success and "running"; every other
 * answer is the job's own fence's. */
static int job_status(const struct pipe_fence_handle *f, bool ended, bool *asked, int *status)
{
    struct drm_syncobj_wait wait = {.handles = (uintptr_t)&f->syncobj, .count_handles = 1};
    if (jobs_counted(f->jobs) && !job_counted_done(f) && !*asked) {
        jobs_ask(f->jobs);
        *asked = true;
    }
    if (jobs_counted(f->jobs) && (job_counted_done(f) || !ended)) {
        *status = job_counted_done(f);
        return 0;
    }
    if (!ended && drmIoctl(f->drm, DRM_IOCTL_SYNCOBJ_WAIT, &wait)) {
        *status = 0;
        return errno == ETIME ? 0 : -errno;
    }
    const int fd = job_export(f);
    if (fd < 0)
        return fd;
    const int ret = sync_file_status(fd, status);
    close(fd);
    poulsback_fence_reserve_fd();
    return ret;
}
static int look(struct pipe_fence_handle *f, bool ended, bool *asked, int *status)
{
    int value, ret = 0;
    if (!f || !status)
        return -EINVAL;
    value = atomic_load(&f->completion);
    if (!value) {
        pthread_mutex_lock(&f->lock);
        value = atomic_load(&f->completion);
        if (!value)
            ret =
                f->syncobj ? job_status(f, ended, asked, &value) : sync_file_status(f->fd, &value);
        if (!ret)
            completed(f, value);
        pthread_mutex_unlock(&f->lock);
    }
    if (!ret)
        *status = value;
    return ret;
}
int poulsback_fence_completion_of(struct pipe_fence_handle *f, bool *asked, int *status)
{
    return look(f, false, asked, status);
}
int poulsback_fence_completion(struct pipe_fence_handle *f, int *status)
{
    bool asked = false;
    return look(f, false, &asked, status);
}
int poulsback_fence_wait_job(struct pipe_fence_handle *f, int *status)
{
    bool asked = false;
    const int ret = poulsback_fence_completion(f, status);
    if (ret || *status)
        return ret;
    struct drm_syncobj_wait wait = {
        .handles = (uintptr_t)&f->syncobj, .count_handles = 1, .timeout_nsec = INT64_MAX};
    if (drmIoctl(f->drm, DRM_IOCTL_SYNCOBJ_WAIT, &wait))
        return -errno;
    return look(f, true, &asked, status);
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
static struct pipe_fence_handle *fence_new(int error, int completion)
{
    struct pipe_fence_handle *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    pipe_reference_init(&f->reference, 1);
    pthread_mutex_init(&f->lock, NULL);
    f->fd = -1;
    atomic_init(&f->error, error);
    atomic_init(&f->completion, completion);
    return f;
}
int poulsback_fence_prepare_native(struct pipe_fence_handle **out)
{
    struct pipe_fence_handle *f = out ? fence_new(0, 0) : NULL;
    if (!f)
        return out ? -ENOMEM : -EINVAL;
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
void poulsback_fence_bind_job(struct pipe_fence_handle *f, struct poulsback_jobs *jobs, bool twod,
                              uint32_t syncobj)
{
    f->jobs = jobs;
    f->drm = jobs->drm;
    f->syncobj = syncobj;
    f->twod = twod;
    f->number = ++jobs->queued[twod];
}
bool poulsback_fence_keeps_syncobj(const struct pipe_fence_handle *f)
{
    return !f->jobs;
}
void poulsback_fence_keep_syncobj(struct pipe_fence_handle *f)
{
    pthread_mutex_lock(&f->lock);
    f->jobs = NULL;
    pthread_mutex_unlock(&f->lock);
}
int poulsback_fence_lost(struct pipe_fence_handle *f, int error)
{
    if (error == -EIO && f && atomic_exchange(&f->loss_counted, true))
        return error;
    return poulsback_lost_note(error);
}
int poulsback_fence_failure(struct pipe_fence_handle *f)
{
    int error = poulsback_fence_error(f);
    if (!error) {
        pthread_mutex_lock(&f->lock); /* JOBS lasts while F has no result */
        if (f->jobs && !atomic_load(&f->completion))
            error = __atomic_load_n(&f->jobs->error, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&f->lock);
    }
    return error ? poulsback_fence_lost(f, error) : -EMFILE;
}
int poulsback_fence_wait(struct pipe_screen *screen, struct pipe_fence_handle *f)
{
    const bool finished = screen->fence_finish(screen, NULL, f, OS_TIMEOUT_INFINITE);
    return finished && !poulsback_fence_error(f) ? 0 : poulsback_fence_failure(f);
}
struct pipe_fence_handle *poulsback_fence_create_failed(int error)
{
    return error < 0 ? fence_new(error, 0) : NULL;
}
struct pipe_fence_handle *poulsback_fence_create_signalled(void)
{
    return fence_new(0, 1);
}
void poulsback_fence_reference(struct pipe_fence_handle **ptr, struct pipe_fence_handle *fence)
{
    struct pipe_fence_handle *old = *ptr;
    if (pipe_reference(old ? &old->reference : NULL, fence ? &fence->reference : NULL)) {
        struct drm_syncobj_destroy destroy = {.handle = old->syncobj};
        if (old->fd >= 0)
            close(old->fd);
        if (old->syncobj && !old->jobs)
            drmIoctl(old->drm, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
        pthread_mutex_destroy(&old->lock);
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
/* No descriptor or no memory for a sync-file: it says nothing about the job, and passes. */
static bool shortage(int ret)
{
    return ret == -EMFILE || ret == -ENFILE || ret == -ENOMEM;
}
/* A wait on the syncobj of F's job, for which no sync-file could be made. The syncobj may serve another
 * job by then, which only lengthens the wait: F has its result in that case. */
static int wait_syncobj(struct pipe_fence_handle *f, uint64_t timeout, int *status)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    /* Not Mesa's os_time: the X driver links this file without it. */
    const uint64_t from = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    struct drm_syncobj_wait wait = {
        .handles = (uintptr_t)&f->syncobj,
        .count_handles = 1,
        .timeout_nsec = timeout > INT64_MAX - from ? INT64_MAX : (int64_t)(from + timeout)};
    bool asked = false;
    const bool ended = !drmIoctl(f->drm, DRM_IOCTL_SYNCOBJ_WAIT, &wait);
    return look(f, ended, &asked, status);
}
/* Waits on F's sync-file, a job's on one of its own, since the job's syncobj may serve another job once
 * F's lock is free. *STATUS stays 0 when TIMEOUT runs out. */
static int wait_file(struct pipe_fence_handle *f, uint64_t timeout, int *status)
{
    const uint64_t ms = timeout / UINT64_C(1000000) + !!(timeout % UINT64_C(1000000));
    int fd = f->fd, ret;
    if (f->syncobj) {
        pthread_mutex_lock(&f->lock);
        *status = atomic_load(&f->completion);
        fd = *status ? -1 : job_export(f);
        pthread_mutex_unlock(&f->lock);
        if (*status || fd < 0)
            return *status ? 0 : shortage(fd) ? wait_syncobj(f, timeout, status) : fd;
    }
    if (sync_wait(fd, timeout == UINT64_MAX ? -1 : ms >= INT_MAX ? INT_MAX : (int)ms)) {
        ret = errno == ETIME ? 0 : -errno;
    } else {
        /* readable is not yet success: the status may be an error */
        while ((ret = sync_file_status(fd, status)) == -EINTR) {
        }
        if (!ret && !*status)
            ret = -EPROTO;
    }
    if (!ret) {
        /* another thread may look at the job now: its look ends first */
        pthread_mutex_lock(&f->lock);
        completed(f, *status);
        pthread_mutex_unlock(&f->lock);
    }
    if (f->syncobj) {
        close(fd);
        poulsback_fence_reserve_fd();
    }
    return ret;
}
/* TRUE once the status is terminal, a failure too: poulsback_fence_error tells. A failed query or
 * poll leaves the outcome unknown, so it returns FALSE: for good, but after a shortage the next call
 * looks again. */
static bool finish(struct pipe_screen *screen, struct pipe_context *ctx,
                   struct pipe_fence_handle *f, uint64_t timeout)
{
    int status, ret;
    (void)screen;
    (void)ctx;
    if (!f)
        return false;
    if (atomic_load(&f->completion) || (f->fd < 0 && !f->syncobj && atomic_load(&f->error)))
        return true;
    if (atomic_load(&f->error))
        return false;
    while ((ret = poulsback_fence_completion(f, &status)) == -EINTR) {
    }
    if (!ret && !status && timeout)
        ret = wait_file(f, timeout, &status);
    if (ret) {
        if (!shortage(ret))
            sticky(f, ret);
        return false;
    }
    if (!status)
        return false;
    sticky(f, status);
    return true;
}
/* Exports the DRM core's signalled stub fence through a temporary syncobj; -1 on failure. */
static int signalled_sync_file(int drm)
{
    struct drm_syncobj_create create = {.flags = DRM_SYNCOBJ_CREATE_SIGNALED};
    struct drm_syncobj_handle exported = {.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
                                          .fd = -1};
    if (drmIoctl(drm, DRM_IOCTL_SYNCOBJ_CREATE, &create))
        return -1;
    exported.handle = create.handle;
    if (drmIoctl(drm, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported))
        exported.fd = -1;
    struct drm_syncobj_destroy destroy = {.handle = create.handle};
    drmIoctl(drm, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
    return exported.fd;
}
/* The caller owns the fd. A job's fence gives a new sync-file of the job; the signalled fence and a
 * job that has succeeded, whose syncobj may serve another job, a new signalled one. A failure-only
 * fence gives -1. */
static int get_fd(struct pipe_screen *screen, struct pipe_fence_handle *f)
{
    if (!f)
        return -1;
    if (f->fd >= 0)
        return fcntl(f->fd, F_DUPFD_CLOEXEC, 3);
    pthread_mutex_lock(&f->lock);
    const bool done = atomic_load(&f->completion) == 1;
    const int fd = !done && f->syncobj ? job_export(f) : -1;
    pthread_mutex_unlock(&f->lock);
    return done ? signalled_sync_file(screen->get_screen_fd(screen)) : MAX2(fd, -1);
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
