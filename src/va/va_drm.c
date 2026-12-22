// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_va.h"
#include "poulsback_video_uapi.h"
#include <drm.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int posix_ioctl(int fd, unsigned long req, void *arg)
{
#if defined(__GLIBC__)
    return ioctl(fd, req, arg);
#else
    /* musl declares the Linux ioctl request as a signed int. */
    return ioctl(fd, (int)req, arg);
#endif
}

static void *posix_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset)
{
    return mmap(addr, len, prot, flags, fd, (off_t)offset);
}

static int posix_munmap(void *addr, size_t len)
{
    return munmap(addr, len);
}

static int pb_close_fd(int fd)
{
    return close(fd);
}

static int posix_clock_monotonic_ns(uint64_t *out_ns)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0)
        return -1;
    *out_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    return 0;
}

static int posix_poll_sync_file(int fd, int timeout_ms)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int rc = poll(&pfd, 1u, timeout_ms);
    if (rc < 0)
        return -errno;
    if (rc > 0 && pfd.revents != POLLIN)
        return -EIO;
    return rc;
}

static const struct pb_va_drm_syscalls default_syscalls = {
    .ioctl_fn = posix_ioctl,
    .mmap_fn = posix_mmap,
    .munmap_fn = posix_munmap,
    .close_fn = pb_close_fd,
    .clock_ns_fn = posix_clock_monotonic_ns,
    .poll_sync_file_fn = posix_poll_sync_file,
};

static const struct pb_va_drm_syscalls *sys_of(void *user)
{
    return user ? (const struct pb_va_drm_syscalls *)user : &default_syscalls;
}

static int drm_ioctl_retry(const struct pb_va_drm_syscalls *sys, int fd, unsigned long req,
                           void *arg)
{
    int ret;
    do {
        ret = sys->ioctl_fn(fd, req, arg);
    } while (ret == -1 && errno == EINTR);
    return ret == 0 ? 0 : (errno ? -errno : -EIO);
}

/* A kernel without CAP_CODECS decodes all four. */
uint32_t pb_va_codec_caps_from_info(uint32_t caps)
{
    uint32_t out = 0u;
    if (!(caps & POULSBACK_VIDEO_CAP_CODECS))
        return PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1;
    if (caps & POULSBACK_VIDEO_CAP_CODEC_MPEG2)
        out |= PB_VA_CAP_MPEG2;
    if (caps & POULSBACK_VIDEO_CAP_CODEC_H264)
        out |= PB_VA_CAP_H264;
    if (caps & POULSBACK_VIDEO_CAP_CODEC_MPEG4)
        out |= PB_VA_CAP_MPEG4;
    if (caps & POULSBACK_VIDEO_CAP_CODEC_VC1)
        out |= PB_VA_CAP_VC1;
    return out;
}

static bool drm_probe_info(void *user, int drm_fd, struct pb_va_info *out)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};
    bool gen;
    if (drm_fd < 0 || !out)
        return false;
    if (drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PB_VIDEO_INFO, &info) != 0)
        return false;
    if (info.abi != POULSBACK_VIDEO_ABI)
        return false;
    /* Filled also when the unit is not usable (pb_va_surface_reset_probe). */
    gen = (info.caps & POULSBACK_VIDEO_CAP_RESET_GEN) != 0u;
    *out = (struct pb_va_info){
        .present = (info.caps & POULSBACK_VIDEO_CAP_PRESENT) != 0u,
        .wedged = (info.caps & POULSBACK_VIDEO_CAP_WEDGED) != 0u,
        .reset_gen_valid = gen,
        .reset_pending = gen && (info.caps & POULSBACK_VIDEO_CAP_RETAINED) != 0u,
        .reset_gen = gen ? info.reset_gen : 0u,
    };
    if (out->wedged || !out->present || (info.caps & POULSBACK_VIDEO_CAP_FW_READY) == 0u)
        return false;
    out->fw_ready = true;
    out->chip_id = (uint16_t)info.chip_id;
    out->core_id = info.core_id;
    out->core_rev = info.core_rev;
    out->stride_mask = info.stride_mask;
    out->codec_caps = pb_va_codec_caps_from_info(info.caps);
    if (info.caps & POULSBACK_VIDEO_CAP_SUBMIT_LIMITS) {
        out->max_msgs = info.max_msgs;
        out->max_cmd_bytes = info.max_cmd_bytes;
    }
    return true;
}

