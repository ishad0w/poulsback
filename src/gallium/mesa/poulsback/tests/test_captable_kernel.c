// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The capability table's kernel (test_captable.c): the poulsback UAPI as the userspace driver
 * calls it, answering every legal request with success, so a refusal the table sees is
 * userspace's own. The device is /dev/zero (a character device the winsys can reopen through
 * /proc/self/fd, as it does a DRM node); every BO's pages are its own range of one memfd, which
 * mappings of the device, of a BO's dma-buf and of a 2D view all reach. BO_CREATE places a BO in
 * its class's VA range as the kernel lays them out (a CODE BO aligned to its size, never crossing a
 * 512 KiB code bank window; E2BIG past a class's largest BO, ENOSPC when a class is full), and a
 * BO's VA, pages and handle are reused once its handle, views and dma-bufs are gone, as the
 * kernel's are; a job, a sync-file and a syncobj are done when made. On request a budget bounds the
 * bytes of the BOs and of the contexts' scenes (captable_budget, captable_scene), and jobs run
 * until something waits for them (captable_jobs_run) or fail (captable_jobs_lost). SUBMIT refuses,
 * as the kernel, a job that lists a closed BO, and one that cuts the draw mask and could split (it
 * has a continuation and depth planes with their bases) but names no mask scratch. On an SGX545 a job
 * that names one is refused, and one that cuts the mask without the depth's plane bit. */
#include "test_captable.h"
#include "test_code_write_model.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "sgx535_zls.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/falloc.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <xf86drm.h>

#define BOS 65536
#define FDS 4096
#define RANGES 4096
/* A BO's handle; its storage (pages, VA) belongs to its base BO and lives while the base, a 2D view
 * of it or a dma-buf of it holds a reference. */
static struct bo {
    uint64_t size, offset, gpu_va, bytes;
    uint32_t bo_class, flags, base;
    unsigned refs; /* a base's: its handle, its views' handles and its dma-bufs */
    unsigned job;  /* a base's: the last job that lists it */
    bool live;
} bos[BOS];
static uint32_t syncobjs;
/* The jobs submitted, and how many of them have ended: they end in order. A syncobj and a sync-file
 * stand for a job by its number, 0 for none. */
#define SYNCOBJS 65536
static unsigned jobs, jobs_ended, syncobj_job[SYNCOBJS], fd_job[FDS];
static unsigned jobs_lost = UINT_MAX; /* the first job that fails */
static bool jobs_run;
/* By handle: a context that had its first job, the bytes of its scene, and what CONTEXT_STATUS tells
 * of it once context_status has COUNTED the jobs that ended (JOB_CONTEXT, by job number). */
#define CONTEXTS 65536
static struct {
    uint32_t scene, done, copies;
    int error;
    bool drawn;
} contexts[CONTEXTS];
static uint32_t *job_context;
static unsigned counted;
static uint32_t contexts_made, scene_bytes;
static int memory = -1;
/* What a descriptor exports (a dma-buf): a copy of the exported handle's BO as it was, whose
 * base holds the storage (the handle itself can be closed and reused), and the handle. */
static struct {
    struct bo bo;
    uint32_t handle;
    bool used;
} fd_bo[FDS];
struct captable_kernel captable_kernel;

/* Free ranges, sorted and coalesced: one set per VA class, one for the memfd's pages. */
struct ranges {
    unsigned n;
    struct {
        uint64_t start, size;
    } r[RANGES];
};
/* The classes as kernel/memory/poulsback_vm_layout.c lays them out (start, end past the guard
 * page, the largest BO): PDS ends at the 3D request base, CODE is six 512 KiB banks and PARAMETER ends
 * a megabyte below it. */
