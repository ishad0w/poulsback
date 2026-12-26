// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Real Mesa callbacks + deterministic Linux sync-file syscall boundary. */
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#define _POSIX_C_SOURCE 200809L
#include "poulsback_fence.h"
#include "poulsback_lost.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_debug_describe.h"
#include "drm-uapi/drm.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* Mesa's reference counting names it for its log, which is off. The optimiser drops the name; a build
 * without inlining (make coverage) links it. */
void debug_describe_reference(char *buf, const struct pipe_reference *reference)
{
    (void)buf, (void)reference;
    assert(!"a reference is logged");
}

static int status, query_error, query_eintr, poll_error;
static int poll_eintr, readable_pending, revents_override;
static bool malformed, zero_fences;
static uint64_t now;
static unsigned closes, polls, queries;
static int last_timeout;
/* The sync-file fds: 17 a job's, 27 every duplicate, 37 a new signalled one; 9 the DRM fd. */
static unsigned dups, creates, handle_exports, destroys;
static int dup_error, create_error, export_error, destroy_error, drm_eintr;
int close(int fd)
{
    assert(fd == 17 || fd == 27);
    closes++;
    return 0;
}
int fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    const int lowest = va_arg(ap, int);
    va_end(ap);
    assert((fd == 17 || fd == 27) && cmd == F_DUPFD_CLOEXEC && lowest == 3);
    dups++;
    if (dup_error) {
        errno = dup_error;
        return -1;
    }
    return 27;
}
/* The signalled-sync-file export's three syncobj ioctls on the DRM fd. */
static int syncobj_ioctl(unsigned long request, void *arg)
{
    int error = 0;
    if (drm_eintr) {
        drm_eintr--;
        errno = EINTR;
        return -1;
    }
    if (request == DRM_IOCTL_SYNCOBJ_CREATE) {
        struct drm_syncobj_create *c = arg;
        assert(c->flags == DRM_SYNCOBJ_CREATE_SIGNALED);
        creates++;
        error = create_error;
        c->handle = 5;
    } else if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
        struct drm_syncobj_handle *h = arg;
        assert(h->handle == 5 && h->flags == DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE);
        handle_exports++;
        error = export_error;
        if (!error)
            h->fd = 37;
    } else {
        const struct drm_syncobj_destroy *d = arg;
        assert(request == DRM_IOCTL_SYNCOBJ_DESTROY && d->handle == 5);
        destroys++;
        error = destroy_error;
    }
    errno = error;
    return error ? -1 : 0;
}
int ioctl(int fd, unsigned long request, ...)
{
    struct sync_file_info *info;
    va_list ap;
    va_start(ap, request);
    if (fd == 9) {
        void *arg = va_arg(ap, void *);
        va_end(ap);
        return syncobj_ioctl(request, arg);
    }
    assert((fd == 17 || fd == 27) && request == SYNC_IOC_FILE_INFO);
    info = va_arg(ap, struct sync_file_info *);
    va_end(ap);
    assert(!info->flags && !info->num_fences && !info->sync_fence_info);
    queries++;
    if (query_eintr) {
        query_eintr--;
        now += 1000000;
        errno = EINTR;
        return -1;
    }
    if (query_error) {
        errno = query_error;
        return -1;
    }
    info->status = status;
    info->flags = malformed ? 1u : 0u;
    info->num_fences = zero_fences ? 0u : 1u;
    return 0;
}
int clock_gettime(clockid_t clock, struct timespec *t)
{
    assert(clock == CLOCK_MONOTONIC);
    t->tv_sec = (time_t)(now / UINT64_C(1000000000));
    t->tv_nsec = (long)(now % UINT64_C(1000000000));
    return 0;
}
/* libsync's wait polls one fence; poulsback_fence_poll, without a timeout, several at once,
 * which all read alike. */