/* False on failure, with nothing left. */
static bool bo_create(const struct pb_va_drm_syscalls *sys, int drm_fd, uint32_t size,
                      uint32_t flags, uint32_t bo_class, bool map, struct pb_va_bo *out)
{
    struct poulsback_bo_create req = {
        .abi = POULSBACK_BO_ABI, .flags = flags, .bo_class = bo_class, .size = size};
    struct drm_gem_close close_req = {0};
    void *cpu = NULL;
    if (drm_fd < 0 || !size || !out)
        return false;
    if (drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PB_BO_CREATE, &req) != 0)
        return false;
    if (!req.handle || !req.gpu_va || req.gpu_va > UINT32_MAX || req.size < size ||
        req.size > UINT32_MAX || req.mmap_offset > (uint64_t)INT64_MAX)
        goto fail_close;
    if (map) {
        cpu = sys->mmap_fn(NULL, (size_t)req.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd,
                           (int64_t)req.mmap_offset);
        if (cpu == MAP_FAILED || !cpu)
            goto fail_close;
    }
    *out = (struct pb_va_bo){
        .handle = req.handle,
        .gpu_va = (uint32_t)req.gpu_va,
        .size = (uint32_t)req.size,
        .cpu = cpu,
    };
    return true;
fail_close:
    close_req.handle = req.handle;
    (void)drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
    return false;
}

static bool drm_bo_alloc(void *user, int drm_fd, uint32_t size, bool wc, struct pb_va_bo *out)
{
    return bo_create(sys_of(user), drm_fd, size, wc ? POULSBACK_BO_CPU_WC : 0u,
                     POULSBACK_BO_CLASS_GENERAL, true, out);
}

/* A vaPutSurface target is of the 2D class, which the X server's copy reads, and is never mapped
 * here. SCANOUT needs CPU_WC and lets Present flip it. */
static bool drm_bo_alloc_target(void *user, int drm_fd, uint32_t size, bool scanout,
                                struct pb_va_bo *out)
{
    return bo_create(sys_of(user), drm_fd, size,
                     scanout ? POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC : 0u,
                     POULSBACK_BO_CLASS_2D, false, out);
}

static void drm_bo_free(void *user, int drm_fd, struct pb_va_bo *bo)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct drm_gem_close close_req;
    if (!bo)
        return;
    if (bo->cpu && bo->size)
        (void)sys->munmap_fn(bo->cpu, bo->size);
    if (bo->handle && drm_fd >= 0) {
        memset(&close_req, 0, sizeof(close_req));
        close_req.handle = bo->handle;
        (void)drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
    }
    memset(bo, 0, sizeof(*bo));
}

static int drm_bo_export_dmabuf(void *user, int drm_fd, uint32_t handle)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct drm_prime_handle req;
    if (drm_fd < 0 || !handle)
        return -1;
    memset(&req, 0, sizeof(req));
    req.handle = handle;
    req.flags = DRM_CLOEXEC | DRM_RDWR;
    req.fd = -1;
    if (drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &req) != 0)
        return -1;
    return req.fd;
}

static int drm_wait_sync_file(const struct pb_va_drm_syscalls *sys, int fd, uint64_t deadline_ns)
{
    struct sync_file_info info = {0};
    int rc;
    do {
        uint64_t now = 0, remaining_ms;
        if (sys->clock_ns_fn(&now) != 0)
            return -EIO;
        remaining_ms = now < deadline_ns ? (deadline_ns - now + 999999u) / 1000000u : 0u;
        rc = sys->poll_sync_file_fn(fd, (int)remaining_ms);
        if (rc == -EINTR && !remaining_ms)
            return 1;
    } while (rc == -EINTR);
    if (rc <= 0)
        return rc == 0 ? 1 : rc;
    rc = drm_ioctl_retry(sys, fd, SYNC_IOC_FILE_INFO, &info);
    if (rc != 0)
        return rc;
    if (!info.num_fences || info.flags)
        return -EIO;
    if (info.status < 0)
        return info.status;
    return info.status == 1 ? 0 : -EIO;
}