static const struct {
    uint64_t start, end, max_bytes;
} classes[6] = {
    [POULSBACK_BO_CLASS_GENERAL] = {0x60000000u, 0xD0000000u - 4096u, 64u << 20},
    [POULSBACK_BO_CLASS_PDS] = {0x20000000u, 0x30000000u - 4096u, 1u << 20},
    [POULSBACK_BO_CLASS_CODE] = {0x40000000u, 0x40000000u + 6u * 0x80000u, 0x80000u},
    [POULSBACK_BO_CLASS_DEPTH] = {0x50000000u, 0x60000000u - 4096u, POULSBACK_BO_DEPTH_MAX_BYTES},
    [POULSBACK_BO_CLASS_2D] = {0xD0001000u, 0xE0000000u - 4096u, 64u << 20},
    [POULSBACK_BO_CLASS_PARAMETER] = {0x34000000u, 0x40000000u - (1u << 20), 1u << 20},
};
static struct ranges va_free[6], memory_free;
static uint64_t memory_size, bytes_held, budget;

static void ranges_put(struct ranges *s, uint64_t start, uint64_t size)
{
    unsigned i = 0;
    while (i < s->n && s->r[i].start < start)
        i++;
    if (i && s->r[i - 1].start + s->r[i - 1].size == start) {
        s->r[i - 1].size += size;
        if (i < s->n && start + size == s->r[i].start) {
            s->r[i - 1].size += s->r[i].size;
            memmove(&s->r[i], &s->r[i + 1], (s->n - i - 1) * sizeof(s->r[0]));
            s->n--;
        }
        return;
    }
    if (i < s->n && start + size == s->r[i].start) {
        s->r[i].start = start, s->r[i].size += size;
        return;
    }
    if (s->n == RANGES)
        abort(); /* the table's own bound, never the driver's */
    memmove(&s->r[i + 1], &s->r[i], (s->n - i) * sizeof(s->r[0]));
    s->r[i].start = start, s->r[i].size = size;
    s->n++;
}
/* The first ALIGNMENT-aligned SIZE bytes free in S, or UINT64_MAX. */
static uint64_t ranges_take(struct ranges *s, uint64_t size, uint64_t alignment)
{
    for (unsigned i = 0; i < s->n; i++) {
        const uint64_t start = (s->r[i].start + alignment - 1) & ~(alignment - 1),
                       end = s->r[i].start + s->r[i].size;
        if (start > end || end - start < size)
            continue;
        const uint64_t head = start - s->r[i].start, tail = end - start - size;
        if (!head && !tail) {
            memmove(&s->r[i], &s->r[i + 1], (s->n - i - 1) * sizeof(s->r[0]));
            s->n--;
        } else if (!head) {
            s->r[i].start += size, s->r[i].size -= size;
        } else {
            s->r[i].size = head;
            if (tail)
                ranges_put(s, start + size, tail);
        }
        return start;
    }
    return UINT64_MAX;
}

int captable_device(void)
{
    if (memory < 0) {
        memory = memfd_create("poulsback-captable", MFD_CLOEXEC);
        for (unsigned c = 0; c < 6; c++)
            ranges_put(&va_free[c], classes[c].start, classes[c].end - classes[c].start);
        ranges_put(&memory_free, 0, UINT64_C(1) << 40);
    }
    return open("/dev/zero", O_RDWR | O_CLOEXEC);
}

static char driver_name[] = "poulsback";
static drmVersion driver_version = {.name = driver_name, .name_len = sizeof(driver_name) - 1};
drmVersionPtr drmGetVersion(int fd)
{
    (void)fd;
    return &driver_version;
}
void drmFreeVersion(drmVersionPtr version)
{
    (void)version;
}
int drmGetNodeTypeFromFd(int fd)
{
    (void)fd;
    return DRM_NODE_RENDER;
}
/* The GMA 500 the kernel binds (docs/re/register.md), as the loader fixture names it. */
static drmPciBusInfo device_pci = {.domain = 0, .bus = 0, .dev = 2, .func = 0};
static drmPciDeviceInfo device_info = {.vendor_id = 0x8086, .device_id = 0x8108};
static drmDevice device_fixture = {
    .bustype = DRM_BUS_PCI, .businfo.pci = &device_pci, .deviceinfo.pci = &device_info};