int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    assert(count >= 1 && (count == 1 || !timeout) && timeout >= -1);
    for (nfds_t i = 0; i < count; i++) {
        assert(fds[i].fd == 17 && fds[i].events == POLLIN);
        fds[i].revents = 0;
    }
    polls++;
    last_timeout = timeout;
    if (poll_eintr) {
        poll_eintr--;
        now += 1000000;
        errno = EINTR;
        return -1;
    }
    if (poll_error) {
        errno = poll_error;
        return -1;
    }
    if (readable_pending || revents_override) {
        for (nfds_t i = 0; i < count; i++)
            fds[i].revents = revents_override ? (short)revents_override : POLLIN;
        return (int)count;
    }
    if (timeout < 0) {
        status = 1;
        fds->revents = POLLIN;
        return 1;
    }
    now += (uint64_t)(unsigned)timeout * 1000000;
    return 0;
}
static void release(struct pipe_screen *screen, struct pipe_fence_handle **f)
{
    screen->fence_reference(screen, f, NULL);
    assert(!*f);
}
static void immutable_completion(struct pipe_screen *screen)
{
    struct pipe_fence_handle *f = NULL, *alias = NULL;
    int output = 77;
    unsigned q = queries, c = closes;
    assert(!poulsback_fence_prepare_native(&f));
    assert(poulsback_fence_completion(f, &output) == -EINVAL && output == 77);
    assert(!poulsback_fence_bind_native(f, 17) && queries == q);
    poulsback_fence_reference(&alias, f);
    status = 0;
    assert(!poulsback_fence_completion(f, &output) && !output && queries == q + 1);
    output = 77;
    query_eintr = 1;
    assert(poulsback_fence_completion(f, &output) == -EINTR && output == 77);
    query_error = EIO;
    assert(poulsback_fence_completion(f, &output) == -EIO && output == 77);
    query_error = 0;
    status = 1;
    assert(!poulsback_fence_completion(f, &output) && output == 1);
    q = queries;
    query_error = EIO;
    assert(!poulsback_fence_completion(alias, &output) && output == 1 && queries == q);
    /* A validated native completion finishes the fence without another
     * query, and a later query error cannot erase it. */
    assert(screen->fence_finish(screen, NULL, f, 0) && queries == q);
    assert(!poulsback_fence_completion(f, &output) && output == 1);
    poulsback_fence_reference(&alias, NULL);
    assert(closes == c);
    poulsback_fence_reference(&f, NULL);
    assert(closes == c + 1);

    /* The same numeric fd on a new owner cannot inherit old success. */
    query_error = 0;
    status = 0;
    assert(!poulsback_fence_prepare_native(&f));
    assert(!poulsback_fence_bind_native(f, 17));
    q = queries;
    assert(!poulsback_fence_completion(f, &output) && !output && queries == q + 1);
    status = -EINTR;
    assert(!poulsback_fence_completion(f, &output) && output == -EINTR);
    q = queries;
    query_error = EIO;
    assert(!poulsback_fence_completion(f, &output) && output == -EINTR && queries == q);
    poulsback_fence_reference(&f, NULL);
    query_error = 0;
    status = 0;
    f = poulsback_fence_create_failed(-EIO);
    assert(f && poulsback_fence_bind_native(f, 17) == -EINVAL);
    assert(screen->fence_finish(screen, NULL, f, 0) && poulsback_fence_error(f) == -EIO);
    poulsback_fence_reference(&f, NULL);
    puts(
        "Immutable native completion: refs/cache/current identity/public errors remain separate PASS");
}
static void completion_validation(void)
{
    struct pipe_fence_handle *f = NULL;
    const int values[] = {0, 1, -EIO, -EINTR};
    unsigned before_closes = closes, before_polls = polls;
    int output = 77;
    assert(poulsback_fence_completion(NULL, &output) == -EINVAL && output == 77);
    assert(!poulsback_fence_prepare_native(&f));
    assert(poulsback_fence_completion(f, NULL) == -EINVAL);
    assert(!poulsback_fence_bind_native(f, 17));
    query_eintr = 1;
    assert(poulsback_fence_completion(f, &output) == -EINTR && output == 77);
    query_error = ENOTTY;
    assert(poulsback_fence_completion(f, &output) == -ENOTTY && output == 77);
    query_error = 0;
    status = 2;
    assert(poulsback_fence_completion(f, &output) == -EPROTO && output == 77);
    status = 1;
    malformed = true;
    assert(poulsback_fence_completion(f, &output) == -EPROTO && output == 77);
    malformed = false;
    zero_fences = true;
    assert(poulsback_fence_completion(f, &output) == -EPROTO && output == 77);
    zero_fences = false;
    poulsback_fence_reference(&f, NULL);
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        assert(!poulsback_fence_prepare_native(&f));
        assert(!poulsback_fence_bind_native(f, 17));
        status = values[i];
        assert(!poulsback_fence_completion(f, &output) && output == values[i]);
        poulsback_fence_reference(&f, NULL);
    }
    status = 0;
    assert(closes == before_closes + 5 && polls == before_polls);
    puts(
        "Completion validation: pending/terminal errors differ from interrupted/malformed query PASS");
}
/* A native fence on the test's sync-file fd, as a submission binds it. */
static struct pipe_fence_handle *native(void)
{
    struct pipe_fence_handle *f = NULL;
    assert(!poulsback_fence_prepare_native(&f) && !poulsback_fence_bind_native(f, 17));
    return f;
}
/* A sticky query or poll error: the outcome is unknown, so the fence
 * does not finish even once its sync-file reads as signalled. */