static int drm_bo_wait(void *user, int drm_fd, const struct pb_va_submit_bo *bos, uint32_t count,
                       uint32_t timeout_ms)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    uint64_t start_ns = 0, deadline_ns, timeout_ns = (uint64_t)timeout_ms * 1000000u;
    if (!bos || !count || count > PB_VA_SUBMIT_MAX_BOS || timeout_ms > INT_MAX)
        return -EINVAL;
    if (!sys->poll_sync_file_fn || sys->clock_ns_fn(&start_ns) != 0 ||
        start_ns > UINT64_MAX - timeout_ns)
        return -EIO;
    deadline_ns = start_ns + timeout_ns;

    for (uint32_t i = 0; i < count; ++i) {
        struct dma_buf_export_sync_file sync = {
            .flags = bos[i].write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ,
            .fd = -1,
        };
        int fd = drm_bo_export_dmabuf(user, drm_fd, bos[i].handle);
        int rc;
        if (fd < 0)
            return -EIO;
        rc = drm_ioctl_retry(sys, fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync);
        (void)sys->close_fn(fd);
        if (rc != 0 || sync.fd < 0)
            return rc ? rc : -EIO;
        rc = drm_wait_sync_file(sys, sync.fd, deadline_ns);
        (void)sys->close_fn(sync.fd);
        if (rc != 0)
            return rc;
    }
    return 0;
}

static bool drm_syncobj_create(void *user, int drm_fd, uint32_t *handle_out)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct drm_syncobj_create req;
    if (drm_fd < 0 || !handle_out)
        return false;
    memset(&req, 0, sizeof(req));
    req.flags = DRM_SYNCOBJ_CREATE_SIGNALED;
    if (drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &req) != 0 || !req.handle)
        return false;
    *handle_out = req.handle;
    return true;
}

static void drm_syncobj_destroy(void *user, int drm_fd, uint32_t handle)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct drm_syncobj_destroy req;
    if (drm_fd < 0 || !handle)
        return;
    memset(&req, 0, sizeof(req));
    req.handle = handle;
    (void)drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &req);
}

static int drm_syncobj_check_error(const struct pb_va_drm_syscalls *sys, int drm_fd,
                                   uint32_t handle)
{
    struct drm_syncobj_handle exp;
    struct sync_file_info finfo;
    struct sync_fence_info *fences = NULL;
    int rc;
    memset(&exp, 0, sizeof(exp));
    exp.handle = handle;
    exp.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
    exp.fd = -1;
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exp);
    if (rc == -ENOENT)
        return 0;
    if (rc != 0 || exp.fd < 0)
        return rc ? rc : -EIO;
    /* The sync file holds several fences when the BO's writers (a decode, a VPP draw) were on
     * different contexts: count them, then read each one's status. */
    memset(&finfo, 0, sizeof(finfo));
    rc = drm_ioctl_retry(sys, exp.fd, SYNC_IOC_FILE_INFO, &finfo);
    if (rc == 0 && finfo.status >= 0 && finfo.num_fences) {
        const uint32_t count = finfo.num_fences;
        fences = calloc(count, sizeof(*fences));
        memset(&finfo, 0, sizeof(finfo));
        finfo.num_fences = count;
        finfo.sync_fence_info = (uint64_t)(uintptr_t)fences;
        rc = fences ? drm_ioctl_retry(sys, exp.fd, SYNC_IOC_FILE_INFO, &finfo) : -ENOMEM;
        for (uint32_t i = 0; rc == 0 && finfo.status >= 0 && i < finfo.num_fences; i++)
            if (fences[i].status < 0)
                finfo.status = fences[i].status;
    }
    free(fences);
    (void)sys->close_fn(exp.fd);
    if (rc != 0)
        return rc;
    return finfo.status < 0 ? finfo.status : 0;
}