static struct poulsback_gpu_info gpu_info = {
    .core_id = POULSBACK_GPU_CORE_SGX535, .caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D};
void captable_core(uint32_t core_id, uint32_t caps)
{
    gpu_info.core_id = core_id, gpu_info.caps = caps;
}
void captable_device_id(uint16_t id)
{
    device_info.device_id = id;
}
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *out)
{
    (void)fd, (void)flags;
    *out = &device_fixture;
    return 0;
}
void drmFreeDevice(drmDevicePtr *device)
{
    *device = NULL;
}

unsigned captable_held(void)
{
    unsigned held = 0;
    for (uint32_t h = 1; h < BOS; h++)
        held += bos[h].refs != 0;
    return held;
}

/* A free handle: neither live nor holding storage for a view or a dma-buf. */
static uint32_t handle_take(void)
{
    static uint32_t cursor;
    for (uint32_t n = 1; n < BOS; n++) {
        const uint32_t h = (cursor + n) % BOS;
        if (h && !bos[h].live && !bos[h].refs)
            return cursor = h;
    }
    return 0;
}
/* A reference of base B's storage dropped: the last frees its VA and punches out its pages. */
static void storage_put(uint32_t b)
{
    if (--bos[b].refs)
        return;
    bytes_held -= bos[b].bytes;
    ranges_put(&va_free[bos[b].bo_class], bos[b].gpu_va, bos[b].bytes);
    ranges_put(&memory_free, bos[b].offset, bos[b].bytes);
    fallocate(memory, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)bos[b].offset,
              (off_t)bos[b].bytes);
}

uint64_t captable_bytes(void)
{
    return bytes_held;
}
void captable_budget(uint64_t bytes)
{
    budget = bytes;
}
void captable_scene(uint64_t bytes)
{
    scene_bytes = (uint32_t)bytes;
}
void captable_jobs_run(bool run)
{
    jobs_run = run;
    if (!run)
        jobs_ended = jobs;
}
unsigned captable_jobs_ended(void)
{
    return jobs_ended;
}
void captable_jobs_lost(void)
{
    jobs_lost = jobs_ended + 1u;
}
/* A refusal for want of room, counted in *COUNT. A driver that asks without an end fails here. */
static int no_room(unsigned *count)
{
    if (++*count > 1000u) {
        fprintf(stderr, "captable: the driver asks for room again and again\n");
        abort();
    }
    errno = ENOSPC;
    return -1;
}

uint32_t captable_bo(uint32_t handle, void *out, size_t bytes)
{
    if (!handle || handle >= BOS || !bos[handle].live || bytes > bos[handle].bytes ||
        pread(memory, out, bytes, (off_t)bos[handle].offset) != (ssize_t)bytes)
        abort();
    return bos[handle].flags;
}