static bool sticky(struct pipe_screen *screen, struct pipe_fence_handle *f)
{
    int saved = status, eintr = query_eintr;
    bool done;
    status = 1;
    query_eintr = 0;
    done = screen->fence_finish(screen, NULL, f, 0);
    status = saved;
    query_eintr = eintr;
    return !done;
}
/* One poll over several fences (a reap's): only those with a sync-file and no cached completion
 * are polled, and none is queried. A pending fence needs no query; a signalled one, an error event
 * and a failed or interrupted poll leave each polled fence to its query. Nothing to poll makes no
 * system call. */
static void batched_poll(void)
{
    struct pipe_fence_handle *f[5] = {NULL, native(), native(), poulsback_fence_create_failed(-EIO),
                                      native()};
    const short events[] = {POLLIN, POLLERR, POLLNVAL};
    bool ready[5];
    int output = 0;
    unsigned q, p = polls;
    status = 1;
    assert(f[3] && !poulsback_fence_completion(f[4], &output) && output == 1);
    status = 0;
    q = queries;
    poulsback_fence_poll(f, 5, ready);
    assert(polls == p + 1 && ready[0] && !ready[1] && !ready[2] && ready[3] && ready[4]);
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
        revents_override = events[i];
        poulsback_fence_poll(f, 5, ready);
        assert(polls == p + 2 + i && ready[1] && ready[2]);
    }
    revents_override = 0;
    poll_error = ENOMEM;
    poulsback_fence_poll(f, 5, ready);
    assert(ready[0] && ready[1] && ready[2] && ready[3] && ready[4]);
    poll_error = 0;
    poll_eintr = 1;
    poulsback_fence_poll(f, 5, ready);
    assert(!poll_eintr && ready[1] && ready[2]);
    p = polls;
    poulsback_fence_poll(f, 1, ready);
    assert(ready[0]);
    poulsback_fence_poll(f + 3, 2, ready);
    assert(ready[0] && ready[1] && polls == p && queries == q);
    for (unsigned i = 0; i < 5; i++)
        poulsback_fence_reference(&f[i], NULL);
    puts("Batched fence poll: one system call, no status query, pending only when polled pending "
         "PASS");
}
static void failure_only_fences(struct pipe_screen *screen)
{
    struct pipe_fence_handle *old = NULL, *failure, *alias = NULL;
    unsigned q = queries, p = polls, c = closes;
    const int errors[] = {-EIO, -ENOMEM, -ENODEV, -EOPNOTSUPP};
    assert(!poulsback_fence_create_failed(0) && !poulsback_fence_create_failed(1));
    for (unsigned i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        failure = poulsback_fence_create_failed(errors[i]);
        assert(failure && poulsback_fence_error(failure) == errors[i]);
        screen->fence_reference(screen, &alias, failure);
        screen->fence_reference(screen, &failure, failure);
        /* finished at once, so GL/EGL sync waits return; the error is apart */
        assert(screen->fence_finish(screen, NULL, failure, 0));
        assert(screen->fence_finish(screen, NULL, alias, UINT64_MAX));
        release(screen, &failure);
        assert(poulsback_fence_error(alias) == errors[i]);
        release(screen, &alias);
    }
    assert(queries == q && polls == p && closes == c);
    status = 1;
    old = native();
    assert(screen->fence_finish(screen, NULL, old, 0));
    failure = poulsback_fence_create_failed(-EIO);
    assert(failure);
    screen->fence_reference(screen, &alias, old);
    c = closes;
    screen->fence_reference(screen, &alias, failure);
    assert(closes == c && !sticky(screen, old) && !poulsback_fence_error(old));
    assert(screen->fence_finish(screen, NULL, alias, UINT64_MAX) &&
           poulsback_fence_error(alias) == -EIO);
    assert(screen->fence_finish(screen, NULL, old, 0));
    release(screen, &failure);
    release(screen, &alias);
    assert(closes == c);
    release(screen, &old);
    assert(closes == c + 1);
    status = 0;
    puts(
        "Mesa failure-only fences: finished with their error, no export/IO, replacement refs preserve old native success PASS");
}
/* The signalled fence a context hands out before its first job: finished at
 * once with no error and no query, poll or close; a cached completion of 1;
 * never bound; released like any other owner. */