static int drm_syncobj_wait(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct drm_syncobj_wait req;
    int64_t deadline = 0;
    int rc;
    if (drm_fd < 0 || !handle)
        return -EINVAL;
    if (timeout_ns > 0u) {
        uint64_t now_ns = 0;
        if (sys->clock_ns_fn(&now_ns) != 0)
            return -EIO;
        if (now_ns >= (uint64_t)INT64_MAX || timeout_ns >= (uint64_t)INT64_MAX - now_ns)
            deadline = INT64_MAX;
        else
            deadline = (int64_t)(now_ns + timeout_ns);
    }
    memset(&req, 0, sizeof(req));
    req.handles = (uint64_t)(uintptr_t)&handle;
    req.timeout_nsec = deadline;
    req.count_handles = 1u;
    req.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_WAIT, &req);
    if (rc == -ETIME)
        return 1;
    if (rc != 0)
        return rc;
    return drm_syncobj_check_error(sys, drm_fd, handle);
}

static int drm_syncobj_export(const struct pb_va_drm_syscalls *sys, int drm_fd, uint32_t handle)
{
    struct drm_syncobj_handle exp = {
        .handle = handle, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
    const int rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exp);
    return rc ? rc : exp.fd < 0 ? -EIO : exp.fd;
}

static int drm_syncobj_transfer(void *user, int drm_fd, uint32_t dst, uint32_t src)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    const int fd = drm_syncobj_export(sys, drm_fd, src);
    struct drm_syncobj_handle imp = {
        .handle = dst, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE, .fd = fd};
    int rc;
    if (fd < 0)
        return fd;
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp);
    (void)sys->close_fn(fd);
    return rc;
}

static int drm_submit(void *user, int drm_fd, const struct pb_va_submit *req)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct poulsback_video_bo kbos[PB_VA_SUBMIT_MAX_BOS];
    struct poulsback_video_submit kreq;
    uint32_t i;
    if (drm_fd < 0 || !req || !req->cmd_bo_handle || !req->msg_count || !req->msg_bytes ||
        !req->bos || !req->bo_count || req->bo_count > PB_VA_SUBMIT_MAX_BOS)
        return -EINVAL;
    for (i = 0; i < req->bo_count; ++i) {
        kbos[i].handle = req->bos[i].handle;
        kbos[i].flags = req->bos[i].write ? POULSBACK_VIDEO_BO_WRITE : 0u;
    }
    kreq = (struct poulsback_video_submit){
        POULSBACK_VIDEO_ABI,
        0u,
        req->context_id,
        req->cmd_bo_handle,
        req->msg_offset,
        req->msg_count,
        req->bo_count,
        0u,
        (uint64_t)(uintptr_t)kbos,
        req->out_syncobj,
        req->msg_bytes,
        {0},
    };
    return drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PB_VIDEO_SUBMIT, &kreq);
}

/* DMA_BUF_SYNC_READ takes the writers' fences: a wait on SYNCOBJ then waits for HANDLE's pending
 * writes and sees their error. */
static int drm_bo_fence_to_syncobj(void *user, int drm_fd, uint32_t handle, uint32_t syncobj)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    const int buf = drm_bo_export_dmabuf(user, drm_fd, handle);
    if (buf < 0)
        return buf;
    struct dma_buf_export_sync_file sync = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    int rc = drm_ioctl_retry(sys, buf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync);
    (void)sys->close_fn(buf);
    if (rc != 0 || sync.fd < 0)
        return rc ? rc : -EIO;
    struct drm_syncobj_handle imp = {
        .handle = syncobj, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE, .fd = sync.fd};
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp);
    (void)sys->close_fn(sync.fd);
    return rc;
}

/* A kernel without the display wait leaves the feature bit zero. */
static bool drm_bo_display_wait_supported(void *user, int drm_fd, uint32_t handle)
{
    struct poulsback_bo_info info = {.abi = POULSBACK_BO_ABI, .handle = handle};
    return !drm_ioctl_retry(sys_of(user), drm_fd, DRM_IOCTL_PB_BO_INFO, &info) &&
           (info.features & POULSBACK_BO_FEATURE_DISPLAY_WAIT);
}

static int drm_bo_display_wait(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns)
{
    /* A signal writes the time left back, so the retry keeps the limit. */
    struct poulsback_bo_display_wait req = {
        .abi = POULSBACK_BO_ABI, .handle = handle, .timeout_ns = (int64_t)timeout_ns};
    const int rc = drm_ioctl_retry(sys_of(user), drm_fd, DRM_IOCTL_PB_BO_DISPLAY_WAIT, &req);
    return rc == -ETIMEDOUT ? 1 : rc;
}