static uint64_t refuse_bytes;
static unsigned refuse_times;
void captable_refuse(uint64_t bytes, unsigned times)
{
    refuse_bytes = bytes, refuse_times = times;
}
static unsigned refuse_jobs;
static int refuse_error;
void captable_refuse_jobs(unsigned times, int error)
{
    refuse_jobs = times, refuse_error = error;
}
static int bo_create(struct poulsback_bo_create *bo)
{
    if (refuse_times && bo->size >= refuse_bytes) {
        refuse_times--;
        errno = ENOMEM;
        return -1;
    }
    const uint32_t h = handle_take();
    if (bo->abi != POULSBACK_BO_ABI || bo->bo_class > POULSBACK_BO_CLASS_PARAMETER || !bo->size ||
        !h) {
        errno = EINVAL;
        return -1;
    }
    if (bo->flags & POULSBACK_BO_VIEW_2D) {
        if (!bo->parent || bo->parent >= BOS || !bos[bo->parent].live) {
            errno = ENOENT;
            return -1;
        }
        bos[h] = bos[bo->parent];
        bos[h].size = bo->size;
        bos[h].refs = 0;
        bos[bos[h].base].refs++;
    } else {
        if (bo->size > classes[bo->bo_class].max_bytes) {
            errno = E2BIG; /* poulsback_vm_check_bo's POULSBACK_VM_TOO_BIG */
            return -1;
        }
        const uint64_t bytes = (bo->size + 4095u) & ~UINT64_C(4095);
        if (budget && bytes_held + bytes > budget) {
            captable_kernel.refused_waits += !(bo->flags & POULSBACK_BO_NO_WAIT);
            captable_kernel.refused_bytes = bytes;
            return no_room(&captable_kernel.refused_bos);
        }
        uint64_t alignment = 4096;
        while (bo->bo_class == POULSBACK_BO_CLASS_CODE && alignment < bytes)
            alignment <<= 1;
        const uint64_t va = ranges_take(&va_free[bo->bo_class], bytes, alignment);
        if (va == UINT64_MAX) {
            errno = ENOSPC; /* the class is full: a capacity error the driver reclaims for */
            return -1;
        }
        const uint64_t offset = ranges_take(&memory_free, bytes, 4096);
        if (offset + bytes > memory_size) {
            memory_size = offset + bytes;
            if (ftruncate(memory, (off_t)memory_size))
                return -1;
        }
        bos[h] = (struct bo){.size = bo->size,
                             .offset = offset,
                             .gpu_va = va,
                             .bytes = bytes,
                             .bo_class = bo->bo_class,
                             .base = h,
                             .refs = 1};
        bytes_held += bytes;
    }
    bos[h].flags = bo->flags & ~(POULSBACK_BO_NO_WAIT | POULSBACK_BO_VIEW_2D);
    bos[h].live = true;
    bo->handle = h;
    bo->gpu_va = bos[h].gpu_va;
    bo->mmap_offset = bos[h].offset;
    captable_kernel.bos++;
    return 0;
}

/* Whether job number JOB has ended; a BLOCKING wait sees its end, and that of those before it. */
static bool job_wait(unsigned job, bool blocking)
{
    if (blocking && jobs_ended < job)
        jobs_ended = job;
    return jobs_ended >= job;
}
/* Whether a partial render of JOB can keep its depth: both bases of each plane that ISP_ZLSCTL's
 * formats name are bound (submit_split in kernel/engine/poulsback_submit.c). */