static void signalled_fences(struct pipe_screen *screen)
{
    struct pipe_fence_handle *f = poulsback_fence_create_signalled(), *alias = NULL;
    unsigned q = queries, p = polls, c = closes;
    int output = 77;
    bool ready = false;
    assert(f && !poulsback_fence_error(f));
    assert(!poulsback_fence_completion(f, &output) && output == 1);
    /* a reap's batched poll finds it ready without a poll */
    poulsback_fence_poll(&f, 1, &ready);
    assert(ready);
    assert(screen->fence_finish(screen, NULL, f, 0));
    assert(screen->fence_finish(screen, NULL, f, UINT64_MAX));
    assert(screen->fence_get_fd(screen, f) == 37 && creates == 1 && handle_exports == 1 &&
           destroys == 1);
    assert(poulsback_fence_bind_native(f, 17) == -EINVAL && closes == c + 1);
    screen->fence_reference(screen, &alias, f);
    release(screen, &f);
    assert(screen->fence_finish(screen, NULL, alias, 0) && !poulsback_fence_error(alias));
    release(screen, &alias);
    assert(queries == q && polls == p && closes == c + 1);
    puts("Mesa signalled fences: finished at once, no error, no IO, refs PASS");
}
/* What glFenceSync, glClientWaitSync and glGetSynciv ask of a fence (GL_ARB_sync): a zero timeout
 * tells an unsignalled object from a signalled one without blocking, a finite one expires, and once
 * a wait succeeds the object stays signalled for every context that holds it. */
static void gl_sync(struct pipe_screen *screen)
{
    struct pipe_fence_handle *made = NULL, *shared = NULL;
    status = 0;
    made = native();
    screen->fence_reference(screen, &shared, made);
    const unsigned p = polls;
    assert(!screen->fence_finish(screen, NULL, made, 0) && polls == p); /* GL_UNSIGNALED */
    assert(!screen->fence_finish(screen, NULL, made, 1) && polls == p + 1 && last_timeout == 1);
    status = 1;
    assert(screen->fence_finish(screen, NULL, made, 0)); /* GL_ALREADY_SIGNALED */
    release(screen, &made);
    assert(screen->fence_finish(screen, NULL, shared, 0));
    assert(screen->fence_finish(screen, NULL, shared, UINT64_MAX)); /* glWaitSync */
    assert(polls == p + 1 && !poulsback_fence_error(shared));
    release(screen, &shared);
    status = 0;
    puts("Mesa GL sync objects: unsignalled, expired, signalled for every holder PASS");
}
static int drm_fd(struct pipe_screen *screen)
{
    (void)screen;
    return 9;
}
/* Export (fence_get_fd): a job's sync-file is duplicated for the caller, the
 * fence keeps its own; the signalled fence gets a new signalled sync-file
 * whose temporary syncobj is destroyed on every path; a failure-only fence
 * has none. */
static void export_fds(struct pipe_screen *screen)
{
    struct pipe_fence_handle *f = native(), *signalled = poulsback_fence_create_signalled(),
                             *failure = poulsback_fence_create_failed(-EIO);
    unsigned c = closes, q = queries, d = dups;
    status = 0;
    assert(screen->fence_get_fd(screen, f) == 27 && dups == d + 1 && queries == q);
    dup_error = EMFILE;
    assert(screen->fence_get_fd(screen, f) == -1 && dups == d + 2);
    dup_error = 0;
    status = -EIO;
    assert(screen->fence_finish(screen, NULL, f, 0) && poulsback_fence_error(f) == -EIO);
    /* a failed job's sync-file is exported too: its error travels with it */
    assert(screen->fence_get_fd(screen, f) == 27);
    status = 0;
    creates = handle_exports = destroys = 0;
    drm_eintr = 2;
    assert(screen->fence_get_fd(screen, signalled) == 37 && !drm_eintr);
    assert(creates == 1 && handle_exports == 1 && destroys == 1);
    create_error = ENOMEM;
    assert(screen->fence_get_fd(screen, signalled) == -1 && creates == 2 && handle_exports == 1);
    assert(destroys == 1);
    create_error = 0;
    export_error = EMFILE;
    assert(screen->fence_get_fd(screen, signalled) == -1 && handle_exports == 2 && destroys == 2);
    export_error = 0;
    destroy_error = EINVAL;
    assert(screen->fence_get_fd(screen, signalled) == 37 && destroys == 3);
    destroy_error = 0;
    d = dups;
    assert(screen->fence_get_fd(screen, failure) == -1 && dups == d && creates == 4);
    release(screen, &failure);
    release(screen, &signalled);
    assert(closes == c);
    release(screen, &f);
    assert(closes == c + 1);
    puts("Native fence export: caller-owned duplicates, a new signalled sync-file, none for a "
         "failure PASS");
}
/* Import (create_fence_fd): one sync-file check at the boundary, then a
 * duplicate the new owner closes; the caller's fd is never closed. A refusal
 * closes only a duplicate it made. */