/* A 2D-class handle over PARENT's pages, never CPU-mapped (docs/internals/kernel/memory.md, 2D
 * views). -EOPNOTSUPP from a kernel without views, else the kernel's errno. */
static int drm_bo_view_2d(void *user, int drm_fd, uint32_t parent, uint32_t size,
                          struct pb_va_bo *out)
{
    const struct pb_va_drm_syscalls *sys = sys_of(user);
    struct poulsback_bo_info info = {.abi = POULSBACK_BO_ABI, .handle = parent};
    struct poulsback_bo_create req = {.abi = POULSBACK_BO_ABI,
                                      .flags = POULSBACK_BO_VIEW_2D,
                                      .bo_class = POULSBACK_BO_CLASS_2D,
                                      .size = size};
    struct drm_gem_close close_req = {0};
    int rc;
    if (drm_fd < 0 || !parent || !size || !out)
        return -EINVAL;
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PB_BO_INFO, &info);
    if (rc)
        return rc;
    if (!(info.features & POULSBACK_BO_FEATURE_2D_VIEW))
        return -EOPNOTSUPP;
    req.parent = parent;
    rc = drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_PB_BO_CREATE, &req);
    if (rc)
        return rc;
    if (!req.handle || !req.gpu_va || req.gpu_va > UINT32_MAX || req.size != size) {
        close_req.handle = req.handle;
        (void)drm_ioctl_retry(sys, drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
        return -EIO;
    }
    *out = (struct pb_va_bo){.handle = req.handle, .gpu_va = (uint32_t)req.gpu_va, .size = size};
    return 0;
}

/* Write-back and snooped, so the CPU sees the 2D core's writes without a flush. */
static bool drm_bo_alloc_stage(void *user, int drm_fd, uint32_t size, struct pb_va_bo *out)
{
    return bo_create(sys_of(user), drm_fd, size, 0u, POULSBACK_BO_CLASS_2D, true, out);
}

static uint32_t drm_context_2d_create(void *user, int drm_fd)
{
    struct poulsback_context_create req = {.abi = POULSBACK_EXEC_ABI};
    if (drm_fd < 0 || drm_ioctl_retry(sys_of(user), drm_fd, DRM_IOCTL_PB_CONTEXT_CREATE, &req))
        return 0u;
    return req.handle;
}

static void drm_context_2d_destroy(void *user, int drm_fd, uint32_t context)
{
    struct poulsback_context_destroy req = {.abi = POULSBACK_EXEC_ABI, .handle = context};
    if (drm_fd >= 0 && context)
        (void)drm_ioctl_retry(sys_of(user), drm_fd, DRM_IOCTL_PB_CONTEXT_DESTROY, &req);
}

/* The rows move as ARGB8888 pixels, 4 bytes each: GXcopy leaves the bytes unchanged. Each NV12 BO
 * is two surfaces, luma from 0 and chroma from CHROMA_OFFSET. */