static bool job_planes(const struct poulsback_submit *job)
{
    const struct poulsback_submit_reg *r = (const void *)(uintptr_t)job->raster_regs;
    uint32_t zlsctl = 0, stencil_store = 0, bound = 0;
    for (uint32_t i = 0; i < job->raster_reg_count; i++) {
        if (r[i].offset == 0x480)
            zlsctl = r[i].value;
        if (r[i].offset == 0x490 && r[i].bo)
            stencil_store = r[i].value;
        if (r[i].offset >= 0x484 && r[i].offset <= 0x490 && r[i].bo)
            bound |= 1u << (r[i].offset - 0x484) / 4u;
    }
    const uint32_t load = zlsctl >> 16 & 3u, store = zlsctl >> 18 & 3u;
    const bool stencil =
        store == SGX535_ZLS_I24ZI8S || (store == SGX535_ZLS_F32Z && stencil_store >> 31);
    const uint32_t need = stencil ? 0xfu : 0x3u;
    return load != 3u && store != 3u && (bound & need) == need;
}
/* The last job's raster registers. */
static struct poulsback_submit_reg raster[POULSBACK_SUBMIT_MAX_REGS];
static uint32_t raster_count;
uint32_t captable_raster(uint32_t offset)
{
    for (uint32_t i = 0; i < raster_count; i++)
        if (raster[i].offset == offset)
            return raster[i].value;
    return 0;
}
static int context_status(struct poulsback_context_status *s)
{
    while (counted < jobs_ended) {
        const uint32_t context = job_context[++counted];
        if (context >= CONTEXTS)
            continue;
        contexts[context].done++;
        if (counted >= jobs_lost)
            contexts[context].error = -EIO;
    }
    if (s->context >= CONTEXTS)
        abort();
    s->done_3d = contexts[s->context].done, s->done_2d = contexts[s->context].copies;
    s->error = contexts[s->context].error;
    return 0;
}
static int submit(const struct poulsback_submit *job)
{
    if (refuse_jobs) {
        refuse_jobs--;
        errno = refuse_error;
        return -1;
    }
    const struct poulsback_submit_bo *list = (const void *)(uintptr_t)job->bos;
    for (uint32_t i = 0; i < job->bo_count; i++)
        if (!list[i].handle || list[i].handle >= BOS || !bos[list[i].handle].live) {
            errno = ENOENT;
            return -1;
        }
    raster_count = job->raster_reg_count;
    assert(raster_count <= POULSBACK_SUBMIT_MAX_REGS);
    memcpy(raster, (const void *)(uintptr_t)job->raster_regs, raster_count * sizeof(raster[0]));
    captable_kernel.mask_cut = job->flags & POULSBACK_SUBMIT_DRAW_MASK_CUT;
    if (gpu_info.core_id == POULSBACK_GPU_CORE_SGX545) {
        /* its stored depth has the mask, given the word's plane bit */
        if (job->mask_bo) {
            errno = EINVAL;
            return -1;
        }
        if (captable_kernel.mask_cut && !(captable_raster(0x480) >> 20 & 1u))
            return no_room(&captable_kernel.refused_submits);
    } else if (captable_kernel.mask_cut && job->continuation && job_planes(job) && !job->mask_bo) {
        return no_room(&captable_kernel.refused_submits);
    }
    if (job->context < CONTEXTS && !contexts[job->context].drawn) {
        if (budget && scene_bytes && bytes_held + scene_bytes > budget)
            return no_room(&captable_kernel.refused_submits);
        contexts[job->context].drawn = true;
        bytes_held += contexts[job->context].scene = scene_bytes;
    }
    captable_kernel.submits++;
    captable_kernel.counted += job->query_bo && job->query_mask;
    if (!(jobs++ & 4095)) {
        job_context = realloc(job_context, (jobs + 4096u) * sizeof(*job_context));
        if (!job_context)
            abort();
    }
    job_context[jobs] = job->context;
    if (!jobs_run)
        jobs_ended = jobs;
    if (job->out_syncobj < SYNCOBJS)
        syncobj_job[job->out_syncobj] = jobs;
    for (uint32_t i = 0; i < job->bo_count; i++)
        bos[bos[list[i].handle].base].job = jobs;
    return 0;
}