static void import_fds(struct pipe_screen *screen)
{
    struct pipe_fence_handle *f;
    unsigned c = closes, q = queries, d = dups;
    status = 0;
    f = poulsback_fence_import(17);
    assert(f && queries == q + 1 && dups == d + 1 && closes == c);
    assert(!screen->fence_finish(screen, NULL, f, 0) && !poulsback_fence_error(f));
    assert(screen->fence_get_fd(screen, f) == 27);
    status = 1;
    assert(screen->fence_finish(screen, NULL, f, UINT64_MAX) && !poulsback_fence_error(f));
    release(screen, &f);
    assert(closes == c + 1);
    /* an interrupted check is repeated */
    query_eintr = 2;
    f = poulsback_fence_import(17);
    assert(f && !query_eintr);
    release(screen, &f);
    /* a sync-file that already failed imports; its wait finishes with the error */
    status = -ETIMEDOUT;
    f = poulsback_fence_import(17);
    assert(f && screen->fence_finish(screen, NULL, f, 0) && poulsback_fence_error(f) == -ETIMEDOUT);
    release(screen, &f);
    status = 0;
    c = closes;
    d = dups;
    query_error = ENOTTY; /* not a sync-file */
    assert(!poulsback_fence_import(17) && dups == d);
    query_error = 0;
    malformed = true;
    assert(!poulsback_fence_import(17) && dups == d);
    malformed = false;
    zero_fences = true;
    assert(!poulsback_fence_import(17) && dups == d);
    zero_fences = false;
    status = 2;
    assert(!poulsback_fence_import(17) && dups == d);
    status = 0;
    dup_error = EMFILE;
    assert(!poulsback_fence_import(17) && dups == d + 1);
    dup_error = 0;
    assert(closes == c);
    puts("Native fence import: checked once, duplicated, owner closes only its duplicate PASS");
}
/* A failed job's -EIO is one loss however often its fence is read: a context
 * created between a lost context's last wait and its destroy's (a robust
 * client recreating first, destroying later) reports no reset for it. */
static void loss_once_per_fence(void)
{
    struct pipe_fence_handle *failed = poulsback_fence_create_failed(-EIO);
    struct pipe_fence_handle *other = poulsback_fence_create_failed(-EIO);
    struct poulsback_lost_view before = {0}, between, after;
    assert(failed && other);
    poulsback_lost_view_init(&before);
    assert(poulsback_fence_lost(failed, -EIO) == -EIO);
    poulsback_lost_view_init(&between);
    assert(poulsback_fence_lost(failed, -EIO) == -EIO);
    assert(poulsback_lost_status(&between) == PIPE_NO_RESET);
    assert(poulsback_lost_status(&before) == PIPE_UNKNOWN_CONTEXT_RESET);
    /* another failed job is another loss; an error other than -EIO none */
    assert(poulsback_fence_lost(other, -EINVAL) == -EINVAL);
    assert(poulsback_lost_status(&between) == PIPE_NO_RESET);
    assert(poulsback_fence_lost(other, -EIO) == -EIO);
    assert(poulsback_lost_status(&between) == PIPE_UNKNOWN_CONTEXT_RESET);
    poulsback_lost_view_init(&after);
    assert(poulsback_fence_lost(other, -EIO) == -EIO &&
           poulsback_lost_status(&after) == PIPE_NO_RESET);
    poulsback_fence_reference(&failed, NULL);
    poulsback_fence_reference(&other, NULL);
}