static int drm_copy_2d(void *user, int drm_fd, uint32_t context, uint32_t out_syncobj,
                       const struct pb_va_copy_2d *c)
{
    struct poulsback_submit_bo bos[4];
    struct poulsback_2d_surface surfaces[6];
    struct poulsback_2d_op ops[3];
    struct poulsback_submit_2d job;
    uint32_t rows, uv_top, uv_rows;
    const bool linear = c && c->linear_dst;
    if (drm_fd < 0 || !context || !out_syncobj || !c || !c->src || !c->dst || !c->stride ||
        c->chroma_offset % c->stride || (c->x | c->width) & 3u || !c->width || !c->height ||
        (linear && (!c->linear_src || !c->linear_rows)))
        return -EINVAL;
    rows = c->chroma_offset / c->stride;
    uv_top = c->y / 2u;
    uv_rows = (c->y + c->height + 1u) / 2u - uv_top;
    memset(bos, 0, sizeof(bos));
    memset(surfaces, 0, sizeof(surfaces));
    memset(ops, 0, sizeof(ops));
    bos[0].handle = c->dst;
    bos[1].handle = c->src;
    for (uint32_t i = 0; i < 4u; ++i) {
        const bool chroma = i & 1u;
        surfaces[i] = (struct poulsback_2d_surface){
            .bo = i / 2u,
            .offset = chroma ? c->chroma_offset : 0u,
            .stride = c->stride,
            .width = c->stride / 4u,
            .height = chroma ? rows / 2u : rows,
            .format = POULSBACK_2D_ARGB8888,
        };
    }
    for (uint32_t i = 0; i < 2u; ++i) {
        const bool chroma = i == 1u;
        ops[i] = (struct poulsback_2d_op){
            .kind = POULSBACK_2D_COPY,
            .rop = 3u, /* GXcopy */
            .dst = i,
            .src = 2u + i,
            .rect = {(int32_t)(c->x / 4u), (int32_t)(chroma ? uv_top : c->y), c->width / 4u,
                     chroma ? uv_rows : c->height},
            .src_x = (int32_t)(c->x / 4u),
            .src_y = (int32_t)(chroma ? uv_top : c->y),
        };
    }
    if (linear) { /* The co-located parameters, in the same job. */
        bos[2].handle = c->linear_dst;
        bos[3].handle = c->linear_src;
        for (uint32_t i = 0; i < 2u; ++i)
            surfaces[4u + i] = (struct poulsback_2d_surface){
                .bo = 2u + i,
                .stride = PB_VA_COPY_2D_LINEAR_STRIDE,
                .width = PB_VA_COPY_2D_LINEAR_STRIDE / 4u,
                .height = c->linear_rows,
                .format = POULSBACK_2D_ARGB8888,
            };
        ops[2] = (struct poulsback_2d_op){
            .kind = POULSBACK_2D_COPY,
            .rop = 3u,
            .dst = 4u,
            .src = 5u,
            .rect = {0, 0, PB_VA_COPY_2D_LINEAR_STRIDE / 4u, c->linear_rows},
        };
    }
    job = (struct poulsback_submit_2d){.abi = POULSBACK_EXEC_ABI,
                                       .context = context,
                                       .bo_count = linear ? 4u : 2u,
                                       .surface_count = linear ? 6u : 4u,
                                       .op_count = linear ? 3u : 2u,
                                       .bos = (uint64_t)(uintptr_t)bos,
                                       .surfaces = (uint64_t)(uintptr_t)surfaces,
                                       .ops = (uint64_t)(uintptr_t)ops,
                                       .out_syncobj = out_syncobj};
    return drm_ioctl_retry(sys_of(user), drm_fd, DRM_IOCTL_PB_SUBMIT_2D, &job);
}

static uint64_t drm_clock_ns(void *user)
{
    uint64_t now = 0;
    (void)sys_of(user)->clock_ns_fn(&now);
    return now;
}

static void drm_sleep_until_ns(void *user, uint64_t deadline_ns)
{
    const struct timespec t = {.tv_sec = (time_t)(deadline_ns / 1000000000u),
                               .tv_nsec = (long)(deadline_ns % 1000000000u)};
    (void)user;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {
    }
}

static const struct pb_va_ops default_drm_ops = {
    NULL,
    drm_probe_info,
    drm_bo_alloc,
    drm_bo_free,
    drm_bo_export_dmabuf,
    drm_syncobj_create,
    drm_syncobj_destroy,
    drm_syncobj_wait,
    drm_syncobj_transfer,
    drm_bo_wait,
    drm_submit,
    drm_bo_alloc_target,
    pb_va_draw_nv12,
    pb_va_draw_release,
    pb_va_draw_bob,
    drm_bo_fence_to_syncobj,
    pb_va_draw_bob_check,
    drm_bo_display_wait_supported,
    drm_bo_display_wait,
    drm_clock_ns,
    drm_sleep_until_ns,
    drm_bo_view_2d,
    drm_bo_alloc_stage,
    drm_context_2d_create,
    drm_context_2d_destroy,
    drm_copy_2d,
};

const struct pb_va_ops *pb_va_drm_ops(void)
{
    return &default_drm_ops;
}

struct pb_va_ops pb_va_drm_make_ops(const struct pb_va_drm_syscalls *sys)
{
    struct pb_va_ops ops = default_drm_ops;
    ops.user = (void *)(uintptr_t)sys;
    return ops;
}