static int kernel(int fd, unsigned long request, void *arg)
{
    switch (request) {
    case DRM_IOCTL_PB_BO_CREATE:
        return bo_create(arg);
    case DRM_IOCTL_PB_BO_INFO: {
        struct poulsback_bo_info *bo = arg;
        if (!bo->handle || bo->handle >= BOS || !bos[bo->handle].live) {
            errno = ENOENT;
            return -1;
        }
        bo->size = bos[bo->handle].size;
        bo->gpu_va = bos[bo->handle].gpu_va;
        bo->mmap_offset = bos[bo->handle].offset;
        bo->bo_class = bos[bo->handle].bo_class;
        bo->flags = bos[bo->handle].flags;
        bo->features = POULSBACK_BO_FEATURE_NOSTORE_SPLIT | POULSBACK_BO_FEATURE_2D_VIEW |
                       POULSBACK_BO_FEATURE_CODE_WRITE | POULSBACK_BO_FEATURE_CONTEXT_STATUS;
        return 0;
    }
    case DRM_IOCTL_PB_BO_CODE_WRITE: {
        struct poulsback_bo_code_write *w = arg;
        if (!w->handle || w->handle >= BOS || !bos[w->handle].live ||
            bos[w->handle].bo_class != POULSBACK_BO_CLASS_CODE) {
            errno = ENOENT;
            return -1;
        }
        /* the kernel's check has no form for the SGX545's phases yet */
        if (code_write_model(gpu_info.core_id == POULSBACK_GPU_CORE_SGX535 ? &poulsback_code_sgx535
                                                                           : NULL,
                             w, NULL, bos[w->handle].bytes))
            return -1;
        return pwrite(memory, (const void *)(uintptr_t)w->data, (size_t)w->size,
                      (off_t)(bos[w->handle].offset + w->offset)) == (ssize_t)w->size
                   ? 0
                   : -1;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        const struct drm_gem_close *close_bo = arg;
        if (!close_bo->handle || close_bo->handle >= BOS || !bos[close_bo->handle].live) {
            errno = EINVAL;
            return -1;
        }
        bos[close_bo->handle].live = false;
        storage_put(bos[close_bo->handle].base);
        return 0;
    }
    case DRM_IOCTL_PB_GPU_INFO: {
        struct poulsback_gpu_info *gpu = arg;
        *gpu = gpu_info;
        return 0;
    }
    case DRM_IOCTL_PB_DISPLAY_INFO:
        return 0; /* no CRTC lit: a render node's answer */
    case DRM_IOCTL_PB_BO_BUDGET: {
        struct poulsback_bo_budget *a = arg;
        /* the table's budget, else that of a machine with 1 GiB of RAM */
        a->ordinary_bytes = budget ? budget : 288u << 20;
        a->ordinary_free_bytes =
            a->ordinary_bytes > bytes_held ? a->ordinary_bytes - bytes_held : 0;
        return 0;
    }
    case DRM_IOCTL_GET_CAP:
        ((struct drm_get_cap *)arg)->value = 64;
        return 0;
    case DRM_IOCTL_SYNCOBJ_CREATE:
        ((struct drm_syncobj_create *)arg)->handle = ++syncobjs;
        return 0;
    case DRM_IOCTL_SYNCOBJ_DESTROY:
        return 0;
    case DRM_IOCTL_SYNCOBJ_WAIT: {
        const struct drm_syncobj_wait *w = arg;
        const uint32_t syncobj = *(const uint32_t *)(uintptr_t)w->handles;
        const unsigned job = syncobj < SYNCOBJS ? syncobj_job[syncobj] : 0;
        return job_wait(job, w->timeout_nsec != 0) ? 0 : (errno = ETIME, -1);
    }
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD: {
        struct drm_syncobj_handle *h = arg;
        h->fd = fcntl(memory, F_DUPFD_CLOEXEC, 0);
        if (h->fd >= 0 && h->fd < FDS)
            fd_job[h->fd] = h->handle < SYNCOBJS ? syncobj_job[h->handle] : 0;
        return h->fd < 0 ? -1 : 0;
    }
    case DMA_BUF_IOCTL_EXPORT_SYNC_FILE: {
        struct dma_buf_export_sync_file *fence = arg;
        fence->fd = fcntl(memory, F_DUPFD_CLOEXEC, 0);
        if (fence->fd >= 0 && fence->fd < FDS && fd < FDS && fd_bo[fd].used)
            fd_job[fence->fd] = bos[fd_bo[fd].bo.base].job;
        return fence->fd < 0 ? -1 : 0;
    }
    case DRM_IOCTL_PB_CONTEXT_CREATE:
        ((struct poulsback_context_create *)arg)->handle = ++contexts_made;
        return 0;
    case DRM_IOCTL_PB_CONTEXT_DESTROY: {
        const uint32_t context = ((const struct poulsback_context_destroy *)arg)->handle;
        if (context < CONTEXTS)
            bytes_held -= contexts[context].scene, contexts[context].scene = 0;
        return 0;
    }
    case DRM_IOCTL_PB_SUBMIT:
        return submit(arg);
    case DRM_IOCTL_PB_SUBMIT_2D: {
        const uint32_t context = ((const struct poulsback_submit_2d *)arg)->context;
        captable_kernel.submits_2d++;
        if (context < CONTEXTS)
            contexts[context].copies++;
        return 0;
    }
    case DRM_IOCTL_PB_CONTEXT_STATUS:
        return context_status(arg);
    case SYNC_IOC_FILE_INFO: {
        struct sync_file_info *info = arg;
        info->status = fd < 0 || fd >= FDS || job_wait(fd_job[fd], false);
        if (info->status && fd >= 0 && fd < FDS && fd_job[fd] >= jobs_lost)
            info->status = -EIO;
        info->num_fences = 1;
        return 0;
    }
    case DMA_BUF_IOCTL_SYNC:
        return 0;
    default:
        fprintf(stderr, "captable: the kernel has no ioctl 0x%lx\n", request);
        errno = ENOTTY;
        return -1;
    }
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    return kernel(fd, request, arg);
}
#ifdef __GLIBC__
int ioctl(int fd, unsigned long request, ...)
#else /* musl */
int ioctl(int fd, int request, ...)
#endif
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return kernel(fd, (unsigned int)request, arg);
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *out)
{
    (void)flags;
    if (!handle || handle >= BOS || !bos[handle].live) {
        errno = ENOENT;
        return -1;
    }
    const int dup = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0)
        return -1;
    if (dup >= FDS) {
        syscall(SYS_close, dup);
        errno = EMFILE;
        return -1;
    }
    fd_bo[dup].bo = bos[handle], fd_bo[dup].handle = handle, fd_bo[dup].used = true;
    bos[bos[handle].base].refs++; /* the dma-buf keeps the storage */
    *out = dup;
    return 0;
}
int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle)
{
    (void)fd;
    if (prime < 0 || prime >= FDS || !fd_bo[prime].used) {
        errno = EINVAL;
        return -1;
    }
    const struct bo *e = &fd_bo[prime].bo;
    uint32_t h = fd_bo[prime].handle;
    if (!bos[h].live || bos[h].base != e->base || bos[h].offset != e->offset ||
        bos[h].size != e->size) { /* the exporter's handle is gone: a new one, same storage */
        const uint32_t fresh = handle_take();
        if (!fresh) {
            errno = ENOSPC;
            return -1;
        }
        bos[fresh] = *e;
        bos[fresh].refs = 0, bos[fresh].live = true;
        bos[e->base].refs++;
        fd_bo[prime].handle = h = fresh;
    }
    *handle = h;
    return 0;
}
int close(int fd)
{
    if (fd >= 0 && fd < FDS && fd_bo[fd].used) {
        storage_put(fd_bo[fd].bo.base);
        fd_bo[fd].used = false;
    }
    if (fd >= 0 && fd < FDS)
        fd_job[fd] = 0;
    return (int)syscall(SYS_close, fd);
}

/* A fence descriptor is readable once its job has ended. */
int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    int ready = 0;
    for (nfds_t i = 0; i < count; i++) {
        const int fd = fds[i].fd;
        const bool ended = fd < 0 || fd >= FDS || job_wait(fd_job[fd], timeout != 0);
        fds[i].revents = ended ? (short)(fds[i].events & POLLIN) : 0;
        ready += ended;
    }
    return ready;
}

/* A mapping of the device at a BO's offset, or of a dma-buf from its start, is of the BO's
 * memfd pages. A file of the disk (Mesa's shader cache index) is mapped as it is. */
void *mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset)
{
    if (fd >= 0 && fd != memory && memory >= 0) {
        const bool dma_buf = fd < FDS && fd_bo[fd].used;
        struct stat st;
        if (dma_buf)
            offset += (off_t)fd_bo[fd].bo.offset;
        if (dma_buf || fstat(fd, &st) || !S_ISREG(st.st_mode))
            fd = memory;
    }
#ifdef SYS_mmap2
    return (void *)syscall(SYS_mmap2, address, length, protection, flags, fd, offset >> 12);
#else
    return (void *)syscall(SYS_mmap, address, length, protection, flags, fd, offset);
#endif
}