int main(void)
{
    struct pipe_screen screen = {0};
    struct pipe_fence_handle *f = NULL, *alias = NULL;
    unsigned before;
    loss_once_per_fence();
    assert(!poulsback_fence_screen_init(&screen));
    assert(poulsback_fence_screen_init(&screen) == -EINVAL);
    screen.get_screen_fd = drm_fd;
    assert(screen.fence_reference && screen.fence_finish && screen.fence_get_fd);
    assert(screen.fence_get_fd(&screen, NULL) == -1);
    failure_only_fences(&screen);
    signalled_fences(&screen);
    gl_sync(&screen);
    status = 0;
    f = native();
    before = polls;
    assert(!screen.fence_finish(&screen, NULL, f, 0) && polls == before);
    assert(!poulsback_fence_error(f));
    /* an interrupted status query is repeated, then the pending status is read */
    query_eintr = 3;
    assert(!screen.fence_finish(&screen, NULL, f, 0) && !query_eintr);
    assert(!poulsback_fence_error(f));
    /* an interrupted poll is repeated by libsync with the timeout it counts down in
     * whole seconds only, so 3 ms stay 3 ms */
    now = 0;
    poll_eintr = 1;
    assert(!screen.fence_finish(&screen, NULL, f, 3000000));
    assert(last_timeout == 3 && !poll_eintr && !poulsback_fence_error(f));
    /* a finite timeout rounds up to whole milliseconds */
    assert(!screen.fence_finish(&screen, NULL, f, 1500000) && last_timeout == 2);
    assert(screen.fence_finish(&screen, NULL, f, UINT64_MAX));
    assert(last_timeout == -1 && !poulsback_fence_error(f));
    screen.fence_reference(&screen, &alias, f);
    screen.fence_reference(&screen, &f, f);
    before = closes;
    release(&screen, &alias);
    assert(closes == before);
    release(&screen, &f);
    assert(closes == before + 1);
    status = -EIO;
    f = native();
    assert(screen.fence_finish(&screen, NULL, f, UINT64_MAX) && poulsback_fence_error(f) == -EIO);
    release(&screen, &f);
    /* A job that fails after the bind: its terminal status finishes the
     * wait at once (no poll), and the error is the fence's. */
    status = 0;
    f = native();
    before = polls;
    status = -ENODEV;
    assert(screen.fence_finish(&screen, NULL, f, UINT64_MAX) && polls == before);
    assert(poulsback_fence_error(f) == -ENODEV);
    release(&screen, &f);
    status = 0;
    f = native();
    readable_pending = 1;
    assert(!screen.fence_finish(&screen, NULL, f, 1000000));
    assert(sticky(&screen, f)); /* POLLIN != GPU success. */
    readable_pending = 0;
    release(&screen, &f);
    f = native();
    poll_error = EIO;
    assert(!screen.fence_finish(&screen, NULL, f, 1000000));
    assert(sticky(&screen, f));
    poll_error = 0;
    release(&screen, &f);
    f = native();
    revents_override = POLLNVAL;
    assert(!screen.fence_finish(&screen, NULL, f, 1000000));
    assert(sticky(&screen, f));
    revents_override = 0;
    release(&screen, &f);
    /* a query error on a pending fence, while the job has signalled */
    f = native();
    status = 1;
    query_error = EBADF;
    assert(!screen.fence_finish(&screen, NULL, f, 0));
    assert(sticky(&screen, f));
    query_error = 0;
    release(&screen, &f);
    /* A preallocated native owner binds its current fd without a query. A
     * refused binding closes the supplied owned input. */
    {
        unsigned c = closes, q = queries;
        assert(poulsback_fence_prepare_native(NULL) == -EINVAL && !f && closes == c);
        assert(poulsback_fence_bind_native(NULL, 17) == -EINVAL && closes == c + 1);
        assert(!poulsback_fence_prepare_native(&f) && f);
        assert(poulsback_fence_bind_native(f, -1) == -EINVAL);
        assert(!poulsback_fence_bind_native(f, 17));
        assert(queries == q && closes == c + 1);
        status = 1;
        assert(screen.fence_finish(&screen, NULL, f, UINT64_MAX) && queries == q + 1);
        release(&screen, &f);
        assert(closes == c + 2);
        status = 0;
    }
    completion_validation();
    batched_poll();
    export_fds(&screen);
    import_fds(&screen);
    immutable_completion(&screen);
    printf(
        "Mesa sync-file fences: validation/ref/FD ownership/libsync wait/EINTR/error/readability refusal PASS (%u queries,%u polls); no native job retirement\n",
        queries, polls);
    return 0;
}
