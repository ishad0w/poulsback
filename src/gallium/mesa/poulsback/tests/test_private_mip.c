// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Real resource and winsys callbacks against a fake GEM namespace on /dev/zero. */
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_image.h"
#include "poulsback_metrics.h"
#include "sgx535_zls_tiles.h"
#include "poulsback_fence.h"
#include "poulsback_resource.h"
#include "poulsback_slab.h"
#include "poulsback_surface.h"
#include "poulsback_texture.h"
#include "poulsback_scene_color.h"
#include "poulsback_context_private.h"
#include "test_code_write_model.h"
#include "poulsback_context.h"
#include "sgx535_texture_words.h"
#include "sgx535_use_sim.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_screen.h"
#include "util/u_blitter.h"
#include <errno.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { HANDLE = 19, MIP_BYTES = 22369664, BO_BYTES = 22372352 };
#define GPU_VA UINT32_C(0xd0001000)
static uint64_t expected_bytes = BO_BYTES, live_bytes;
/* the plain 2D BO's flags: CPU_WC for a window back buffer (poulsback_ws_window_placement) */
static uint32_t expected_flags;
static unsigned creates, infos, closes, primes, syncs, exports, nowait_creates, imports;
static bool no_space, bad_info, bad_close;
static uint32_t cpu_sync_fault_handle;
static int cpu_sync_fault_errno;
static bool colour_copy_fixture;
static bool kms_fixture_mode;
/* An imported video plane's BO (plane_imports): its own handle, size and class. */
#define PLANE_HANDLE 61u
static bool plane_mode;
static uint64_t plane_bo_size;
/* plane_mode's BO_INFO flags and class: a VA surface's (0, GENERAL) unless a fixture sets them */
static uint32_t plane_bo_flags, plane_bo_class = POULSBACK_BO_CLASS_GENERAL;
static unsigned plane_imports, plane_closes;
static unsigned kms_create_count, kms_primary_closes, kms_private_closes;
static bool kms_prime_export_fail, kms_prime_import_fail, kms_primary_close_fail, kms_bad_bo_size;
/* Set, each PRIME import on the driver's own fd is a BO of its own (KMS_POOL_HANDLE and up), so that
 * several SCANOUT images live at once; else all are handle 52. */
#define KMS_POOL_HANDLE 70u
static bool kms_pool;
static unsigned kms_pool_next;
static bool kms_private_handle(uint32_t handle)
{
    return handle == 52 ||
           (kms_pool && handle >= KMS_POOL_HANDLE && handle < KMS_POOL_HANDLE + kms_pool_next);
}
static int kms_scanout_create_errno; /* the next SCANOUT BO_CREATE fails with it */
/* GET_LEASE on the KMS fd: -1 refused with kms_lease_errno (EACCES: not a master), 0 objects (an
 * empty lease: wlroots' allocator fd), more (a master's every mode object). */
static int kms_lease_objects = 3, kms_lease_errno = EACCES;
static bool kms_display_dark; /* DISPLAY_INFO all zero: no CRTC lit (sway's output off) */
/* The KMS fd's connectors (GETRESOURCES, GETCONNECTOR): two, the first disconnected; the second
 * connected unless kms_connector_off, listing 1024x600 and then the
 * kms_listed_width x kms_listed_height mode when that is set. A GETCONNECTOR with count_modes 0
 * (a probe) fails the test. */
static uint32_t kms_listed_width, kms_listed_height;
static bool kms_connector_off;
static unsigned kms_modes_grow; /* that many GETCONNECTORs find one mode more than asked */
static unsigned kms_connector_queries;
static int kms_primary_fd = -1;
/* A primary node's video planes (video_plane_kms, video_kms_jobs): the KMS fd is the one GET_LEASE
 * is asked on; the storage BO kms_video_source imports there as VIDEO_KMS_HANDLE. */
#define VIDEO_KMS_HANDLE 62u
static bool video_kms, kms_video_export_fail, kms_video_import_fail;
static uint32_t kms_video_source;
static unsigned kms_video_imports, kms_video_closes;
static int kms_fence_status, kms_fence_query_error;
static bool depth_sampling, indices_live;
static unsigned context_live;
static bool slice_pipeline;
static uint32_t pipeline_canonical, pipeline_staging, pipeline_scratch;
static unsigned pipeline_stage_jobs, pipeline_raw_jobs, pipeline_raw_done, pipeline_raw_rows;
/* The last slice's preserve program, the height it was last drawn with, and the raw rows of the mip
 * whose bands are not taken yet. */
static const struct poulsback_fragment *band_program;
static uint32_t band_height, band_rows_left;
/* the query counters the slice's jobs named since it was cleared */
static uint32_t pipeline_query_mask;
static int pipeline_frame_error;
static unsigned pipeline_fail_job;
static bool pipeline_export_error;
static int pipeline_alloc_fail = -1;
/* the refusal of pipeline_alloc_fail ends at the context's wait for its jobs: their storage */
static bool pipeline_alloc_retire;
/* the BO creations pipeline_alloc_fail refused; nonzero BOUND: no more than that many */
static unsigned pipeline_alloc_refusals, pipeline_alloc_bound;
/* pipeline_alloc_fail's and SUBMIT's refusals end at the next GEM close of an engine or multi BO:
 * the storage a reap frees when it finds the job that held a deleted BO done */
static bool pipeline_alloc_close;
/* the engine allocates its frame slots and query BO when it is created */
static bool engine_alloc;
/* with engine_alloc: depth BOs still come from the multi pool (CPU-mapped native depth) */
static bool depth_multi;
static int copy_error;
static unsigned copy_calls, scratch_allocs;
static bool copy_view_check;
static bool copy_any; /* a 2D copy of any BOs (pending_clears) */
static uint32_t copy_view_dst, copy_view_src;
static bool scratch_check, slot_pending;
/* slot_busy: every job is still running, so a frame wrapping onto one grows the engine's ring */
static bool slot_busy;
static unsigned slot_waits, frame_submits, raster_only_submits;
/* SUBMIT notes, for use_render's first job since use_noted was zeroed, the frame's use record as
 * the glue reads it and the job's size; use_noted counts the jobs. */
static uint32_t submit_zls; /* the last submitted job's ISP_ZLSCTL (raster register 0x480) */
static struct poulsback_ws_render *use_render;
static struct poulsback_frame_use use_submitted;
static uint32_t use_job[2];
static unsigned use_noted;
/* SUBMIT answers submit_refuse_errno to the next submit_refusals jobs while frame_submits is
 * submit_refuse_after */
static unsigned submit_refuse_after, submit_refusals;
/* whether the last SUBMIT listed the BO submit_watch, and for writing */
static uint32_t submit_watch;
static bool submit_listed, submit_written;
static int submit_refuse_errno;
/* A context whose mipmap passes' jobs SUBMIT checks and counts: each is a whole frame (a region
 * renders only its box) with no depth attachment, so never Z-free (docs/internals/mesa/frames.md#region-frames,
 * #z-free-frames) */
static const struct poulsback_context *mipmap_context;
static unsigned mipmap_level_jobs;
/* A context whose blits' jobs SUBMIT counts, and how many of them loaded the target's colour
 * rather than began cleared */
static const struct poulsback_context *copy_context;
static unsigned copy_jobs, copy_loads;
/* The last utility frame's rule check (poulsback_context_utility_sample): its refusal or NULL,
 * and the coordinates it took. */
static const char *sample_why;
static float sample_uv[4];
static unsigned sample_calls;
const char *__real_poulsback_context_utility_sample(const struct poulsback_context *,
                                                    const struct poulsback_fragment *,
                                                    const struct poulsback_fragment_texture *,
                                                    uint8_t, struct poulsback_frame_sample *);
const char *__wrap_poulsback_context_utility_sample(const struct poulsback_context *,
                                                    const struct poulsback_fragment *,
                                                    const struct poulsback_fragment_texture *,
                                                    uint8_t, struct poulsback_frame_sample *);
const char *__wrap_poulsback_context_utility_sample(const struct poulsback_context *c,
                                                    const struct poulsback_fragment *fragment,
                                                    const struct poulsback_fragment_texture *unit0,
                                                    uint8_t counter,
                                                    struct poulsback_frame_sample *out)
{
    sample_why = __real_poulsback_context_utility_sample(c, fragment, unit0, counter, out);
    if (!sample_why)
        memcpy(sample_uv, out->uv, sizeof(sample_uv));
    sample_calls++;
    return sample_why;
}
/* the least and greatest out_syncobj of the frames submitted since they were reset */
static uint32_t submit_syncobjs[2];
static bool frame_addresses;
static uint64_t frame_va[6];
static unsigned engine_next, engine_live;
#define ENGINE_HANDLE 0x100u
/* BO_INFO's features for the engine's BOs: a kernel that splits a job without store bits, or one
 * that does not */
static uint32_t engine_features =
    POULSBACK_BO_FEATURE_NOSTORE_SPLIT | POULSBACK_BO_FEATURE_CODE_WRITE;
static unsigned code_writes; /* BO_CODE_WRITEs; the model refuses none */
static unsigned sync_objects, sync_destroys;
/* Several live BOs of any size and class (the CPU copy between two resources),
 * handles from MULTI_HANDLE. */
#define MULTI_HANDLE 0x10000u
static bool multi_bo;
static unsigned multi_next, multi_live, multi_class[64];
static uint32_t multi_flags[64];       /* each BO's page flags, NO_WAIT aside */
static uint32_t multi_flags_or;        /* flags the kernel reports for the next multi BOs */
static unsigned multi_cap;             /* unless 0: a creation past as many live BOs has no room */
static unsigned multi_create_refusals; /* the next multi BO creations fail with ENOMEM */
/* SUBMIT_2D copies its rectangle between two multi BOs' memfd pages and names them */
static bool staged_copies;
static uint32_t staged_dst, staged_src;
static bool multi_close_fail;
static uint32_t multi_info_fail; /* a multi BO whose next BO_INFO the kernel refuses (EIO) */
static uint64_t multi_size[64], multi_offset[64], multi_end;
static int multi_memory = -1;
/* jobs beyond those the winsys saw completed (none runs where a fixture only builds shadows) */
static uint64_t more_completed;
uint64_t __real_poulsback_ws_completed_seen(struct poulsback_ws *ws);
uint64_t __wrap_poulsback_ws_completed_seen(struct poulsback_ws *ws);
uint64_t __wrap_poulsback_ws_completed_seen(struct poulsback_ws *ws)
{
    return __real_poulsback_ws_completed_seen(ws) + more_completed;
}
/* BO's pages, to read (unmap MULTI_SIZE bytes) */
static void *multi_pages(unsigned bo)
{
    void *map =
        mmap(NULL, multi_size[bo], PROT_READ, MAP_SHARED, multi_memory, (off_t)multi_offset[bo]);
    CHECK(map != MAP_FAILED);
    return map;
}
/* A submitted job's read of a multi BO: its handle is in RESERVED, the reservation's
 * export is a pending fence, and a SYNC_START that writes it counts as the kernel's wait.
 * FD_HANDLE names each dma-buf descriptor's BO, FD_PENDING each pending fence's. */
#define FD_TABLE 4096
static uint32_t reserved[16], fd_handle[FD_TABLE];
static bool fd_pending[FD_TABLE];
static unsigned reserved_count, reserved_write_syncs;
/* The next reservation export (DMA_BUF_IOCTL_EXPORT_SYNC_FILE) fails with this errno. */
static int sync_export_errno;
/* The fence system calls: sync-file exports of a job's syncobj (FD_FENCE marks their
 * descriptors), SYNC_IOC_FILE_INFO queries, polls without a timeout and the exports' closes. */
static bool fd_fence[FD_TABLE];
static unsigned fence_exports, fence_queries, fence_polls, fence_closes;
/* While set, a SUBMIT's job runs until a fence wait (pipeline_fence_finish) or the fixture ends
 * it: as the kernel's, it reserves the resource BOs it lists (the multi namespace's) and the
 * engine's depth scratch (JOB_SCRATCH, its last DEPTH BO) when it lists that, and its
 * completion is pending. JOB_LISTED: whether the last job listed JOB_WATCH. */
static bool jobs_run, job_listed;
/* The next SUBMIT's job alone runs until a fence wait (pipeline_fence_finish): every sync-file
 * exported of its syncobj (JOB_PENDING_SYNCOBJ) until then, listed in JOB_PENDING_FDS, is
 * pending. */
static bool job_pending_next;
static uint32_t job_pending_syncobj;
/* The first SYNC_IOC_FILE_INFO query after the next fence wait (pipeline_fence_finish) fails with
 * this errno: a reap that reads its jobs right after the context's wait */
static int wait_query_errno, query_errno;
static int job_pending_fds[8];
static unsigned job_pending_count;
static uint32_t job_watch, job_scratch;
/* The running jobs complete: their reservations end and their fences are done. */
static void jobs_finish(void)
{
    reserved_count = 0;
    memset(fd_pending, 0, sizeof(fd_pending));
}
static bool is_reserved(uint32_t handle)
{
    for (unsigned i = 0; handle && i < reserved_count; i++)
        if (reserved[i] == handle)
            return true;
    return false;
}
static void reserve(uint32_t handle, bool on)
{
    unsigned i = 0;
    while (i < reserved_count && reserved[i] != handle)
        i++;
    if (on && i == reserved_count) {
        CHECK(reserved_count < ARRAY_SIZE(reserved));
        reserved[reserved_count++] = handle;
    } else if (!on && i < reserved_count) {
        reserved[i] = reserved[--reserved_count];
    }
}
static int fd_names(int fd, uint32_t handle, bool pending)
{
    if (fd >= 0 && fd < FD_TABLE) {
        fd_handle[fd] = handle;
        fd_pending[fd] = pending;
    }
    return fd;
}
static char driver_name[] = "poulsback";
static drmVersion driver_version = {.name = driver_name, .name_len = sizeof(driver_name) - 1};
static void destroy_sampler_view(struct pipe_context *, struct pipe_sampler_view *);

drmVersionPtr drmGetVersion(int fd)
{
    CHECK(fd >= 0);
    return &driver_version;
}

void drmFreeVersion(drmVersionPtr version)
{
    CHECK(version == &driver_version);
}
int drmGetNodeTypeFromFd(int fd)
{
    CHECK(fd >= 0);
    return kms_fixture_mode || video_kms ? DRM_NODE_PRIMARY : -1;
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd >= 0);
    switch (request) {
    case DRM_IOCTL_PB_DISPLAY_INFO:
        if (kms_fixture_mode && !kms_display_dark) {
            struct poulsback_display_info *info = arg;
            info->width = info->height = 64;
            info->stride = 256;
            info->format = POULSBACK_IMAGE_FORMAT_XRGB8888;
        }
        return 0;
    case DRM_IOCTL_MODE_GET_LEASE: {
        struct drm_mode_get_lease *lease = arg;
        CHECK((kms_fixture_mode || video_kms) && !lease->count_objects && !lease->pad);
        if (video_kms)
            kms_primary_fd = fd;
        if (kms_lease_objects < 0) {
            errno = kms_lease_errno;
            return -1;
        }
        lease->count_objects = (uint32_t)kms_lease_objects;
        return 0;
    }
    case DRM_IOCTL_MODE_GETRESOURCES: {
        struct drm_mode_card_res *res = arg;
        CHECK(kms_fixture_mode && !res->count_fbs && !res->count_crtcs && !res->count_encoders);
        if (res->count_connectors) {
            uint32_t *ids = (uint32_t *)(uintptr_t)res->connector_id_ptr;
            for (uint32_t i = 0; i < res->count_connectors && i < 2; i++)
                ids[i] = 90 + i;
        }
        res->count_connectors = 2;
        return 0;
    }
    case DRM_IOCTL_MODE_GETCONNECTOR: {
        struct drm_mode_get_connector *c = arg;
        CHECK(kms_fixture_mode && c->count_modes && !c->count_props && !c->count_encoders &&
              (c->connector_id == 90 || c->connector_id == 91));
        kms_connector_queries++;
        /* a disconnected connector keeps its last probe's modes until the next probe */
        const bool on = c->connector_id == 91;
        uint32_t count = on ? (kms_listed_width ? 2u : 1u) : 0u;
        if (on && kms_modes_grow) { /* another client's probe grew the list since the count */
            kms_modes_grow--;
            count = c->count_modes + 1;
        }
        c->connection = on && !kms_connector_off ? 1 : 2;
        if (count && c->count_modes >= count) {
            struct drm_mode_modeinfo *m = (struct drm_mode_modeinfo *)(uintptr_t)c->modes_ptr;
            memset(m, 0, count * sizeof(*m));
            m[0].hdisplay = 1024, m[0].vdisplay = 600; /* the panel's: no fixture size */
            if (count > 1) {
                m[count - 1].hdisplay = (uint16_t)kms_listed_width;
                m[count - 1].vdisplay = (uint16_t)kms_listed_height;
            }
        }
        c->count_modes = count;
        return 0;
    }
    case DRM_IOCTL_GET_CAP: {
        struct drm_get_cap *cap = arg;
        CHECK((kms_fixture_mode || video_kms) && (cap->capability == DRM_CAP_CURSOR_WIDTH ||
                                                  cap->capability == DRM_CAP_CURSOR_HEIGHT));
        cap->value = 64; /* the DRM core's default: our kernel sets no cursor size */
        return 0;
    }
    case DMA_BUF_IOCTL_EXPORT_SYNC_FILE: {
        /* no job samples the storage: the kernel's signalled stub fence; a RESERVED BO's
         * is pending */
        struct dma_buf_export_sync_file *fence = arg;
        CHECK(fence->flags == DMA_BUF_SYNC_RW);
        if (sync_export_errno) {
            errno = sync_export_errno;
            sync_export_errno = 0;
            return -1;
        }
        const bool pending = fd < FD_TABLE && is_reserved(fd_handle[fd]);
        fence->fd = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), 0, pending);
        return fence->fd < 0 ? -1 : 0;
    }
    case DRM_IOCTL_PB_BO_CREATE: {
        struct poulsback_bo_create *bo = arg;
        /* the KMS fixture's SCANOUT images; its write-back ones are ordinary 2D BOs */
        if (kms_fixture_mode && bo->bo_class == POULSBACK_BO_CLASS_2D &&
            (bo->flags & POULSBACK_BO_SCANOUT)) {
            CHECK(bo->size == 16384 && bo->bo_class == POULSBACK_BO_CLASS_2D);
            CHECK((bo->flags & ~POULSBACK_BO_NO_WAIT) ==
                  (POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC));
            if (kms_scanout_create_errno) {
                errno = kms_scanout_create_errno;
                kms_scanout_create_errno = 0;
                return -1;
            }
            kms_create_count++;
            kms_primary_fd = fd;
            bo->handle = 51;
            bo->gpu_va = GPU_VA;
            if (kms_bad_bo_size)
                bo->size = 4096;
            return 0;
        }
        if ((slice_pipeline || colour_copy_fixture) && pipeline_alloc_fail >= 0) {
            if (!pipeline_alloc_fail) {
                pipeline_alloc_refusals++;
                CHECK(!pipeline_alloc_bound || pipeline_alloc_refusals <= pipeline_alloc_bound);
                errno = ENOSPC;
                return -1;
            }
            pipeline_alloc_fail--;
        }
        if (engine_alloc && !(depth_multi && bo->bo_class == POULSBACK_BO_CLASS_DEPTH) &&
            (!(slice_pipeline || colour_copy_fixture) || bo->bo_class != POULSBACK_BO_CLASS_2D) &&
            !(bo->bo_class == POULSBACK_BO_CLASS_GENERAL && !indices_live &&
              bo->size == POULSBACK_FRAME_SEQUENCE * 2u)) {
            CHECK(bo->abi == POULSBACK_BO_ABI);
            if (scratch_check && bo->bo_class == POULSBACK_BO_CLASS_DEPTH) {
                CHECK(bo->size == poulsback_frame_depth_bytes(64, 64));
                scratch_allocs++;
            }
            bo->handle = ENGINE_HANDLE + engine_next++;
            if (jobs_run && bo->bo_class == POULSBACK_BO_CLASS_DEPTH)
                job_scratch = bo->handle;
            bo->gpu_va = GPU_VA + UINT32_C(0x8000000) + UINT64_C(0x10000) * bo->handle;
            if (frame_addresses) {
                CHECK(bo->bo_class < 6);
                const uint64_t alignment =
                    bo->bo_class == POULSBACK_BO_CLASS_CODE ? bo->size : 4096u;
                bo->gpu_va = (frame_va[bo->bo_class] + alignment - 1) & ~(alignment - 1);
                if (bo->bo_class == POULSBACK_BO_CLASS_CODE &&
                    bo->gpu_va / 0x80000u != (bo->gpu_va + bo->size - 1) / 0x80000u)
                    bo->gpu_va = (bo->gpu_va + 0x7ffffu) & ~UINT64_C(0x7ffff);
                frame_va[bo->bo_class] = bo->gpu_va + bo->size;
            }
            engine_live++;
            /* pages of their own: the frame writer's stores never land in a texture's */
            if (slice_pipeline || multi_bo) {
                bo->mmap_offset = multi_end;
                multi_end += (bo->size + 4095u) & ~UINT64_C(4095);
            }
            return 0;
        }
        if (depth_sampling && bo->bo_class == POULSBACK_BO_CLASS_GENERAL) {
            CHECK(!indices_live && bo->abi == POULSBACK_BO_ABI &&
                  bo->size == POULSBACK_FRAME_SEQUENCE * 2u &&
                  (bo->flags & ~POULSBACK_BO_NO_WAIT) == POULSBACK_BO_CPU_WC);
            indices_live = true;
            bo->handle = HANDLE + 1;
            bo->gpu_va = GPU_VA + UINT32_C(0x4000000);
            if (slice_pipeline || multi_bo) {
                bo->mmap_offset = multi_end;
                multi_end += (bo->size + 4095u) & ~UINT64_C(4095);
            }
            return 0;
        }
        if (multi_bo && multi_create_refusals) {
            multi_create_refusals--;
            errno = ENOMEM;
            return -1;
        }
        if (multi_bo) {
            if (multi_cap && multi_live >= multi_cap) {
                errno = ENOSPC;
                return -1;
            }
            CHECK(bo->abi == POULSBACK_BO_ABI && multi_next < 64);
            /* each BO has its own pages of the memfd the domain was made on, so
             * what a mapping wrote is there for the next */
            multi_class[multi_next] = bo->bo_class;
            multi_flags[multi_next] = (bo->flags & ~POULSBACK_BO_NO_WAIT) | multi_flags_or;
            multi_size[multi_next] = bo->size;
            multi_offset[multi_next] = multi_end;
            multi_end += (bo->size + 4095u) & ~UINT64_C(4095);
            bo->mmap_offset = multi_offset[multi_next];
            bo->handle = MULTI_HANDLE + multi_next;
            bo->gpu_va = GPU_VA + UINT64_C(0x400000) * (1 + multi_next++);
            multi_live++;
            return 0;
        }
        /* one texture's BO at a time: no room for the storage that a draw would move it to */
        if (live_bytes && bo->flags & POULSBACK_BO_CPU_WC) {
            errno = ENOSPC;
            return -1;
        }
        CHECK(!live_bytes && bo->abi == POULSBACK_BO_ABI && bo->size == expected_bytes &&
              bo->bo_class == (depth_sampling ? POULSBACK_BO_CLASS_DEPTH : POULSBACK_BO_CLASS_2D) &&
              (bo->flags & ~POULSBACK_BO_NO_WAIT) ==
                  (depth_sampling ? POULSBACK_BO_CPU_WC : expected_flags));
        creates++;
        nowait_creates += !!(bo->flags & POULSBACK_BO_NO_WAIT);
        if (no_space) {
            errno = ENOSPC;
            return -1;
        }
        live_bytes = bo->size;
        bo->handle = HANDLE;
        bo->gpu_va = GPU_VA;
        return 0;
    }
    case DRM_IOCTL_PB_BO_CODE_WRITE: {
        struct poulsback_bo_code_write *w = arg;
        CHECK(engine_live && w->handle >= ENGINE_HANDLE && w->handle < MULTI_HANDLE);
        code_writes++;
        const int refused = code_write_model(w, NULL, UINT64_C(0x80000));
        CHECK(!refused);
        return 0;
    }
    case DRM_IOCTL_PB_BO_INFO: {
        struct poulsback_bo_info *bo = arg;
        if (bo->handle >= ENGINE_HANDLE && bo->handle < MULTI_HANDLE) {
            CHECK(engine_live && bo->abi == POULSBACK_BO_ABI); /* the engine's feature query */
            bo->features = engine_features;
            return 0;
        }
        if (plane_mode && bo->handle == PLANE_HANDLE) {
            bo->size = plane_bo_size;
            bo->gpu_va = GPU_VA;
            bo->bo_class = plane_bo_class;
            bo->flags = plane_bo_flags;
            return 0;
        }
        if (kms_fixture_mode && bo->handle != HANDLE) {
            CHECK(bo->handle == 51 || kms_private_handle(bo->handle));
            if (bo->handle != 51)
                CHECK(fd != kms_primary_fd);
            bo->size = 16384;
            bo->gpu_va = GPU_VA;
            bo->bo_class = POULSBACK_BO_CLASS_2D;
            return 0;
        }
        if (multi_bo && bo->handle >= MULTI_HANDLE) {
            const unsigned i = bo->handle - MULTI_HANDLE;
            CHECK(multi_live && bo->abi == POULSBACK_BO_ABI && i < multi_next);
            if (bo->handle == multi_info_fail) {
                multi_info_fail = 0;
                errno = EIO;
                return -1;
            }
            bo->size = multi_size[i];
            bo->mmap_offset = multi_offset[i];
            bo->gpu_va = GPU_VA + UINT64_C(0x400000) * (1 + i);
            bo->bo_class = multi_class[i];
            bo->flags = multi_flags[i];
            return 0;
        }
        CHECK(live_bytes && bo->abi == POULSBACK_BO_ABI && bo->handle == HANDLE);
        infos++;
        bo->size = bad_info ? 4096 : live_bytes;
        bo->gpu_va = GPU_VA;
        bo->bo_class = POULSBACK_BO_CLASS_2D;
        return 0;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        const struct drm_gem_close *close_bo = arg;
        if (video_kms && close_bo->handle == VIDEO_KMS_HANDLE) {
            CHECK(fd == kms_primary_fd);
            kms_video_closes++;
            return 0;
        }
        if (kms_fixture_mode && (close_bo->handle == 51 || kms_private_handle(close_bo->handle))) {
            if (close_bo->handle == 51) {
                CHECK(fd == kms_primary_fd);
                kms_primary_closes++;
                if (kms_primary_close_fail) {
                    errno = EIO;
                    return -1;
                }
            } else {
                CHECK(fd != kms_primary_fd);
                kms_private_closes++;
            }
            return 0;
        }
        if (plane_mode && close_bo->handle == PLANE_HANDLE) {
            CHECK(!video_kms || fd != kms_primary_fd);
            plane_closes++;
            return 0;
        }
        if (multi_bo && close_bo->handle >= MULTI_HANDLE) {
            CHECK(multi_live);
            if (multi_close_fail) { /* the kernel refuses this close once */
                multi_close_fail = false;
                errno = EIO;
                return -1;
            }
            multi_live--;
            if (pipeline_alloc_close)
                pipeline_alloc_fail = -1, submit_refusals = 0;
            return 0;
        }
        if (close_bo->handle >= ENGINE_HANDLE) {
            CHECK(engine_live);
            engine_live--;
            if (pipeline_alloc_close)
                pipeline_alloc_fail = -1, submit_refusals = 0;
            return 0;
        }
        if (depth_sampling && close_bo->handle == HANDLE + 1) {
            CHECK(indices_live);
            indices_live = false;
            return 0;
        }
        CHECK(live_bytes && close_bo->handle == HANDLE);
        closes++;
        if (bad_close) {
            errno = EIO;
            return -1;
        }
        live_bytes = 0;
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_CREATE: {
        struct drm_syncobj_create *sync = arg;
        CHECK(depth_sampling && !sync->flags);
        sync->handle = ++sync_objects;
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_DESTROY:
        CHECK(depth_sampling && ((struct drm_syncobj_destroy *)arg)->handle <= sync_objects);
        sync_destroys++;
        return 0;
    case DRM_IOCTL_PB_SUBMIT: {
        const struct poulsback_submit *job = arg;
        CHECK(job->abi == POULSBACK_EXEC_ABI && job->context == 200 && job->bo_count &&
              job->out_syncobj);
        /* a raster-only job (a plain utility read) has no TA pass, query or continuation */
        if (job->flags & POULSBACK_SUBMIT_RASTER_ONLY) {
            CHECK(!job->ta_reg_count && !job->query_mask && !job->continuation);
            raster_only_submits++;
        }
        if (use_render && !use_noted++) {
            poulsback_ws_render_frame_use(use_render, &use_submitted);
            use_job[0] = job->width, use_job[1] = job->height;
        }
        const struct poulsback_submit_reg *raster = (const void *)(uintptr_t)job->raster_regs;
        for (unsigned i = 0; i < job->raster_reg_count; i++)
            if (raster[i].offset == 0x480u)
                submit_zls = raster[i].value;
        submit_listed = submit_written = false;
        for (unsigned i = 0; submit_watch && i < job->bo_count; i++) {
            const struct poulsback_submit_bo *bo = (const void *)(uintptr_t)job->bos;
            if (bo[i].handle == submit_watch) {
                submit_listed = true;
                submit_written = bo[i].flags & POULSBACK_SUBMIT_BO_WRITE;
            }
        }
        if (submit_refusals && frame_submits == submit_refuse_after) {
            submit_refusals--;
            errno = submit_refuse_errno;
            return -1;
        }
        if (copy_context) {
            copy_jobs++;
            copy_loads += copy_context->color_load;
        }
        if (mipmap_context && mipmap_context->mipmap_pass) {
            struct poulsback_frame_use use;
            poulsback_ws_render_frame_use(mipmap_context->render, &use);
            CHECK(use.whole && !mipmap_context->scene_depth_target && !use.zs);
            mipmap_level_jobs++;
        }
        if (jobs_run) {
            const struct poulsback_submit_bo *bos = (const void *)(uintptr_t)job->bos;
            job_listed = false;
            for (unsigned i = 0; i < job->bo_count; i++) {
                if (bos[i].handle >= MULTI_HANDLE || bos[i].handle == job_scratch)
                    reserve(bos[i].handle, true);
                job_listed |= bos[i].handle == job_watch;
            }
        }
        frame_submits++;
        if (job_pending_next)
            job_pending_syncobj = job->out_syncobj, job_pending_next = false;
        submit_syncobjs[0] = MIN2(submit_syncobjs[0], job->out_syncobj);
        submit_syncobjs[1] = MAX2(submit_syncobjs[1], job->out_syncobj);
        if (slice_pipeline) {
            const struct poulsback_submit_bo *bos = (const void *)(uintptr_t)job->bos;
            bool canonical = false, staging = false, scratch = false;
            for (unsigned i = 0; i < job->bo_count; i++) {
                if (bos[i].handle == pipeline_canonical) {
                    CHECK(!bos[i].flags);
                    canonical = true;
                }
                if (bos[i].handle == pipeline_staging) {
                    staging = true;
                    if (bos[i].flags & POULSBACK_SUBMIT_BO_WRITE)
                        pipeline_stage_jobs++;
                }
                if (bos[i].handle == pipeline_scratch) {
                    CHECK(bos[i].flags & POULSBACK_SUBMIT_BO_WRITE);
                    scratch = true;
                }
            }
            CHECK(staging);
            pipeline_query_mask |= job->query_mask;
            if (scratch) {
                CHECK(canonical && job->continuation);
                CHECK(!job->query_mask);
                pipeline_raw_jobs++;
            }
            if (pipeline_fail_job && pipeline_fail_job <= frame_submits && pipeline_frame_error) {
                errno = pipeline_frame_error;
                return -1;
            }
            /* a raw band: at most 2^17 scratch texels, its rows summed */
            CHECK(!scratch || job->width * job->height <= 1u << 17);
            /* the band's draws were told the rows from its first one on */
            CHECK(!scratch || band_height == band_rows_left);
            band_rows_left -= scratch ? job->height : 0;
            pipeline_raw_done += scratch;
            pipeline_raw_rows += scratch ? job->height : 0;
        }
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_WAIT: {
        const struct drm_syncobj_wait *wait = arg;
        /* one wait without a deadline, only for a job that ends (a running one would block) */
        CHECK(wait->count_handles == 1 && wait->timeout_nsec == INT64_MAX && slot_pending);
        slot_pending = false;
        slot_waits++;
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD: {
        struct drm_syncobj_handle *h = arg;
        CHECK(h->flags == DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE);
        if (slice_pipeline && pipeline_export_error) {
            errno = EMFILE;
            return -1;
        }
        const bool job_pending = job_pending_syncobj && h->handle == job_pending_syncobj;
        h->fd = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), 0, jobs_run);
        if (job_pending) {
            CHECK(job_pending_count < ARRAY_SIZE(job_pending_fds));
            job_pending_fds[job_pending_count++] = h->fd;
        }
        CHECK(h->fd >= 0);
        fence_exports++;
        if (h->fd < FD_TABLE)
            fd_fence[h->fd] = true;
        return 0;
    }
    case DRM_IOCTL_PB_SUBMIT_2D: {
        const struct poulsback_submit_2d *job = arg;
        const struct poulsback_submit_bo *bos = (void *)(uintptr_t)job->bos;
        const struct poulsback_2d_surface *surfaces = (void *)(uintptr_t)job->surfaces;
        const struct poulsback_2d_op *op = (void *)(uintptr_t)job->ops;
        CHECK(job->abi == POULSBACK_EXEC_ABI && job->context == 200 && job->op_count == 1 &&
              job->out_syncobj);
        if (slice_pipeline) {
            CHECK(job->bo_count == 2 && job->surface_count == 2 &&
                  bos[0].handle == pipeline_canonical && bos[1].handle == pipeline_scratch);
            CHECK(surfaces[0].format == POULSBACK_2D_ARGB8888 &&
                  surfaces[1].format == POULSBACK_2D_ARGB8888);
            CHECK(op->rect.width == surfaces[0].width && op->rect.height == surfaces[0].height);
        } else if (staged_copies) {
            CHECK(job->bo_count == 2 && job->surface_count == 2 && op->kind == POULSBACK_2D_COPY &&
                  op->rop == 3 && op->dst != op->src);
            const struct poulsback_2d_surface *to = &surfaces[op->dst], *from = &surfaces[op->src];
            staged_dst = bos[to->bo].handle;
            staged_src = bos[from->bo].handle;
            CHECK(staged_dst >= MULTI_HANDLE && staged_src >= MULTI_HANDLE);
            const uint64_t dst_at = multi_offset[staged_dst - MULTI_HANDLE] + to->offset,
                           src_at = multi_offset[staged_src - MULTI_HANDLE] + from->offset;
            uint8_t row[4 * 2048];
            CHECK(op->rect.width <= 2048);
            for (uint32_t y = 0; y < op->rect.height; y++) {
                const size_t bytes = 4u * op->rect.width;
                CHECK(pread(multi_memory, row, bytes,
                            (off_t)(src_at + (uint64_t)(op->src_y + y) * from->stride +
                                    4u * (uint32_t)op->src_x)) == (ssize_t)bytes);
                CHECK(pwrite(multi_memory, row, bytes,
                             (off_t)(dst_at + (uint64_t)((uint32_t)op->rect.y + y) * to->stride +
                                     4u * (uint32_t)op->rect.x)) == (ssize_t)bytes);
            }
        } else if (copy_view_check) {
            CHECK(job->bo_count == 2 && job->surface_count == 2 && bos[0].handle == copy_view_dst &&
                  bos[1].handle == copy_view_src);
            CHECK(surfaces[0].offset == 8 && surfaces[1].offset == 0);
            for (unsigned i = 0; i < 2; i++)
                CHECK(surfaces[i].stride == 128 && surfaces[i].width == 1 &&
                      surfaces[i].height == 1 && surfaces[i].format == POULSBACK_2D_ARGB8888);
            CHECK(op->kind == POULSBACK_2D_COPY && op->rop == 3 && !op->dst && op->src == 1 &&
                  !op->rect.x && !op->rect.y && op->rect.width == 1 && op->rect.height == 1 &&
                  !op->src_x && !op->src_y);
        } else if (copy_any) {
            /* pending_clears' blit: its 2D copy is counted, not checked */
        } else {
            CHECK(job->bo_count == 1 && job->surface_count == 1 &&
                  bos[0].handle == (kms_fixture_mode ? 52u : HANDLE));
            CHECK(surfaces[0].stride == 256 && surfaces[0].width == 64 &&
                  surfaces[0].height == 64 &&
                  surfaces[0].format ==
                      (kms_fixture_mode ? POULSBACK_2D_XRGB8888 : POULSBACK_2D_ARGB8888));
            CHECK(op->kind == POULSBACK_2D_COPY && op->rop == 3 && !op->dst && !op->src &&
                  op->rect.x == 3 && op->rect.y == 4 && op->rect.width == 7 &&
                  op->rect.height == 8 && op->src_x == 1 && op->src_y == 2);
        }
        copy_calls++;
        /* this copy runs until the pending list is cleared; a later copy on its syncobj exports
         * sync-files of its own */
        if (job_pending_next)
            job_pending_syncobj = job->out_syncobj, job_pending_next = false;
        else if (job->out_syncobj == job_pending_syncobj)
            job_pending_syncobj = 0;
        if (copy_error) {
            errno = copy_error;
            return -1;
        }
        return 0;
    }
    case DRM_IOCTL_PB_CONTEXT_CREATE: {
        struct poulsback_context_create *context = arg;
        CHECK(depth_sampling && (slice_pipeline || !context_live) &&
              context->abi == POULSBACK_EXEC_ABI && !context->flags);
        context_live++;
        context->handle = 200;
        return 0;
    }
    case DRM_IOCTL_PB_CONTEXT_DESTROY:
        CHECK(depth_sampling && context_live &&
              ((struct poulsback_context_destroy *)arg)->handle == 200);
        context_live--;
        return 0;
    case DMA_BUF_IOCTL_SYNC: { /* libdrm's drmIoctl: the ioctl, repeated on EINTR and EAGAIN */
        int ret;
        do
            ret = ioctl(fd, request, arg);
        while (ret == -1 && (errno == EINTR || errno == EAGAIN));
        return ret;
    }
    default:
        CHECK(false);
        return -1;
    }
}

/* The next fragment draw is refused with FRAGMENT_REFUSAL, once. */
static const char *fragment_refusal;
const struct poulsback_frame_fragment *
__real_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal)
{
    if (f == band_program)
        band_height = s->height;
    if (!fragment_refusal)
        return __real_poulsback_fragment_draw(f, s, refusal);
    *refusal = fragment_refusal;
    fragment_refusal = NULL;
    return NULL;
}

struct poulsback_fragment *__real_poulsback_fragment_create_slice(uint32_t px, uint32_t py,
                                                                  uint32_t pz, uint32_t width,
                                                                  uint32_t height, uint32_t slice,
                                                                  bool preserve);
struct poulsback_fragment *__wrap_poulsback_fragment_create_slice(uint32_t px, uint32_t py,
                                                                  uint32_t pz, uint32_t width,
                                                                  uint32_t height, uint32_t slice,
                                                                  bool preserve);
struct poulsback_fragment *__wrap_poulsback_fragment_create_slice(uint32_t px, uint32_t py,
                                                                  uint32_t pz, uint32_t width,
                                                                  uint32_t height, uint32_t slice,
                                                                  bool preserve)
{
    struct poulsback_fragment *f =
        __real_poulsback_fragment_create_slice(px, py, pz, width, height, slice, preserve);
    if (preserve) {
        band_program = f;
        band_rows_left = MAX2(px * py * pz / 2048u, 1u);
    }
    return f;
}

/* The next texture's words are refused, once. */
static bool words_refused;
enum sgx535_texture_status __real_sgx535_texture_words(const struct sgx535_texture_layout *,
                                                       const struct sgx535_texture_sampler *,
                                                       const struct sgx535_texture_view *, uint32_t,
                                                       uint32_t[3]);
enum sgx535_texture_status __wrap_sgx535_texture_words(const struct sgx535_texture_layout *,
                                                       const struct sgx535_texture_sampler *,
                                                       const struct sgx535_texture_view *, uint32_t,
                                                       uint32_t[3]);
enum sgx535_texture_status __wrap_sgx535_texture_words(const struct sgx535_texture_layout *layout,
                                                       const struct sgx535_texture_sampler *sampler,
                                                       const struct sgx535_texture_view *view,
                                                       uint32_t address, uint32_t words[3])
{
    if (!words_refused)
        return __real_sgx535_texture_words(layout, sampler, view, address, words);
    words_refused = false;
    return SGX535_TEXTURE_INVALID;
}

/* descriptors this process has open */
static unsigned open_fds(void)
{
    unsigned n = 0;
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir);
    while (readdir(dir))
        n++;
    closedir(dir);
    return n;
}
int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle)
{
    if (video_kms && fd == kms_primary_fd) {
        CHECK(prime >= 0 && prime < FD_TABLE && fd_handle[prime] == kms_video_source);
        if (kms_video_import_fail) {
            errno = EIO;
            return -1;
        }
        *handle = VIDEO_KMS_HANDLE;
        kms_video_imports++;
        return 0;
    }
    if (plane_mode) {
        CHECK(fd >= 0 && prime >= 0);
        *handle = PLANE_HANDLE;
        plane_imports++;
        return 0;
    }
    if (kms_fixture_mode) {
        CHECK(fd >= 0 && prime >= 0);
        CHECK(fd != kms_primary_fd);
        if (kms_prime_import_fail) {
            errno = EIO;
            return -1;
        }
        *handle = kms_pool ? KMS_POOL_HANDLE + kms_pool_next++ : 52;
        return 0;
    }
    CHECK(fd >= 0 && prime >= 0 && live_bytes);
    *handle = HANDLE;
    imports++;
    return 0;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *out)
{
    if (plane_mode && handle == PLANE_HANDLE) {
        /* DRM_CLOEXEC alone: the KMS import's (poulsback_ws_image_kms_handle) */
        CHECK(fd >= 0 && (!video_kms || fd != kms_primary_fd) &&
              (flags == (DRM_CLOEXEC | DRM_RDWR) || flags == DRM_CLOEXEC));
        if (kms_video_export_fail) {
            errno = EIO;
            return -1;
        }
        *out = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), handle, false);
        return *out < 0 ? -1 : 0;
    }
    if (kms_fixture_mode) {
        /* DRM_CLOEXEC alone: the reservation's export (poulsback_ws_storage_fence) */
        CHECK(fd >= 0 && (handle == 51 || handle == 52) &&
              (flags == (DRM_CLOEXEC | DRM_RDWR) || flags == DRM_CLOEXEC));
        CHECK((handle == 51) == (fd == kms_primary_fd));
        if (kms_prime_export_fail && handle == 51) {
            errno = EIO;
            return -1;
        }
        *out = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), handle, false);
        return *out < 0 ? -1 : 0;
    }
    if (multi_bo && handle >= MULTI_HANDLE) {
        CHECK(multi_live && (flags == (DRM_CLOEXEC | DRM_RDWR) || flags == DRM_CLOEXEC));
        *out = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), handle, false);
        return *out < 0 ? -1 : 0;
    }
    /* DRM_CLOEXEC alone: the reservation's export (poulsback_ws_storage_fence) */
    CHECK(live_bytes && handle == HANDLE &&
          (flags == (DRM_CLOEXEC | DRM_RDWR) || flags == DRM_CLOEXEC));
    if (flags == DRM_CLOEXEC)
        exports++;
    else
        primes++;
    *out = fd_names(fcntl(fd, F_DUPFD_CLOEXEC, 0), handle, false);
    return *out < 0 ? -1 : 0;
}

/* A sync-file's status: a pending reservation is asked about only while a fixture reserves BOs */
static int fence_status(int fd)
{
    for (unsigned i = 0; i < job_pending_count; i++)
        if (job_pending_fds[i] == fd)
            return 0;
    return reserved_count && fd < FD_TABLE && fd_pending[fd] ? 0
           : kms_fence_status                                ? kms_fence_status
           : slot_pending || slot_busy                       ? 0
                                                             : 1;
}
/* A poll without a timeout answers as SYNC_IOC_FILE_INFO does: a pending fence is not readable,
 * a query error is an error event. A wait (a timeout) is the system call's. */
int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    int ready = 0;
    if (timeout) {
        const struct timespec t = {timeout / 1000, (long)(timeout % 1000) * 1000000};
        return ppoll(fds, count, timeout < 0 ? NULL : &t, NULL);
    }
    fence_polls++;
    for (nfds_t i = 0; i < count; i++) {
        fds[i].revents = kms_fence_query_error     ? POLLERR
                         : fence_status(fds[i].fd) ? (short)(fds[i].events & POLLIN)
                                                   : 0;
        ready += !!fds[i].revents;
    }
    return ready;
}
/* An export's close is counted; every close is the system call's. */
int close(int fd)
{
    if (fd >= 0 && fd < FD_TABLE && fd_fence[fd]) {
        fd_fence[fd] = false;
        fence_closes++;
    }
    return (int)syscall(SYS_close, fd);
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    CHECK(fd >= 0);
    if (request == SYNC_IOC_FILE_INFO) {
        struct sync_file_info *info = arg;
        fence_queries++;
        if (query_errno) {
            errno = query_errno;
            query_errno = 0;
            return -1;
        }
        if (kms_fence_query_error) {
            errno = kms_fence_query_error;
            return -1;
        }
        info->status = fence_status(fd);
        info->num_fences = 1;
        return 0;
    }
    CHECK(request == DMA_BUF_IOCTL_SYNC);
    const struct dma_buf_sync *sync = arg;
    CHECK(fd < FD_TABLE);
    if (multi_bo) /* a read-only or write-only map asks for its own direction */
        CHECK((sync->flags & DMA_BUF_SYNC_RW) && !(sync->flags & ~DMA_BUF_SYNC_RW));
    else
        CHECK(sync->flags == DMA_BUF_SYNC_RW);
    if (cpu_sync_fault_errno && fd_handle[fd] == cpu_sync_fault_handle) {
        errno = cpu_sync_fault_errno;
        cpu_sync_fault_errno = 0;
        return -1;
    }
    if ((sync->flags & DMA_BUF_SYNC_WRITE) && is_reserved(fd_handle[fd]))
        reserved_write_syncs++;
    syncs++;
    return 0;
}

/* A mapping of a BO of the multi namespace is of the memfd's pages at the BO's
 * offset, so one mapping's writes are in the next (/dev/zero gives every
 * mapping fresh zeros). Otherwise the system call as it was. */
void *mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset)
{
    if (multi_bo && multi_memory >= 0)
        fd = multi_memory;
#ifdef SYS_mmap2
    return (void *)syscall(SYS_mmap2, address, length, protection, flags, fd, offset >> 12);
#else
    return (void *)syscall(SYS_mmap, address, length, protection, flags, fd, offset);
#endif
}

static void generic_limits(int fd)
{
    const struct poulsback_ws_layout storage = {32, 174763, 128, POULSBACK_IMAGE_FORMAT_ARGB8888,
                                                0,  0};
    struct poulsback_ws *ws;
    unsigned sentinel;
    struct poulsback_ws_image *out = (struct poulsback_ws_image *)&sentinel;
    CHECK(!poulsback_ws_create(fd, &ws));
    CHECK(poulsback_ws_image_create(ws, &storage, POULSBACK_WS_PLACEMENT_WB, &out) == -E2BIG);
    CHECK(poulsback_ws_image_create(ws, &storage, POULSBACK_WS_PLACEMENT_SCANOUT, &out) == -E2BIG);
    CHECK(poulsback_ws_image_import(ws, fd, &storage, &out) == -E2BIG);
    CHECK(poulsback_ws_image_create_storage(ws, POULSBACK_IMAGE_TOTAL_BYTES + 128,
                                            POULSBACK_WS_PLACEMENT_WB, &out) == -EINVAL);
    CHECK(out == (struct poulsback_ws_image *)&sentinel && !creates && !closes);
    CHECK(!poulsback_ws_destroy(ws));
}

/* The actual screen constructor keeps sampler-only depth metadata and lifetime
 * without a colour image or a native allocation. Upload/sampling makes the
 * same lazy depth planes as an attachment's first native use. */
static void depth_resources(int fd)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_Z16_UNORM};
    static const unsigned captured[] = {POULSBACK_DEPTH_CAPTURE_D24X8,
                                        POULSBACK_DEPTH_CAPTURE_D24S8, POULSBACK_DEPTH_CAPTURE_D16};
    static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_1D, PIPE_TEXTURE_2D,
                                                       PIPE_TEXTURE_RECT};
    static const unsigned sizes[] = {1, 2, 31, 32, 33, 127, 2047, 2048};
    static const unsigned binds[] = {PIPE_BIND_DEPTH_STENCIL, PIPE_BIND_SAMPLER_VIEW,
                                     PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
    const unsigned before_creates = creates, before_closes = closes;
    for (unsigned f = 0; f < sizeof(formats) / sizeof(*formats); f++)
        for (unsigned target = 0; target < sizeof(targets) / sizeof(*targets); target++) {
            /* the screen claims Z16 for 2D textures alone */
            if (formats[f] == PIPE_FORMAT_Z16_UNORM && targets[target] != PIPE_TEXTURE_2D)
                continue;
            for (unsigned size = 0; size < sizeof(sizes) / sizeof(*sizes); size++)
                for (unsigned bind = 0; bind < sizeof(binds) / sizeof(*binds); bind++) {
                    struct pipe_screen screen = {0};
                    struct poulsback_resource_domain *domain;
                    struct pipe_resource t = {
                        .target = targets[target],
                        .format = formats[f],
                        .width0 = sizes[size],
                        .height0 = targets[target] == PIPE_TEXTURE_1D ? 1 : sizes[size],
                        .depth0 = 1,
                        .array_size = 1,
                        .bind = binds[bind],
                        .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY};
                    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
                    struct pipe_resource *r = screen.resource_create(&screen, &t);
                    struct poulsback_depth_capture_description d;
                    CHECK(r && r->bind == t.bind && r->screen == &screen &&
                          !poulsback_resource_depth_capture_description(r, &d));
                    CHECK(d.width == t.width0 && d.height == t.height0 && d.format == captured[f]);
                    /* a depth-only frame renders each depth texture the screen claims to
                     * create as an attachment, up to the frame's 2048: Z24X8 and Z24S8 on 1D,
                     * 2D and rectangle, Z16 on 2D; a frame of 2049 is refused on either axis */
                    if (t.bind & PIPE_BIND_DEPTH_STENCIL) {
                        struct pipe_framebuffer_state fb = {
                            .width = t.width0,
                            .height = t.height0,
                            .zsbuf = {.texture = r, .format = formats[f]}};
                        CHECK(poulsback_surface_depth_only(&fb));
                        fb.width = 2049;
                        CHECK(!poulsback_surface_depth_only(&fb));
                        fb.width = t.width0;
                        fb.height = 2049;
                        CHECK(!poulsback_surface_depth_only(&fb));
                    }
                    CHECK(poulsback_resource_domain_destroy(domain) == -EBUSY);
                    CHECK(!live_bytes && creates == before_creates && closes == before_closes);
                    screen.resource_destroy(&screen, r);
                    CHECK(!poulsback_resource_domain_destroy(domain));
                }
        }
}

/* The words and form a draw's fragment unit gets for RESOURCE's whole chain through a view of
 * FORMAT (alpha one for an X8 view, as st asks) and a nearest or trilinear sampler. */
static void chain_draw_words(struct pipe_screen *screen, struct pipe_resource *resource,
                             enum pipe_format format, bool trilinear,
                             struct poulsback_fragment_texture *out)
{
    struct poulsback_context c = {
        .base = {.screen = screen, .sampler_view_destroy = destroy_sampler_view}};
    const struct pipe_sampler_state sampler = {
        .wrap_s = PIPE_TEX_WRAP_REPEAT,
        .wrap_t = PIPE_TEX_WRAP_REPEAT,
        .wrap_r = PIPE_TEX_WRAP_REPEAT,
        .min_img_filter = trilinear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
        .mag_img_filter = trilinear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
        .min_mip_filter = trilinear ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
        .max_lod = 1000.0f};
    const struct pipe_sampler_view description = {
        .target = PIPE_TEXTURE_2D,
        .format = format,
        .u.tex = {.last_level = resource->last_level},
        .swizzle_r = PIPE_SWIZZLE_X,
        .swizzle_g = PIPE_SWIZZLE_Y,
        .swizzle_b = PIPE_SWIZZLE_Z,
        .swizzle_a = format == PIPE_FORMAT_B8G8R8X8_UNORM || format == PIPE_FORMAT_B8G8R8X8_SRGB
                         ? PIPE_SWIZZLE_1
                         : PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_texture_capture capture = {0};
    const char *why = NULL;
    void *state = NULL;
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_view_create(c.samplers, resource, &description, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    memset(out, 0, sizeof(*out));
    CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, out, &why, &capture));
    CHECK(capture.count == 1 && !capture.shadow[0]);
    CHECK(!poulsback_context_texture_capture_release(&capture));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
}
/* GL's own texture swizzle (EXT/ARB_texture_swizzle) reaches a view as any per-component swizzle:
 * the unit's form takes the format's channel (R8 = R,0,0,1; R8G8 = R,G,0,1), zero or one per
 * component, and the border colour follows it, within [0, 1] unless the format is a float one.
 * glamor's GL_R8 alpha mask (SWIZZLE_A = RED, R = ZERO; st composes RED's base swizzle: 0,0,0,X)
 * and a swapped RG8 view (Y,X,0,1). */
static void user_swizzle_forms(struct pipe_screen *screen)
{
    const unsigned before[3] = {creates, infos, closes};
    const uint64_t before_bytes = expected_bytes;
    static const struct {
        enum pipe_format format;
        unsigned char view[4];
        uint8_t form[4];
        float border[4];
        float color[4]; /* the sampler's */
    } cases[] = {
        {PIPE_FORMAT_R8_UNORM,
         {PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_X},
         {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
          SGX535_FS_SWIZZLE_R},
         {0.0f, 0.0f, 0.0f, 0.25f},
         {0.25f, 0.5f, 0.75f, 0.125f}},
        {PIPE_FORMAT_R8G8_UNORM,
         {PIPE_SWIZZLE_Y, PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1},
         {SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ONE},
         {0.5f, 0.25f, 0.0f, 1.0f},
         {0.25f, 0.5f, 0.75f, 0.125f}},
        {PIPE_FORMAT_R8G8_UNORM,
         {PIPE_SWIZZLE_Y, PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1},
         {SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ONE},
         {0.0f, 1.0f, 0.0f, 1.0f},
         {1.5f, -0.5f, 0.75f, 0.125f}},
        {PIPE_FORMAT_R16G16B16A16_FLOAT,
         {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
         {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B, SGX535_FS_SWIZZLE_A},
         {1.5f, -0.5f, 0.75f, 0.125f},
         {1.5f, -0.5f, 0.75f, 0.125f}},
    };
    struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                         .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                         .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                         .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                         .mag_img_filter = PIPE_TEX_FILTER_NEAREST};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        memcpy(sampler.border_color.f, cases[k].color, sizeof(cases[k].color));
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = cases[k].format,
                                        .width0 = 64,
                                        .height0 = 64,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&t, &layout));
        expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
        struct pipe_resource *resource = screen->resource_create(screen, &t);
        CHECK(resource && live_bytes == expected_bytes);
        struct poulsback_context c = {
            .base = {.screen = screen, .sampler_view_destroy = destroy_sampler_view}};
        const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                      .format = cases[k].format,
                                                      .swizzle_r = cases[k].view[0],
                                                      .swizzle_g = cases[k].view[1],
                                                      .swizzle_b = cases[k].view[2],
                                                      .swizzle_a = cases[k].view[3]};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture out;
        const char *why = NULL;
        void *state = NULL;
        poulsback_resource_context_init(&c.base);
        poulsback_context_state_init(&c);
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, resource, &description, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        memset(&out, 0, sizeof(out));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &out, &why,
                                                  &capture));
        CHECK(!memcmp(out.form.swizzle, cases[k].form, sizeof(cases[k].form)));
        for (unsigned i = 0; i < 4; i++) {
            float border;
            memcpy(&border, &out.border[i], sizeof(border));
            CHECK(border == cases[k].border[i]);
        }
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
        poulsback_context_texture_units_release(&c);
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        pipe_resource_reference(&resource, NULL);
    }
    CHECK(!live_bytes);
    expected_bytes = before_bytes;
    creates = before[0], infos = before[1], closes = before[2];
}
/* EGL_KHR_partial_update's damage region: bottom-up rectangles kept as their top-down bounds,
 * clamped to the target; rectangles that cover nothing, and none, are the whole target. */
static void damage_region(struct pipe_screen *screen, const struct pipe_resource *t)
{
    const unsigned before[3] = {creates, infos, closes};
    struct pipe_resource *resource = screen->resource_create(screen, t);
    struct pipe_scissor_state d;
    const struct pipe_box two[2] = {{.x = 10, .y = 0, .width = 20, .height = 8},
                                    {.x = 100, .y = 2000, .width = 50, .height = 100}};
    const struct pipe_box empty = {.x = 3000, .y = 5, .width = 10, .height = 10};
    CHECK(resource && !poulsback_resource_damage(resource, &d));
    screen->set_damage_region(screen, resource, 2, two);
    CHECK(poulsback_resource_damage(resource, &d) && d.minx == 10 && d.maxx == 150 && d.miny == 0 &&
          d.maxy == 2048 - 0);
    screen->set_damage_region(screen, resource, 1, two);
    CHECK(poulsback_resource_damage(resource, &d) && d.minx == 10 && d.maxx == 30 &&
          d.miny == 2040 && d.maxy == 2048);
    screen->set_damage_region(screen, resource, 1, &empty);
    CHECK(!poulsback_resource_damage(resource, &d));
    screen->set_damage_region(screen, resource, 1, two);
    screen->set_damage_region(screen, resource, 0, NULL);
    CHECK(!poulsback_resource_damage(resource, &d));
    pipe_resource_reference(&resource, NULL);
    CHECK(!live_bytes);
    creates = before[0], infos = before[1], closes = before[2];
}
/* A mipmapped 2048x2048 B8G8R8X8 texture takes private storage as the B8G8R8A8 one (A8) does:
 * the same layout but the format tag, the same level views, and for a draw that samples its
 * whole chain, nearest or trilinear, the unit's words are the A8 chain's bit for bit (both
 * BOs are at one address here), the hardware format B8G8R8A8. */
static void private_x8_chain(struct pipe_screen *screen, const struct pipe_resource *a8)
{
    const unsigned before[3] = {creates, infos, closes};
    struct poulsback_fragment_texture drawn[2][2];
    struct pipe_resource t = *a8;
    t.format = PIPE_FORMAT_B8G8R8X8_UNORM;
    struct pipe_resource *resource = screen->resource_create(screen, &t);
    CHECK(resource && creates == before[0] + 1u && live_bytes == BO_BYTES);
    struct sgx535_texture_layout x8, same;
    uint64_t storage_size = 0;
    CHECK(!poulsback_resource_texture(resource, &x8) &&
          !poulsback_resource_storage_size(resource, &storage_size) && storage_size == BO_BYTES);
    CHECK(sgx535_texture_layout_init(&same, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 2048,
                                     2048, 1, 11, false) == SGX535_TEXTURE_OK);
    CHECK(x8.format == SGX535_TEXEL_B8G8R8X8_UNORM && x8.size == MIP_BYTES && x8.levels == 12);
    same.format = x8.format;
    CHECK(!memcmp(&x8, &same, sizeof(x8)));
    for (unsigned level = 0; level < 12; level++) {
        struct poulsback_resource_view v;
        CHECK(!poulsback_resource_view_get(resource, level, 0, &v) &&
              v.format == PIPE_FORMAT_B8G8R8X8_UNORM && v.offset == x8.level_offset[level] &&
              v.span == x8.level_bytes[level] && v.layout == SGX535_TEXTYPE_2D);
    }
    for (unsigned trilinear = 0; trilinear < 2; trilinear++)
        chain_draw_words(screen, resource, PIPE_FORMAT_B8G8R8X8_UNORM, trilinear,
                         &drawn[0][trilinear]);
    pipe_resource_reference(&resource, NULL);
    CHECK(!live_bytes && closes == before[2] + 1u);
    resource = screen->resource_create(screen, a8);
    CHECK(resource && live_bytes == BO_BYTES);
    for (unsigned trilinear = 0; trilinear < 2; trilinear++) {
        chain_draw_words(screen, resource, PIPE_FORMAT_B8G8R8A8_UNORM, trilinear,
                         &drawn[1][trilinear]);
        CHECK(!memcmp(drawn[0][trilinear].words, drawn[1][trilinear].words,
                      sizeof(drawn[0][trilinear].words)) &&
              !memcmp(drawn[0][trilinear].lod_words, drawn[1][trilinear].lod_words,
                      sizeof(drawn[0][trilinear].lod_words)) &&
              (drawn[0][trilinear].words[1] >> 24 & 0x1fu) == SGX535_TEXFORMAT_B8G8R8A8 &&
              (drawn[0][trilinear].words[1] >> 29) == SGX535_TEXTYPE_2D &&
              drawn[0][trilinear].words[2] == GPU_VA);
    }
    pipe_resource_reference(&resource, NULL);
    CHECK(!live_bytes);
    creates = before[0], infos = before[1], closes = before[2];
}

/* A mipmapped 2048x2048 B8G8R8A8_SRGB or B8G8R8X8_SRGB texture takes private storage as its
 * UNORM twin does: the same layout but the format tag, one BO. A draw sampling its whole chain
 * gets the UNORM A8 chain's words but word 0's GAMMA bit (27), and the forms of any
 * uncompressed sRGB chain: a U16X4 result that the texture unit filters and decodes. */
static void private_srgb_chain(struct pipe_screen *screen, const struct pipe_resource *a8)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8A8_SRGB,
                                               PIPE_FORMAT_B8G8R8X8_SRGB};
    const unsigned before[3] = {creates, infos, closes};
    struct poulsback_fragment_texture unorm[2], drawn;
    struct sgx535_texture_layout a8_layout;
    struct pipe_resource *resource = screen->resource_create(screen, a8);
    CHECK(resource && !poulsback_resource_texture(resource, &a8_layout));
    for (unsigned trilinear = 0; trilinear < 2; trilinear++)
        chain_draw_words(screen, resource, PIPE_FORMAT_B8G8R8A8_UNORM, trilinear,
                         &unorm[trilinear]);
    pipe_resource_reference(&resource, NULL);
    for (unsigned f = 0; f < 2; f++) {
        struct pipe_resource t = *a8;
        struct sgx535_texture_layout srgb;
        uint64_t storage_size = 0;
        t.format = formats[f];
        const unsigned created = creates;
        resource = screen->resource_create(screen, &t);
        CHECK(resource && creates == created + 1u && live_bytes == BO_BYTES);
        CHECK(!poulsback_resource_texture(resource, &srgb) &&
              !poulsback_resource_storage_size(resource, &storage_size) &&
              storage_size == BO_BYTES && srgb.format == poulsback_texture_texel(formats[f]) &&
              srgb.size == MIP_BYTES && srgb.levels == 12);
        srgb.format = a8_layout.format;
        CHECK(!memcmp(&srgb, &a8_layout, sizeof(srgb)));
        for (unsigned trilinear = 0; trilinear < 2; trilinear++) {
            chain_draw_words(screen, resource, formats[f], trilinear, &drawn);
            CHECK(drawn.words[0] == (unorm[trilinear].words[0] | UINT32_C(1) << 27) &&
                  !(unorm[trilinear].words[0] >> 27 & 1u) &&
                  drawn.words[1] == unorm[trilinear].words[1] &&
                  drawn.words[2] == unorm[trilinear].words[2] && drawn.words[2] == GPU_VA &&
                  drawn.form.result == SGX535_FS_RESULT_U16X4 &&
                  drawn.form.storage == SGX535_FS_RESULT_U8X4 &&
                  drawn.form.decode == SGX535_FS_DECODE_NONE && !drawn.form.lod_select);
        }
        pipe_resource_reference(&resource, NULL);
        CHECK(!live_bytes);
    }
    creates = before[0], infos = before[1], closes = before[2];
}

/* A mipmapped B8G8R8X8 texture of a side that is not a power of two whose chain passes the
 * shared-image bound takes private storage too, and a draw that needs its POT shadow gets
 * the 2048 x 2048 chain of the X8 texel: 22,369,664 bytes in a BO of its own, beside the
 * resource's. So does its sRGB twin. */
static void private_npot_x8(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                    .width0 = 2047,
                                    .height0 = 2047,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .last_level = 10,
                                    .bind = PIPE_BIND_SAMPLER_VIEW};
    multi_memory = memfd_create("poulsback-npot-x8", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 128 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &t);
    struct sgx535_texture_layout layout, shadow;
    struct poulsback_ws_image *image = NULL;
    uint64_t bytes = 0, gen = 0;
    CHECK(r && multi_live == 1 && !poulsback_resource_texture(r, &layout) &&
          !poulsback_resource_storage_size(r, &bytes));
    CHECK(layout.format == SGX535_TEXEL_B8G8R8X8_UNORM && layout.type == SGX535_TEXTYPE_STRIDE &&
          layout.levels == 11 && layout.size > POULSBACK_IMAGE_MAX_BYTES && bytes >= layout.size);
    CHECK(!poulsback_resource_pot_acquire(r, &shadow, &gen, &image) && image && gen);
    CHECK(multi_live == 2 && shadow.format == SGX535_TEXEL_B8G8R8X8_UNORM &&
          shadow.hw_format == SGX535_TEXFORMAT_B8G8R8A8 && shadow.width == 2048 &&
          shadow.height == 2048 && shadow.levels == 12 && shadow.size == MIP_BYTES);
    CHECK(!poulsback_ws_image_unref(image));
    pipe_resource_reference(&r, NULL);
    /* its sRGB twin is private as well and takes the same shadow */
    struct pipe_resource srgb = t;
    srgb.format = PIPE_FORMAT_B8G8R8X8_SRGB;
    r = screen.resource_create(&screen, &srgb);
    image = NULL;
    CHECK(r && multi_live == 1 && !poulsback_resource_texture(r, &shadow) &&
          shadow.format == layout.format && shadow.type == SGX535_TEXTYPE_STRIDE &&
          shadow.size == layout.size);
    CHECK(!poulsback_resource_pot_acquire(r, &shadow, &gen, &image) && image && multi_live == 2 &&
          shadow.format == SGX535_TEXEL_B8G8R8X8_UNORM && shadow.size == MIP_BYTES);
    CHECK(!poulsback_ws_image_unref(image));
    pipe_resource_reference(&r, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live);
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

static void offsets(struct pipe_resource *resource)
{
    static const uint32_t starts[] = {0,        16777216, 20971520, 22020096, 22282240, 22347776,
                                      22364160, 22368256, 22369280, 22369536, 22369600, 22369616};
    struct sgx535_texture_layout layout;
    uint32_t generic = UINT32_MAX;
    CHECK(!poulsback_resource_texture(resource, &layout));
    CHECK(layout.levels == 12 && layout.type == SGX535_TEXTYPE_2D && layout.size == MIP_BYTES);
    CHECK(!poulsback_texture_storage_bytes(&layout, &generic) && generic == UINT32_MAX);
    for (unsigned level = 0; level < 12; level++) {
        CHECK(layout.level_bytes[level] == (UINT32_C(16777216) >> (2 * level)));
        CHECK(sgx535_texture_offset(&layout, 0, 0, level) == starts[level]);
        struct poulsback_resource_view view;
        CHECK(!poulsback_resource_view_get(resource, level, 0, &view));
        CHECK(view.width == 2048u >> level && view.height == view.width && !view.pitch &&
              view.offset == starts[level] && view.span == layout.level_bytes[level] &&
              view.format == PIPE_FORMAT_B8G8R8A8_UNORM && view.layout == SGX535_TEXTYPE_2D &&
              view.planes == 1 && view.plane_bytes == layout.plane_bytes);
    }
    struct poulsback_resource_view rejected, sentinel;
    memset(&rejected, 0xa5, sizeof(rejected));
    sentinel = rejected;
    CHECK(poulsback_resource_view_get(resource, 12, 0, &rejected) == -EINVAL &&
          !memcmp(&rejected, &sentinel, sizeof(rejected)));
    CHECK(poulsback_resource_view_get(resource, 0, 1, &rejected) == -EINVAL &&
          !memcmp(&rejected, &sentinel, sizeof(rejected)));
    uint64_t storage_size = 0;
    CHECK(!poulsback_resource_storage_size(resource, &storage_size) && storage_size == BO_BYTES);
    const struct sgx535_texture_sampler sampler = {0};
    const struct sgx535_texture_view view = {.first_level = 11, .last_level = 11};
    uint32_t words[3];
    CHECK(sgx535_texture_words(&layout, &sampler, &view, GPU_VA, words) == SGX535_TEXTURE_OK);
    CHECK(words[2] == UINT32_C(0xd1556550) && words[2] - GPU_VA + 4 <= BO_BYTES);
}

/* The samplers a padded cube meets and what each takes (sgx535_fs_padded), on form 3, one level,
 * and form 4, four: a form, or a refusal by the cube's name where USE would have to apply a
 * mipmap filter, a LOD bias or a minimum LOD, or mix filters over a stored chain. */
static const struct padded_sampler {
    unsigned form, min, mag, mip;
    float bias, min_lod, max_lod;
    unsigned want, levels; /* enum sgx535_fs_padded of the form taken, 0: refused */
    const char *text;      /* the refusal's text, "padded cube" when null */
} padded_samplers[] = {
#define N PIPE_TEX_FILTER_NEAREST
#define L PIPE_TEX_FILTER_LINEAR
#define NONE PIPE_TEX_MIPFILTER_NONE
#define NEAR PIPE_TEX_MIPFILTER_NEAREST
#define LIN PIPE_TEX_MIPFILTER_LINEAR
    {3, N, L, NONE, 0, 0, 15, SGX535_FS_PADDED_FILTER, 1},
    {3, L, N, NONE, 0, 0, 15, SGX535_FS_PADDED_FILTER, 1},
    {3, L, L, NONE, 0, 0, 15, SGX535_FS_PADDED_REMAP, 1},
    {3, N, N, LIN, 0, 0, 15, SGX535_FS_PADDED_REMAP, 1},
    {3, N, L, NEAR, 0, 0, 15, 0, 0},
    {3, N, L, NONE, 0.5f, 0, 15, 0, 0},
    /* clamps that leave one of the filters */
    {3, N, L, NONE, 0, 0.5f, 15, SGX535_FS_PADDED_REMAP, 1},
    {3, N, L, NONE, 0, 0, 0, SGX535_FS_PADDED_REMAP, 1},
    {4, N, N, NEAR, 0, 0, 15, SGX535_FS_PADDED_CHAIN, 4},
    {4, N, N, NEAR, 0, 0, 1.5f, SGX535_FS_PADDED_CHAIN, 2},
    {4, N, N, NONE, 0, 0, 15, SGX535_FS_PADDED_REMAP, 1},
    {4, N, N, NEAR, 0, 0, 0.5f, SGX535_FS_PADDED_REMAP, 1},
    {4, N, L, NEAR, 0, 0, 15, 0, 0},
    {4, N, L, NONE, 0, 0, 15, 0, 0, "and no mipmap filter"},
    {4, L, L, NEAR, 0, 0, 15, 0, 0},
    {4, N, N, LIN, 0, 0, 15, 0, 0},
    {4, N, N, NEAR, 0.5f, 0, 15, 0, 0},
    {4, N, N, NEAR, 0, 0.5f, 15, 0, 0},
#undef N
#undef L
#undef NONE
#undef NEAR
#undef LIN
};

/* Typed view metadata preserves the existing cube/plane/3D distinction. Forms 3 (one level) and 4
 * (four), cubes of a side not a power of two, are stored padded: a face's view names its logical
 * size and its stored level's (level_width, the target's line), and a read of one maps its
 * coordinates into the logical texels in USE (sgx535_fs_padded), by the sampler's filters: one
 * form each, or a named refusal. */
static void view_forms(int fd)
{
    for (unsigned form = 0; form < 5; form++) {
        const bool cube = form == 0 || form >= 3, padded = form >= 3;
        struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
        struct poulsback_resource_domain *domain;
        struct pipe_resource t = {.target = cube        ? PIPE_TEXTURE_CUBE
                                            : form == 2 ? PIPE_TEXTURE_3D
                                                        : PIPE_TEXTURE_2D,
                                  .format = form == 1 ? PIPE_FORMAT_R16G16B16A16_FLOAT
                                                      : PIPE_FORMAT_B8G8R8A8_UNORM,
                                  .width0 = form == 2 ? 16
                                            : padded  ? 15
                                                      : 32,
                                  .height0 = form == 0   ? 32
                                             : form == 1 ? 16
                                             : padded    ? 15
                                                         : 8,
                                  .depth0 = form == 2 ? 4 : 1,
                                  .array_size = cube ? 6 : 1,
                                  .last_level = form == 4   ? 3
                                                : form == 0 ? 5
                                                            : 0,
                                  .bind = PIPE_BIND_SAMPLER_VIEW};
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&t, &layout));
        expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create(&screen, &t);
        CHECK(r && live_bytes == expected_bytes);
        struct poulsback_resource_view view, sentinel;
        memset(&view, 0xa5, sizeof(view));
        sentinel = view;
        if (form == 2) {
            CHECK(poulsback_resource_view_get(r, 0, 0, &view) == -EOPNOTSUPP &&
                  !memcmp(&view, &sentinel, sizeof(view)));
            struct sgx535_texture_layout unchanged;
            CHECK(!poulsback_resource_texture(r, &unchanged) &&
                  unchanged.target == SGX535_TEXTURE_3D && unchanged.depth == 4);
        } else if (padded) {
            CHECK(!poulsback_resource_view_get(r, 0, 1, &view));
            CHECK(view.width == 15 && view.height == 15 && view.level_width == 16 &&
                  view.level_height == 16 && view.offset == layout.face_bytes &&
                  view.span == layout.level_bytes[0] && view.layout == layout.type);
            struct sgx535_texture_layout unchanged;
            CHECK(!poulsback_resource_texture(r, &unchanged) &&
                  unchanged.target == SGX535_TEXTURE_CUBE && unchanged.width == 16 &&
                  unchanged.logical_width == 15);
        } else {
            CHECK(!poulsback_resource_view_get(r, 0, form == 0 ? 5 : 0, &view));
            CHECK(view.width == t.width0 && view.height == t.height0 && view.format == t.format &&
                  view.span == layout.level_bytes[0] && view.planes == layout.planes &&
                  view.plane_bytes == layout.plane_bytes && view.layout == layout.type);
            if (form == 0) {
                CHECK(view.offset == 5u * layout.face_bytes);
                view = sentinel;
                CHECK(poulsback_resource_view_get(r, 0, 6, &view) == -EINVAL &&
                      !memcmp(&view, &sentinel, sizeof(view)));
            } else
                CHECK(view.planes == 2 && !view.offset && view.span <= view.plane_bytes);
        }
        if (cube) {
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            struct pipe_sampler_view *view = NULL;
            const struct pipe_sampler_view descriptor = {
                .target = PIPE_TEXTURE_CUBE,
                .format = r->format,
                .swizzle_r = PIPE_SWIZZLE_X,
                .swizzle_g = PIPE_SWIZZLE_Y,
                .swizzle_b = PIPE_SWIZZLE_Z,
                .swizzle_a = PIPE_SWIZZLE_W,
                .u.tex = {.last_level = t.last_level, .last_layer = 5}};
            const struct pipe_sampler_state sampler = {
                .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                .min_mip_filter = form == 4 ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_NONE,
                .max_lod = 15.0f};
            void *state = NULL;
            CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
            CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
            CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
            struct poulsback_texture_capture capture = {0};
            struct poulsback_fragment_texture sample = {0};
            const char *why = NULL;
            CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                      &capture));
            CHECK((sample.words[1] >> 29) == SGX535_TEXTYPE_CEM && !sample.form.wrap[0] &&
                  !sample.form.wrap[1] && !sample.form.wrap[2]);
            if (padded) {
                /* a padded cube's USE form and the level sizes it reads: the words are the
                 * stored 16 cube's (log2 of its sides), the constants the logical sizes and 2 / the stored sizes */
                const unsigned levels = form == 4 ? 4u : 1u;
                CHECK(sample.form.padded_cube ==
                          (form == 4 ? SGX535_FS_PADDED_CHAIN : SGX535_FS_PADDED_REMAP) &&
                      sample.form.padded_levels == levels &&
                      (sample.words[1] & 0xfffffu) == (4u << 16 | 4u));
                for (unsigned l = 0; l < levels; l++) {
                    const float size = (float)(15u >> l), two_over = 2.0f / (float)(16u >> l);
                    CHECK(!memcmp(&sample.cube_scale[l][0], &size, 4) &&
                          !memcmp(&sample.cube_scale[l][1], &two_over, 4));
                }
            } else
                CHECK(!sample.form.padded_cube);
            CHECK(!poulsback_context_texture_capture_release(&capture));
            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
            CHECK(!poulsback_sampler_state_delete(c.samplers, state));
            /* A power-of-two cube's chain under NEAREST_MIPMAP_NEAREST: USE computes the LOD from
             * the direction's gradient (the unit's own is a level off in a 2x2 quad whose pixels
             * lie on more than one face, piglit fbo-cubemap and tex-miplevel-selection cube's
             * fetch-4 quads); the sampler's bias (k = 2) stays in the words, in eighths, and the
             * LOD words' clamps, for a bias in the shader and a MIN_LOD between a half and 1, are
             * less by it. A linear mipmap filter, and a one-level view of the chain (k = 5), keep
             * the unit's read. A bias past the limit, either way (k = 3 and 4), is the limit in the
             * words and the clamps, but the sampler's own in the LOD words: a shader's bias may
             * take the excess back. */
            for (unsigned k = 0; form == 0 && k < 6; k++) {
                static const float biases[6] = {[2] = 0.45f, [3] = 5.0f, [4] = -5.0f},
                                   held[6] = {[2] = 0.5f, [3] = 3.875f, [4] = -3.875f};
                struct pipe_sampler_state other = sampler;
                other.min_mip_filter =
                    k == 1 ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST;
                other.lod_bias = biases[k];
                other.min_lod = k == 2 ? 0.75f : 0.0f;
                if (k == 5) {
                    struct pipe_sampler_view *one = NULL;
                    struct pipe_sampler_view level0 = descriptor;
                    level0.u.tex.last_level = 0;
                    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1,
                                                        NULL));
                    CHECK(!poulsback_sampler_view_create(c.samplers, r, &level0, &one));
                    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                        &one));
                    pipe_sampler_view_reference(&view, NULL);
                    view = one;
                }
                state = NULL;
                CHECK(!poulsback_sampler_state_create(c.samplers, &other, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                memset(&sample, 0, sizeof(sample));
                capture = (struct poulsback_texture_capture){0};
                CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample,
                                                          &why, &capture));
                const float lod[4] = {biases[k], other.min_lod - held[k], 15.0f - held[k], 3.875f};
                CHECK(k == 1 || k == 5
                          ? !sample.form.padded_cube
                          : sample.form.padded_cube == SGX535_FS_PADDED_POT_CHAIN &&
                                !sample.form.padded_levels && sample.form.padded_min == (k == 2) &&
                                (sample.words[0] >> 21 & 63u) == 31u + (int)(8.0f * held[k]) &&
                                !memcmp(sample.lod, lod, sizeof(lod)));
                /* log2 of half the 32 texels of a side */
                uint32_t half_size = 0;
                CHECK(poulsback_fragment_texture_constant(&sample, 1, SGX535_FS_CONSTANT_TEXSIZE, 3,
                                                          &half_size) &&
                      half_size == 0x40800000u);
                CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
            }
            /* A power-of-two cube from a level above 0 (a base level; k == 3 MIN_LOD's whole part)
             * under nearest filters: words of the chain from level 0 (the unit steps faces by the
             * chain its words name, HW-TEX-001) under NEAREST_MIPMAP_NEAREST, no
             * bias (DOUTT0 26:21 31) and MIPMAPCLAMP 6, and USE's level from the first (POT_BASE)
             * with GL's bias and LOD clamp in the LOD words; without a mipmap filter (k == 4) its
             * levels end at the first. Under linear filters (k == 5) the words name them; where
             * minification and magnification differ and MIN_LOD leaves both (k == 9) the read is
             * refused. A view
             * of level 0 alone under MIN_LOD 2 (k == 6) keeps its own words (piglit
             * tex-miplevel-selection cube, maxlevel 0), and so does the chain from level 0 under
             * MIN_LOD 2 without a mipmap filter (k == 7) or under MAX_LOD 0.5 (k == 8, an
             * inverted range): GL reads level 0 and the unit's words rebase to it. */
            for (unsigned k = 0; form == 0 && k < 10; k++) {
                static const unsigned firsts[10] = {1, 2, 5, 0, 3, 2, 0, 0, 0, 1};
                struct pipe_sampler_state other = sampler;
                struct pipe_sampler_view based = descriptor, *one = NULL;
                based.u.tex.first_level = firsts[k];
                if (k == 6)
                    based.u.tex.last_level = 0;
                other.min_mip_filter = k == 4 || k == 7 ? PIPE_TEX_MIPFILTER_NONE
                                       : k == 5         ? PIPE_TEX_MIPFILTER_LINEAR
                                                        : PIPE_TEX_MIPFILTER_NEAREST;
                if (k == 5)
                    other.min_img_filter = other.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
                if (k == 9)
                    other.min_img_filter = PIPE_TEX_FILTER_LINEAR;
                other.lod_bias = 0.5f,
                other.min_lod = k == 9             ? 0.0f
                                : k >= 6 || k == 3 ? 2.0f
                                                   : 0.25f,
                other.max_lod = k == 8 ? 0.5f : 4.5f;
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &based, &one));
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &one));
                state = NULL;
                CHECK(!poulsback_sampler_state_create(c.samplers, &other, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                memset(&sample, 0, sizeof(sample));
                capture = (struct poulsback_texture_capture){0};
                const int rc = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                  &sample, &why, &capture);
                if (k == 9) {
                    CHECK(rc == -EOPNOTSUPP && !capture.count);
                } else if (k >= 6) {
                    CHECK(!rc && capture.count == 1 && !sample.form.padded_cube);
                    CHECK(!poulsback_context_texture_capture_release(&capture));
                } else {
                    const float lod[4] = {0.5f, other.min_lod, 4.5f, 3.875f};
                    const unsigned levels = k == 4 ? firsts[k] + 1u : 6u;
                    CHECK(!rc && sample.form.padded_cube == SGX535_FS_PADDED_POT_BASE &&
                          sample.form.padded_levels == levels &&
                          sample.form.padded_first == firsts[k] &&
                          (sample.words[0] >> 17 & 15u) == 6u &&
                          (sample.words[0] >> 21 & 63u) == 31u &&
                          (sample.words[0] >> 9 & 1u) == (k == 5) &&
                          (sample.words[1] & 0xffffu) == 5u &&
                          (sample.words[1] >> 16 & 15u) == 5u &&
                          !memcmp(sample.lod, lod, sizeof(lod)));
                    /* the size that gradients of the program's own are measured in is the first
                     * level's, from which their LOD counts; USE's own lambda has level 0's */
                    const float first_size = (float)(32u >> firsts[k]), half = 4.0f;
                    for (unsigned axis = 0; axis < 4; axis++) {
                        uint32_t word;
                        CHECK(axis == 2 ||
                              (poulsback_fragment_texture_constant(
                                   &sample, 1, SGX535_FS_CONSTANT_TEXSIZE, axis, &word) &&
                               !memcmp(&word, axis == 3 ? &half : &first_size, 4)));
                    }
                    for (unsigned l = 0; l < levels; l++) {
                        const float size = (float)(32u >> l), two_over = 2.0f / (float)(32u >> l);
                        CHECK(!memcmp(&sample.cube_scale[l][0], &size, 4) &&
                              !memcmp(&sample.cube_scale[l][1], &two_over, 4));
                    }
                    CHECK(!poulsback_context_texture_capture_release(&capture));
                }
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&one, NULL);
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
            }
            for (unsigned k = 0; padded && k < sizeof(padded_samplers) / sizeof(padded_samplers[0]);
                 k++) {
                const struct padded_sampler *v = &padded_samplers[k];
                struct pipe_sampler_state other = sampler;
                if (v->form != form)
                    continue;
                other.min_img_filter = v->min, other.mag_img_filter = v->mag;
                other.min_mip_filter = v->mip, other.lod_bias = v->bias;
                other.min_lod = v->min_lod, other.max_lod = v->max_lod;
                state = NULL;
                CHECK(!poulsback_sampler_state_create(c.samplers, &other, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                memset(&sample, 0, sizeof(sample));
                why = NULL;
                capture = (struct poulsback_texture_capture){0};
                const int e = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                 &sample, &why, &capture);
                CHECK(e == (v->want ? 0 : -EOPNOTSUPP));
                CHECK(v->want ? sample.form.padded_cube == v->want &&
                                    sample.form.padded_levels == v->levels
                              : why && strstr(why, v->text ? v->text : "padded cube"));
                CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
            }
            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
            pipe_sampler_view_reference(&view, NULL);
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
        }
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
}

static void destroy_sampler_view(struct pipe_context *p, struct pipe_sampler_view *view)
{
    CHECK(!poulsback_sampler_view_destroy(p, view));
}

static unsigned depth_filter_capture(struct poulsback_context *c, struct pipe_resource *r,
                                     unsigned ws, unsigned wt)
{
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP,
                                     PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    static const unsigned forms[] = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED,
                                     SGX535_FS_WRAP_HW, SGX535_FS_WRAP_CLAMP,
                                     SGX535_FS_WRAP_BORDER};
    uint32_t nearest_words[3] = {0};
    unsigned captured = 0;
    /* each filter pair uncompared, then compared (shadow2D); two different filters are a chain's of
     * one level, whose LOD chooses (fs_emit.c chain_levels_texture) */
    for (unsigned v = 0; v < 8u; v++) {
        const unsigned min_linear = v & 1u, mag_linear = v >> 1 & 1u, compared = v >> 2;
        const bool linear = min_linear || mag_linear, mixed = min_linear != mag_linear;
        struct pipe_sampler_state sampler = {
            .wrap_s = wraps[ws],
            .wrap_t = wraps[wt],
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = min_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .compare_mode = compared ? PIPE_TEX_COMPARE_R_TO_TEXTURE : PIPE_TEX_COMPARE_NONE,
            .compare_func = PIPE_FUNC_LEQUAL,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
            .max_lod = 15.0f,
            /* a normalized depth's border ends at 1 */
            .border_color.f = {compared ? 1.25f : .25f, .5f, .75f, 1}};
        const uint32_t border = compared ? 0x3f800000u : 0x3e800000u;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture sample = {0};
        const unsigned refs = r->reference.count;
        const char *why = NULL;
        captured++;
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(cap.count == 1 && cap.resource[0] == r && cap.depth[0] && !cap.image[0] &&
              r->reference.count == refs + 1 && sample.handle == HANDLE &&
              sample.form.result == SGX535_FS_RESULT_D24S8 && sample.form.linear == linear &&
              sample.form.compare == (compared ? PIPE_FUNC_LEQUAL + 1u : 0u) &&
              sample.width == r->width0 && sample.height == r->height0);
        CHECK(sample.form.depth_levels == mixed);
        if (mixed) {
            const float size[2] = {(float)r->width0, (float)r->height0},
                        lod[4] = {0.0f, 0.0f, 15.0f, c->base.screen->caps.max_texture_lod_bias};
            CHECK(sample.form.depth_min_linear == min_linear &&
                  sample.form.depth_mag_linear == mag_linear && sample.form.depth_mip == 1u &&
                  !memcmp(sample.level_words[0][0], sample.words, sizeof(sample.words)) &&
                  !memcmp(sample.level_size[0], size, sizeof(size)) &&
                  !memcmp(sample.lod, lod, sizeof(lod)));
        }
        CHECK(sample.form.wrap[0] == (ws == 3 && !linear ? 0u : forms[ws]) &&
              sample.form.wrap[1] == (wt == 3 && !linear ? 0u : forms[wt]) && !sample.form.wrap[2]);
        CHECK(sample.form.swizzle[0] == SGX535_FS_SWIZZLE_R &&
              sample.form.swizzle[1] == SGX535_FS_SWIZZLE_R &&
              sample.form.swizzle[2] == SGX535_FS_SWIZZLE_R &&
              sample.form.swizzle[3] == SGX535_FS_SWIZZLE_ONE);
        CHECK(!memcmp(sample.border, (uint32_t[4]){border, border, border, 0x3f800000u},
                      sizeof(sample.border)));
        if (linear)
            CHECK(!memcmp(sample.words, nearest_words, sizeof(nearest_words)));
        else
            memcpy(nearest_words, sample.words, sizeof(nearest_words));
        CHECK(!poulsback_context_texture_capture_release(&cap) && r->reference.count == refs);
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c->samplers, state));
    }
    return captured;
}

static void depth_filter_views(int fd)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_Z16_UNORM};
    static const unsigned sizes[][2] = {{1, 1},   {2, 3},    {31, 17},    {32, 33},
                                        {33, 32}, {127, 65}, {2048, 2048}};
    const unsigned before_syncs = syncs, before_primes = primes;
    unsigned resources = 0, captures = 0;
    depth_sampling = true;
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned target = 0; target < 3; target++) {
            /* 0 is the 2D texture, the only one the screen claims for Z16 */
            if (formats[f] == PIPE_FORMAT_Z16_UNORM && target)
                continue;
            for (unsigned shape = 0; shape < ARRAY_SIZE(sizes); shape++) {
                struct pipe_screen screen = {0};
                struct poulsback_resource_domain *domain;
                struct pipe_resource description = {.target = target == 1   ? PIPE_TEXTURE_RECT
                                                              : target == 2 ? PIPE_TEXTURE_1D
                                                                            : PIPE_TEXTURE_2D,
                                                    .format = formats[f],
                                                    .width0 = sizes[shape][0],
                                                    .height0 = target == 2 ? 1 : sizes[shape][1],
                                                    .depth0 = 1,
                                                    .array_size = 1,
                                                    .bind = PIPE_BIND_SAMPLER_VIEW};
                expected_bytes =
                    poulsback_frame_depth_bytes(description.width0, description.height0);
                CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
                struct pipe_resource *r = screen.resource_create(&screen, &description);
                unsigned allocated = creates;
                CHECK(r && !live_bytes);
                struct poulsback_context c = {
                    .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
                engine_alloc = true;
                CHECK(!poulsback_resource_render_create(&screen, &c.render));
                engine_alloc = false;
                CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
                const struct pipe_sampler_view d = {.target = r->target,
                                                    .format = r->format,
                                                    .swizzle_r = PIPE_SWIZZLE_X,
                                                    .swizzle_g = PIPE_SWIZZLE_X,
                                                    .swizzle_b = PIPE_SWIZZLE_X,
                                                    .swizzle_a = PIPE_SWIZZLE_1};
                struct pipe_sampler_view *view = NULL;
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
                if (!shape) {
                    /* A refused depth BO_CREATE created no handle: the acquire
                     * returns the refusal, nothing is held, and the depth is
                     * created by the next acquire (the captures below). */
                    struct poulsback_ws_depth *depth = NULL;
                    no_space = true;
                    CHECK(poulsback_resource_depth_acquire(r, c.render, &depth) == -ENOSPC &&
                          !depth);
                    no_space = false;
                    CHECK(creates == ++allocated && !live_bytes &&
                          !poulsback_ws_render_error(c.render));
                }
                for (unsigned s = 0; s < 5; s++)
                    for (unsigned t = 0; t < 5; t++)
                        captures += depth_filter_capture(&c, r, s, t);
                CHECK(creates == allocated + 1 && live_bytes == expected_bytes);
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
                poulsback_context_texture_units_release(&c);
                CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                      !poulsback_sampler_bank_destroy(c.samplers));
                CHECK(!poulsback_ws_render_destroy(c.render) && !indices_live && !context_live &&
                      !engine_live);
                CHECK(r->reference.count == 1 && live_bytes == expected_bytes);
                screen.resource_destroy(&screen, r);
                CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
                resources++;
            }
        }
    depth_sampling = false;
    CHECK(syncs == before_syncs && primes == before_primes && sync_objects == sync_destroys);
    printf("Depth filtering: %u resources, %u captures; no depth CPU access or submits\n",
           resources, captures);
}

/* A window's depth attachment over 2048 (an extended desktop's): created as metadata only, no
 * planes and no BO; acquiring its planes is refused, nothing allocated. */
static void wide_depth(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                        .width0 = 2944,
                                        .height0 = 1080,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_DEPTH_STENCIL};
    depth_sampling = true; /* the render's index BO as for depth_filter_views */
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    const unsigned before = creates;
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r && creates == before && !live_bytes);
    struct poulsback_context c = {.base = {.screen = &screen}};
    engine_alloc = true;
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    struct poulsback_ws_depth *depth = NULL;
    CHECK(poulsback_resource_depth_acquire(r, c.render, &depth) == -EOPNOTSUPP && !depth &&
          creates == before && !live_bytes && !poulsback_ws_render_error(c.render));
    CHECK(!poulsback_ws_render_destroy(c.render) && !indices_live && !context_live && !engine_live);
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    depth_sampling = false;
    printf("Wide window depth: metadata only, its planes refused\n");
}

/* A form with levels of any kind is copied with them. */
static void texture_bytes(void)
{
    struct poulsback_fragment_texture t = {0};
    uint8_t *const counts[] = {&t.form.stride_levels, &t.form.volume_levels, &t.form.depth_levels,
                               &t.form.padded_levels};
    CHECK(poulsback_fragment_texture_bytes(&t) ==
          offsetof(struct poulsback_fragment_texture, level_words));
    for (unsigned k = 0; k < ARRAY_SIZE(counts); k++) {
        *counts[k] = 1;
        CHECK(poulsback_fragment_texture_bytes(&t) == sizeof(t));
        *counts[k] = 0;
    }
}

/* A sampler's LOD bias (the texture's plus the unit's, which Mesa quantizes
 * but never clamps) reaches the word clamped to +-the screen's cap; the cap is
 * the screen's published one (test_loader.c ties it to the word's field). */
static void lod_bias_clamp(int fd)
{
    static const float bias[] = {5.0f, -5.0f, 3.875f, -3.875f, 0.0f};
    static const unsigned field[] = {62, 0, 62, 0, 31};
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = 32,
                                        .height0 = 32,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .last_level = 2,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    uint32_t bytes;
    CHECK(poulsback_texture_layout(&description, &layout) &&
          poulsback_texture_storage_bytes(&layout, &bytes));
    expected_bytes = (bytes + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned k = 0; k < ARRAY_SIZE(bias); k++) {
        const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
                                                   .max_lod = 8,
                                                   .lod_bias = bias[k]};
        const struct pipe_sampler_view d = {.target = PIPE_TEXTURE_2D,
                                            .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                            .u.tex = {.last_level = 2},
                                            .swizzle_r = PIPE_SWIZZLE_X,
                                            .swizzle_g = PIPE_SWIZZLE_Y,
                                            .swizzle_b = PIPE_SWIZZLE_Z,
                                            .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK((sample.words[0] >> 21 & 63u) == field[k]);
        CHECK(!poulsback_context_texture_capture_release(&capture));
        /* the unit's kept words, into memory with other contents: a form without levels of its own
         * is written up to them, and no further */
        struct poulsback_fragment_texture again;
        const size_t bytes_of = poulsback_fragment_texture_bytes(&sample);
        memset(&again, 0xa5, sizeof(again));
        capture = (struct poulsback_texture_capture){0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &again, &why,
                                                  &capture));
        CHECK(bytes_of == offsetof(struct poulsback_fragment_texture, level_words) &&
              !memcmp(&again, &sample, bytes_of) && again.level_words[0][0][0] == 0xa5a5a5a5u);
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
}

/* Fractional clamp keeps the ordinary descriptor and additionally supplies
 * the complete view without MIN rebasing or MAX truncation. */
static void color_lod_views_of(int fd, enum pipe_format format)
{
    static const struct {
        float min, max, bias;
        unsigned first;
        uint8_t form;
        bool nearest; /* the mip filter */
    } cases[] = {
        {.5f, 1000, 0, 0, 1},
        {1.5f, 1000, 0, 0, 1},
        {-1000, .5f, 0, 0, 1},
        {.5f, 1000, 0, 1, 1},
        {0, 1000, 0, 0, 0},
        {1, 1000, 0, 0, 0},
        {.5f, 1000, .25f, 0, 2},
        {-1000, 1, 0, 0, 0},
        {.5f, 1000, 0, 0, 0},
        {NAN, .5f, 0, 0, 0},
        {.5f, INFINITY, 0, 0, 0},
        /* GL's nearest level above MIN_LOD's whole part: the words start there, but where an
         * explicit LOD's bias has none */
        {.75f, 1000, 0, 0, 0, true},
        {.75f, 1000, -3, 0, 2, true},
        {.5f, 1000, 0, 0, 0, true},
        {-1000, .75f, 0, 0, 0, true},
    };
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    struct pipe_resource d = {.target = PIPE_TEXTURE_2D,
                              .format = format,
                              .width0 = 32,
                              .height0 = 32,
                              .depth0 = 1,
                              .array_size = 1,
                              .last_level = 2,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    uint32_t bytes;
    CHECK(poulsback_texture_layout(&d, &layout) &&
          poulsback_texture_storage_bytes(&layout, &bytes));
    expected_bytes = (bytes + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &d);
    CHECK(r);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned k = 0; k < ARRAY_SIZE(cases); k++) {
        const struct pipe_sampler_state sampler = {
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = k == 8 ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
            .mag_img_filter = k == 8 ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter =
                cases[k].nearest ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = cases[k].min,
            .max_lod = cases[k].max,
            .lod_bias = cases[k].bias};
        const struct pipe_sampler_view dview = {
            .target = PIPE_TEXTURE_2D,
            .format = format,
            .u.tex = {.first_level = cases[k].first, .last_level = 2},
            .swizzle_r = PIPE_SWIZZLE_X,
            .swizzle_g = PIPE_SWIZZLE_Y,
            .swizzle_b = PIPE_SWIZZLE_Z,
            .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &dview, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK(capture.count == 1 && sample.form.fractional_lod_clamp == cases[k].form);
        /* the whole levels that MIN_LOD moved the words by, which an explicit LOD needs */
        CHECK(sample.lod_rebase ==
              (cases[k].min >= 1.0f || (cases[k].min == .75f && !cases[k].form) ? 1u : 0u));
        if (cases[k].form) {
            CHECK(sample.lod_words[2] == GPU_VA + layout.level_offset[cases[k].first]);
            CHECK((sample.lod_words[0] >> 9 & 1u) == !cases[k].nearest);
            CHECK((sample.lod_words[0] >> 21 & 63u) == 31u);
            CHECK(!memcmp(&sample.lod[1], &cases[k].min, sizeof(float)) &&
                  !memcmp(&sample.lod[2], &cases[k].max, sizeof(float)));
            if (k == 1)
                CHECK(sample.words[2] == GPU_VA + layout.level_offset[1]);
            if (k == 2)
                CHECK((sample.words[0] >> 17 & 15u) == 0u &&
                      (sample.lod_words[0] >> 17 & 15u) != 0u);
        }
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
}
static void color_lod_views(int fd)
{
    /* every one-plane format, whatever its texel */
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B5G6R5_UNORM, PIPE_FORMAT_L8_UNORM,
        PIPE_FORMAT_L8A8_UNORM,     PIPE_FORMAT_DXT1_RGB,     PIPE_FORMAT_B8G8R8A8_SRGB,
    };
    for (unsigned k = 0; k < ARRAY_SIZE(formats); k++)
        color_lod_views_of(fd, formats[k]);
}

/* Kept words answer only for the same key: with one part of a texture's entry changed, and false
 * words in it, the words are made anew; with none changed the false words are taken. */
static void texture_words_key(int fd)
{
#define PART(field) offsetof(struct poulsback_texture_cache_entry, field)
    static const size_t parts[] = {
        PART(valid),
        PART(kept.box),
        PART(resource_serial),
        PART(key.resource),
        PART(key.target),
        PART(key.format),
        PART(key.first_level),
        PART(key.last_level),
        PART(key.first_layer),
        PART(key.last_layer),
        PART(key.swizzle[0]),
        PART(key.swizzle[3]),
        PART(key.sampler),
        PART(key.sampler.lod_bias),
        PART(key.sampler.min_lod),
        PART(key.sampler.max_lod),
    };
#undef PART
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 32,
                                              .height0 = 32,
                                              .depth0 = 1,
                                              .array_size = 1,
                                              .last_level = 2,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
                                               .max_lod = 8};
    const struct pipe_sampler_view d = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .u.tex = {.last_level = 2},
                                        .swizzle_r = PIPE_SWIZZLE_X,
                                        .swizzle_g = PIPE_SWIZZLE_Y,
                                        .swizzle_b = PIPE_SWIZZLE_Z,
                                        .swizzle_a = PIPE_SWIZZLE_W};
    multi_memory = memfd_create("poulsback-texture-words", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    void *state = NULL;
    struct pipe_sampler_view *view = NULL;
    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));

    struct poulsback_texture_cache_entry *place = NULL, good = {0};
    for (unsigned i = 0; i <= ARRAY_SIZE(parts) + 1u; i++) {
        const bool first = !i, same = i == ARRAY_SIZE(parts) + 1u;
        struct poulsback_texture_cache_entry other = good;
        struct poulsback_fragment_texture sample = {0};
        struct poulsback_texture_capture cap = {0};
        const char *why = NULL;
        other.kept.t.words[0] ^= 1u;
        if (!first && !same)
            ((unsigned char *)&other)[parts[i - 1u]] ^= 1u;
        if (!first)
            *place = other;
        pipe_resource_reference(&c.texture_unit[0].resource, NULL); /* the unit's own words */
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(!poulsback_context_texture_capture_release(&cap));
        for (unsigned k = 0; first && k < POULSBACK_TEXTURE_CACHE_SIZE; k++)
            if (c.texture_cache[k].valid)
                place = &c.texture_cache[k], good = *place;
        CHECK(place && !memcmp(&sample, same ? &other.kept.t : &good.kept.t, sizeof(sample)));
    }
    /* textures made one after another are kept beside each other */
    struct pipe_resource *made[POULSBACK_TEXTURE_CACHE_SIZE / 2u];
    unsigned kept = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(made); i++) {
        struct poulsback_fragment_texture sample;
        struct poulsback_texture_capture cap = {0};
        const char *why = NULL;
        struct pipe_sampler_view *next = NULL;
        CHECK((made[i] = screen.resource_create(&screen, &description)));
        CHECK(!poulsback_sampler_view_create(c.samplers, made[i], &d, &next));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &next));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(!poulsback_context_texture_capture_release(&cap));
        pipe_sampler_view_reference(&next, NULL);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(made); i++)
        for (unsigned k = 0; k < POULSBACK_TEXTURE_CACHE_SIZE; k++)
            kept += c.texture_cache[k].valid && c.texture_cache[k].key.resource == made[i];
    CHECK(kept == ARRAY_SIZE(made));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    for (unsigned i = 0; i < ARRAY_SIZE(made); i++)
        screen.resource_destroy(&screen, made[i]);
    screen.resource_destroy(&screen, r);
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* The fragment unit 0 capture of C, through its caches, is the capture made without them. */
static void cached_capture_fresh(struct poulsback_context *c)
{
    struct poulsback_texture_capture cap = {0}, fresh_cap = {0};
    struct poulsback_fragment_texture cached = {0}, fresh = {0};
    const char *why = NULL;
    CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, &cached, &why, &cap));
    for (unsigned i = 0; i < POULSBACK_TEXTURE_CACHE_SIZE; i++)
        c->texture_cache[i].valid = false;
    pipe_resource_reference(&c->texture_unit[0].resource, NULL);
    CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, &fresh, &why,
                                              &fresh_cap));
    CHECK(cap.count == 1 && fresh_cap.count == 1 && !memcmp(&cached, &fresh, sizeof(fresh)));
    CHECK(!poulsback_context_texture_capture_release(&cap) &&
          !poulsback_context_texture_capture_release(&fresh_cap));
}

/* Capture the exact NPOT chain from the PrBoom trace, plus a rebased view. */
/* One chain at two units through sampler objects, the first nearest and the second filtered: the
 * second unit's capture replaces the container, for good, between two operations of one draw. The
 * one that the draw holds is shared with each and keeps its words, its storage and its references. */
static void held_container(struct poulsback_context *c, const struct pipe_resource *d)
{
    struct pipe_resource *r = c->base.screen->resource_create(c->base.screen, d);
    CHECK(r);
    struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                         .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                         .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                         .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                         .max_lod = 1000.0f};
    const struct pipe_sampler_view dview = {.target = PIPE_TEXTURE_2D,
                                            .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                            .u.tex = {.last_level = d->last_level},
                                            .swizzle_r = PIPE_SWIZZLE_X,
                                            .swizzle_g = PIPE_SWIZZLE_Y,
                                            .swizzle_b = PIPE_SWIZZLE_Z,
                                            .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view[2] = {NULL};
    void *state[2] = {NULL};
    const unsigned live = multi_live;
    for (unsigned u = 0; u < 2u; u++) {
        sampler.min_img_filter = sampler.mag_img_filter =
            u ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
        CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, &state[u]));
        CHECK(!poulsback_sampler_view_create(c->samplers, r, &dview, &view[u]));
    }
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 2, state));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 2, 0, view));

    struct poulsback_texture_capture held = {0}, operation = {0};
    struct poulsback_fragment_texture first[SGX535_FS_MAX_SAMPLERS] = {0},
                                      now[SGX535_FS_MAX_SAMPLERS] = {0};
    const char *why = NULL;
    CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, first, &why, &held));
    CHECK(held.count == 1 && held.shadow[0] && first[0].form.apron == SGX535_FS_APRON_CONTAINER);
    const uint32_t handle = first[0].handle;
    const uint64_t va = c->texture_unit[0].kept.va;
    for (unsigned n = 0; n < 2u; n++) { /* two operations */
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 2, 0, now, &why,
                                                  &operation));
        CHECK(operation.count == 1 && now[1].form.apron != SGX535_FS_APRON_CONTAINER &&
              operation.image[0] != held.image[0] && now[1].handle != handle);
        CHECK(!poulsback_context_texture_capture_share(&operation, &held));
        CHECK(operation.count == 2 && operation.image[1] == held.image[0] &&
              operation.resource[1] == r && operation.shadow[1] &&
              operation.shadow_gen[1] == held.shadow_gen[0]);
        /* an image that the operation has already is not appended again */
        CHECK(!poulsback_context_texture_capture_share(&operation, &held) && operation.count == 2);
        CHECK(!poulsback_context_texture_capture_release(&operation) && !operation.count);
        uint32_t same_handle = 0;
        uint64_t same_va = 0;
        CHECK(!poulsback_ws_image_gpu(held.image[0], &same_handle, &same_va) &&
              same_handle == handle && same_va == va);
    }
    /* what an operation would capture by itself has no container any more */
    CHECK(
        !poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, now, &why, &operation));
    CHECK(now[0].form.apron != SGX535_FS_APRON_CONTAINER);
    CHECK(!poulsback_context_texture_capture_release(&operation));
    /* the texture keeps the replaced storage as a spare, which nothing rewrites while the draw
     * holds it */
    struct poulsback_ws_image *container = held.image[0];
    CHECK(multi_live == live + 2u && !poulsback_ws_image_sole(container));
    CHECK(!poulsback_context_texture_capture_release(&held) && !held.count);
    CHECK(poulsback_ws_image_sole(container));

    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 0, 2, NULL));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 2,
                                         (void *[2]){NULL, NULL}));
    for (unsigned u = 0; u < 2u; u++) {
        pipe_sampler_view_reference(&view[u], NULL);
        CHECK(!poulsback_sampler_state_delete(c->samplers, state[u]));
    }
    poulsback_context_texture_units_release(c);
    pipe_resource_reference(&r, NULL);
    CHECK(multi_live == live - 1u);
}

static void stride_mip_linear_capture(int fd)
{
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource d = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 128,
                                    .height0 = 112,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .last_level = 7,
                                    .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout, pot_layout;
    uint32_t bytes;
    CHECK(poulsback_texture_layout(&d, &layout) &&
          poulsback_texture_storage_bytes(&layout, &bytes));
    CHECK(sgx535_texture_layout_init(&pot_layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                     128, 128, 1, 7, false) == SGX535_TEXTURE_OK);
    multi_memory = memfd_create("poulsback-stride-mip", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t canonical_va = GPU_VA + UINT64_C(0x400000);
    const uint64_t pot_va = GPU_VA + UINT64_C(0x800000);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &d);
    CHECK(r);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    /* scenario 8: a fractional MAX_LOD below the chain's end on the container; 9: the container
     * under REPEAT on both axes. Both run before the filtered scenarios 6 and 7, which turn the
     * chain's shadow to the resampled one for good */
    uint32_t whole_clamp = 0, clamped = 0;
    for (unsigned n = 0; n < 10; n++) {
        const unsigned scenario = n < 6 ? n : n < 8 ? n + 2 : n - 2;
        const unsigned first = scenario == 1 || scenario == 7 ? 1 : 0;
        const bool single = scenario >= 2 && scenario <= 5;
        const bool spatial = scenario == 6 || scenario == 7;
        const unsigned native_level = scenario == 3 ? 7 : scenario >= 4 ? 3 : 0;
        const struct pipe_sampler_state sampler = {
            .wrap_s =
                scenario == 7 || scenario == 9 ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = scenario == 9 ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = spatial ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = spatial ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = scenario == 3 || scenario == 5 ? 7.0f
                       : scenario == 4                ? 3.0f
                       : first                        ? .25f
                                                      : 0.0f,
            .max_lod = scenario == 8                    ? 2.5f
                       : scenario == 3                  ? 7.0f
                       : scenario == 4 || scenario == 5 ? 3.0f
                       : single                         ? 0.0f
                       : first                          ? 6.5f
                                                        : 1000.0f,
            .lod_bias = first ? .125f : 0.0f};
        const struct pipe_sampler_view dview = {.target = PIPE_TEXTURE_2D,
                                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                .u.tex = {.first_level = first, .last_level = 7},
                                                .swizzle_r = PIPE_SWIZZLE_X,
                                                .swizzle_g = PIPE_SWIZZLE_Y,
                                                .swizzle_b = PIPE_SWIZZLE_Z,
                                                .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &dview, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK(capture.count == 1);
        if (single) {
            CHECK(!sample.form.stride_mip_linear && !sample.form.linear &&
                  !sample.form.stride_levels &&
                  sample.words[2] == canonical_va + layout.level_offset[native_level]);
            struct poulsback_texture_capture vcap = {0};
            struct poulsback_fragment_texture vertex[SGX535_VERTEX_SAMPLERS] = {{{0}}};
            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, &state));
            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, 0, &view));
            CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_VERTEX, 1, 0, vertex, &why,
                                                      &vcap));
            /* the same level, its size and format (the words before them name the mip levels) */
            CHECK(vcap.count == 1 &&
                  !memcmp(&vertex[0].words[1], &sample.words[1], 2u * sizeof(sample.words[1])));
            CHECK(!poulsback_context_texture_capture_release(&vcap));
            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_VERTEX, 0, 0, 1, NULL));
            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, NULL));
        } else if (!spatial) {
            /* nearest filters read the container: USE's lambda, GL's bias and LOD
             * clamps in its constants, none in the words */
            const float lod[4] = {sampler.lod_bias, sampler.min_lod, sampler.max_lod, 3.875f};
            CHECK(!sample.form.stride_mip_linear && !sample.form.linear &&
                  !sample.form.stride_levels && !sample.form.wrap[0] &&
                  /* T's 112 texels lie in 128: USE wraps them */
                  sample.form.wrap[1] ==
                      (scenario == 9 ? SGX535_FS_WRAP_REPEAT : SGX535_FS_WRAP_HW) &&
                  sample.form.apron == SGX535_FS_APRON_CONTAINER &&
                  sample.form.container_unit_lod ==
                      (scenario == 0 || scenario == 9 ? 3u : 0u) && /* clamps leave it whole */
                  !memcmp(sample.lod, lod, sizeof(lod)) &&
                  (sample.words[1] >> 29) == SGX535_TEXTYPE_2D &&
                  sample.words[2] == pot_va + pot_layout.level_offset[first] && capture.shadow[0] &&
                  c.texture_unit[0].kept.shadow && (sample.words[0] >> 21 & 63u) == 31u);
            /* MIPMAPCLAMP (20:17) of the whole chain under a fractional MAX_LOD: USE's lambda
             * clamps it (to 2.5), not a view cut at level 2 */
            if (scenario == 0)
                whole_clamp = sample.words[0] >> 17 & 15u, clamped = sample.words[0];
            /* the unit wraps S, whose 128 texels are the level's (REPEAT is mode 0) */
            CHECK(scenario != 9 || sample.words[0] == (clamped & ~(7u << 6)));
            CHECK(scenario != 8 || (sample.words[0] >> 17 & 15u) == whole_clamp);
        } else {
            /* a filtered read resamples the chain's shadow, for good: its unit LOD a bias of
             * log2(P/N) below GL's */
            CHECK(!sample.form.stride_mip_linear && !sample.form.linear &&
                  !sample.form.stride_levels && sample.form.apron != SGX535_FS_APRON_CONTAINER &&
                  (sample.words[1] >> 29) == SGX535_TEXTYPE_2D && capture.shadow[0] &&
                  c.texture_unit[0].kept.shadow && (sample.words[0] >> 21 & 63u) == 31u + first);
        }
        /* a draw within one period reads the kept container by the unit's own words: only at the
         * unit's LOD, for the bound sampler, and never on an axis that USE mirrors */
        {
            struct poulsback_sampler_binding bound;
            CHECK(!poulsback_sampler_binding_peek(c.samplers, MESA_SHADER_FRAGMENT, 0, &bound));
            const struct poulsback_fragment_texture *kept =
                poulsback_context_container_kept(&c, &bound);
            struct poulsback_fragment_texture direct = sample;
            CHECK((kept != NULL) == (scenario == 0 || scenario == 9));
            CHECK(poulsback_context_container_direct(&direct) == (!single && !spatial));
            if (kept) {
                CHECK(!memcmp(kept, &sample, sizeof(sample)));
                CHECK(!memcmp(direct.words, sample.words, sizeof(sample.words)) &&
                      direct.form.apron == SGX535_FS_APRON_NONE &&
                      !direct.form.container_unit_lod && !direct.form.wrap[0] &&
                      !direct.form.wrap[1]);
                bound.sampler.lod_bias = 0.5f;
                CHECK(!poulsback_context_container_kept(&c, &bound));
                bound.sampler.lod_bias = 0.0f;
                CHECK(poulsback_context_container_kept(&c, &bound) == kept);
                struct poulsback_fragment_texture *entry =
                    (struct poulsback_fragment_texture *)kept;
                entry->form.wrap[1] = SGX535_FS_WRAP_MIRRORED;
                CHECK(!poulsback_context_container_kept(&c, &bound));
                entry->form.wrap[1] = sample.form.wrap[1];
                c.container_seen = false;
                CHECK(!poulsback_context_container_kept(&c, &bound));
                c.container_seen = true;
            }
        }
        CHECK(!poulsback_context_texture_capture_release(&capture));
        /* Second capture hits the unit cache on POT before any update. */
        if (!single) {
            struct poulsback_texture_capture cached_cap = {0};
            struct poulsback_fragment_texture cached_sample = {0};
            CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                      &cached_sample, &why, &cached_cap));
            CHECK(cached_cap.count == 1 && cached_cap.shadow[0] &&
                  !memcmp(&cached_sample, &sample, sizeof(sample)));
            CHECK(!poulsback_context_texture_capture_release(&cached_cap));
        }
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }

    /* TexSubImage (PIPE_MAP_WRITE + unmap) marks dirty mip level and updates POT shadow. */
    {
        const struct pipe_box sub = {
            .x = 0, .y = 0, .z = 0, .width = 128, .height = 112, .depth = 1};
        struct pipe_transfer *tr = NULL;
        uint8_t *w = c.base.texture_map(&c.base, r, 0, PIPE_MAP_WRITE, &sub, &tr);
        CHECK(w && tr);
        for (uint32_t y = 0; y < 112; y++) {
            uint32_t *row = (uint32_t *)(w + (size_t)y * tr->stride);
            for (uint32_t x = 0; x < 128; x++)
                row[x] = 0xff112233u;
        }
        c.base.texture_unmap(&c.base, tr);

        const struct pipe_sampler_state repeat_s = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                                    .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                                    .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                    .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                    .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                    .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                                    .max_lod = 7.0f};
        const struct pipe_sampler_view dview = {.target = PIPE_TEXTURE_2D,
                                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                .u.tex = {.first_level = 0, .last_level = 7},
                                                .swizzle_r = PIPE_SWIZZLE_X,
                                                .swizzle_g = PIPE_SWIZZLE_Y,
                                                .swizzle_b = PIPE_SWIZZLE_Z,
                                                .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &repeat_s, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &dview, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        /* Prime cache, dirty level 0, then verify unit_cached hits while re-resampling. */
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(cap.count == 1 && cap.shadow[0] && !poulsback_context_texture_capture_release(&cap));
        const unsigned changed_bo = multi_next - 1u;
        CHECK(changed_bo == 2u);

        struct pipe_box px = {.x = 64, .y = 56, .z = 0, .width = 1, .height = 1, .depth = 1};
        uint32_t *wp = c.base.texture_map(&c.base, r, 0, PIPE_MAP_WRITE, &px, &tr);
        CHECK(wp && tr);
        *wp = 0xffaabbccu;
        c.base.texture_unmap(&c.base, tr);

        cap = (struct poulsback_texture_capture){0};
        sample = (struct poulsback_fragment_texture){0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(cap.count == 1 && cap.shadow[0] &&
              sample.words[2] ==
                  GPU_VA + UINT64_C(0x400000) * (1 + changed_bo) + pot_layout.level_offset[0]);
        CHECK(!poulsback_context_texture_capture_release(&cap));

        /* Check resampled texels in the changed texture's shadow, a BO of its own. */
        uint8_t *pot_pages = multi_pages(changed_bo);
        const struct pipe_box whole_pot = {.width = 128, .height = 128, .depth = 1};
        unsigned pstride = 0;
        uintptr_t player = 0;
        uint32_t *unpacked = poulsback_texture_staging(&pot_layout, pot_pages, 0, &whole_pot, true,
                                                       &pstride, &player, NULL, 0);
        CHECK(unpacked);
        /* Level 0 started constant 0xff112233 except (64, 56) = 0xffaabbcc; POT row 64 matches Y~56. */
        CHECK(unpacked[0] == 0xff112233u);
        bool saw_updated = false;
        for (uint32_t py = 62; py <= 66; py++)
            if (unpacked[py * 128u + 64u] != 0xff112233u)
                saw_updated = true;
        CHECK(saw_updated);
        free(unpacked);
        munmap(pot_pages, multi_size[changed_bo]);

        /* PIPE_MAP_READ (glGetTexImage) changes no texel: the POT shadow stays and is sampled */
        uint32_t *rp = c.base.texture_map(&c.base, r, 0, PIPE_MAP_READ, &px, &tr);
        CHECK(rp && tr && *rp == 0xffaabbccu);
        c.base.texture_unmap(&c.base, tr);
        cap = (struct poulsback_texture_capture){0};
        sample = (struct poulsback_fragment_texture){0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(cap.count == 1 && cap.shadow[0]);
        CHECK(!poulsback_context_texture_capture_release(&cap));

        /* a disqualified shadow (a render or export) forces a unit_cached miss -> STRIDE fallback */
        poulsback_resource_shadow_disqualify(r);
        cap = (struct poulsback_texture_capture){0};
        sample = (struct poulsback_fragment_texture){0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(cap.count == 1 && !cap.shadow[0] && !c.texture_unit[0].kept.shadow &&
              sample.form.stride_mip_linear && sample.form.linear &&
              sample.form.stride_levels == 8);
        CHECK(!poulsback_context_texture_capture_release(&cap));

        /* Texture content reloaded after a cached capture: a whole level 0 upload, a sub-image,
         * the mip tail's levels 6 and 7; each capture through the caches is the uncached one. */
        cached_capture_fresh(&c);
        for (unsigned level = 0; level <= 7; level += level ? 1u : 6u) {
            const struct pipe_box all = {
                .width = MAX2(128 >> level, 1), .height = MAX2(112 >> level, 1), .depth = 1};
            uint32_t *texels = c.base.texture_map(&c.base, r, level, PIPE_MAP_WRITE, &all, &tr);
            CHECK(texels && tr);
            texels[0] = 0xff00ff00u + level;
            c.base.texture_unmap(&c.base, tr);
            cached_capture_fresh(&c);
            texels = c.base.texture_map(&c.base, r, level, PIPE_MAP_WRITE, &px, &tr);
            CHECK(texels && tr);
            *texels = 0xffff0000u + level;
            c.base.texture_unmap(&c.base, tr);
            cached_capture_fresh(&c);
            px = (struct pipe_box){.width = 1, .height = 1, .depth = 1};
        }
        /* Storage made again at the cached image's address, with its handle but another GPU
         * address: the cached words hold the old address and must not be reused. */
        cap = (struct poulsback_texture_capture){0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &cap));
        CHECK(!poulsback_context_texture_capture_release(&cap));
        const uint32_t moved = sample.words[2] + 0x10000u;
        for (unsigned i = 0; i < POULSBACK_TEXTURE_CACHE_SIZE; i++) {
            c.texture_cache[i].kept.va += 0x10000u;
            c.texture_cache[i].kept.t.words[2] = moved;
        }
        c.texture_unit[0].kept.va += 0x10000u;
        c.texture_unit[0].kept.t.words[2] = moved;
        cap = (struct poulsback_texture_capture){0};
        struct poulsback_fragment_texture again = {0};
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &again, &why,
                                                  &cap));
        CHECK(cap.count == 1 && !memcmp(&again, &sample, sizeof(sample)));
        CHECK(!poulsback_context_texture_capture_release(&cap));

        /* A binding-cache hit (the unit's slot dropped, as a unit takes another texture and
         * back): the words are the fresh capture's, the unit takes the entry's kept words, and
         * the entry is not written again (a sampler field outside the key stays as it was). */
        unsigned at = POULSBACK_TEXTURE_CACHE_SIZE;
        for (unsigned i = 0; i < POULSBACK_TEXTURE_CACHE_SIZE; i++)
            if (c.texture_cache[i].valid && c.texture_cache[i].key.resource == r)
                at = i;
        CHECK(at < POULSBACK_TEXTURE_CACHE_SIZE);
        c.texture_cache[at].key.sampler.seamless_cube_map ^= 1u;
        const struct poulsback_texture_cache_entry entry = c.texture_cache[at];
        cap = (struct poulsback_texture_capture){0};
        pipe_resource_reference(&c.texture_unit[0].resource, NULL);
        memset(&again, 0xa5, sizeof(again)); /* every level is written */
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &again, &why,
                                                  &cap));
        CHECK(cap.count == 1 && !memcmp(&again, &sample, sizeof(sample)));
        CHECK(!poulsback_context_texture_capture_release(&cap));
        CHECK(!memcmp(&c.texture_cache[at], &entry, sizeof(entry)));
        CHECK(c.texture_unit[0].resource == r &&
              !memcmp(&c.texture_unit[0].kept, &entry.kept, sizeof(entry.kept)));

        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }

    /* Original stride_mip_linear fallback verification on scenarios 0, 1, 6, 7 after disqualify. */
    for (unsigned scenario = 0; scenario < 8; scenario++) {
        const unsigned first = scenario == 1 || scenario == 7 ? 1 : 0;
        const bool single = scenario >= 2 && scenario <= 5;
        const bool spatial = scenario >= 6;
        if (single)
            continue;
        const struct pipe_sampler_state sampler = {
            .wrap_s = scenario == 7 ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = spatial ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = spatial ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = first ? .25f : 0.0f,
            .max_lod = first ? 6.5f : 1000.0f,
            .lod_bias = first ? .125f : 0.0f};
        const struct pipe_sampler_view dview = {.target = PIPE_TEXTURE_2D,
                                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                .u.tex = {.first_level = first, .last_level = 7},
                                                .swizzle_r = PIPE_SWIZZLE_X,
                                                .swizzle_g = PIPE_SWIZZLE_Y,
                                                .swizzle_b = PIPE_SWIZZLE_Z,
                                                .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &dview, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK(capture.count == 1 && !capture.shadow[0]);
        CHECK(sample.form.stride_mip_linear && sample.form.linear &&
              sample.form.stride_spatial_linear == spatial &&
              sample.form.stride_levels == 8 - first);
        const float expected_lod[] = {sampler.lod_bias, sampler.min_lod, sampler.max_lod, 3.875f};
        CHECK(!memcmp(sample.lod, expected_lod, sizeof(expected_lod)));
        for (unsigned level = first; level <= 7; level++) {
            const uint32_t *words = sample.level_words[level - first][0];
            CHECK(words[2] == canonical_va + layout.level_offset[level]);
            if (spatial) {
                const float dims[] = {(float)MAX2(128u >> level, 1u),
                                      (float)MAX2(112u >> level, 1u)};
                CHECK(!(words[0] & (15u << 10 | 1u << 9)));
                CHECK(!memcmp(sample.level_size[level - first], dims, sizeof(dims)));
            }
        }
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }
    /* A 48 x 40 chain sampled trilinear takes its 64 x 64 POT shadow, whose LOD
     * the unit finds log2(64/48) (the smaller axis ratio) above GL's: the bias field takes
     * three eighths back (31 - 3); a POT side's own ratio, 1, leaves 128 x 112's at 31 above */
    {
        struct pipe_resource n = d;
        n.width0 = 48, n.height0 = 40, n.last_level = 5;
        struct pipe_resource *npot = screen.resource_create(&screen, &n);
        const struct pipe_sampler_state trilinear = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                     .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                     .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                     .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                     .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                     .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                                     .max_lod = 1000.0f};
        const struct pipe_sampler_view nview = {.target = PIPE_TEXTURE_2D,
                                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                .u.tex = {.last_level = 5},
                                                .swizzle_r = PIPE_SWIZZLE_X,
                                                .swizzle_g = PIPE_SWIZZLE_Y,
                                                .swizzle_b = PIPE_SWIZZLE_Z,
                                                .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        void *state = NULL;
        CHECK(npot);
        CHECK(!poulsback_sampler_state_create(c.samplers, &trilinear, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, npot, &nview, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK(capture.count == 1 && capture.shadow[0] && (sample.words[0] >> 21 & 63u) == 28u);
        /* a LOD of the read's own is no longer on the copy than on the texture */
        CHECK(sample.lod_copy == 3u);
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
        poulsback_context_texture_units_release(&c);
        screen.resource_destroy(&screen, npot);
    }
    held_container(&c, &d);
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, r);
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

static unsigned sampled_first; /* the first level of try_sampled's view */
/* Unit 0's fragment capture of R viewed as FORMAT (levels sampled_first to LAST) under SS into
 * SAMPLE, its shadow flag into SHADOW; the binding, view and state released again. The refusal's
 * text, NULL where it is read. */
static const char *try_sampled(struct poulsback_context *c, struct pipe_resource *r,
                               const struct pipe_sampler_state *ss, enum pipe_format format,
                               unsigned last, struct poulsback_fragment_texture *sample,
                               bool *shadow)
{
    const struct pipe_sampler_view d = {.target = r->target,
                                        .format = format,
                                        .u.tex = {.first_level = sampled_first,
                                                  .last_level = last,
                                                  .last_layer = r->array_size - 1u},
                                        .swizzle_r = PIPE_SWIZZLE_X,
                                        .swizzle_g = PIPE_SWIZZLE_Y,
                                        .swizzle_b = PIPE_SWIZZLE_Z,
                                        .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_texture_capture capture = {0};
    const char *why = NULL;
    void *state = NULL;
    *sample = (struct poulsback_fragment_texture){0};
    CHECK(!poulsback_sampler_state_create(c->samplers, ss, &state));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_view_create(c->samplers, r, &d, &view));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    const int e =
        poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, sample, &why, &capture);
    CHECK(e ? e == -EOPNOTSUPP && why && !capture.count : capture.count == 1);
    *shadow = !e && capture.shadow[0];
    CHECK(!poulsback_context_texture_capture_release(&capture));
    if (!e) { /* the next draw has the same from the unit's kept words */
        struct poulsback_fragment_texture again = {0};
        capture = (struct poulsback_texture_capture){0};
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, &again, &why,
                                                  &capture));
        CHECK(!memcmp(&again, sample, sizeof(again)) && capture.shadow[0] == *shadow);
        CHECK(!poulsback_context_texture_capture_release(&capture));
    }
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c->samplers, state));
    return e ? why : NULL;
}

static void capture_sampled(struct poulsback_context *c, struct pipe_resource *r,
                            const struct pipe_sampler_state *ss, enum pipe_format format,
                            unsigned last, struct poulsback_fragment_texture *sample, bool *shadow)
{
    CHECK(!try_sampled(c, r, ss, format, last, sample, shadow));
}

/* A texel of the 59x33 chain names its place and level. DATA: the view's first level, from which
 * the words' LEVEL counts. */
static uint32_t rows_texel(void *data, unsigned level, unsigned plane, const float c[3],
                           unsigned dim)
{
    const unsigned at = *(const unsigned *)data + level;
    const float w = (float)(59u >> at), h = (float)(33u >> at);
    CHECK(!plane && dim == 2);
    return at * 40u << 16 | (uint32_t)fminf(h - 1.0f, fmaxf(0.0f, floorf(c[1] * h))) * 6u << 8 |
           (uint32_t)fminf(w - 1.0f, fmaxf(0.0f, floorf(c[0] * w))) * 4u;
}

/* The read of the captured T inside an if, run with the constants that a draw takes from T: one
 * level, FIRST + LEVEL, LINEAR or its nearest texel. */
static void held_read(const struct poulsback_fragment_texture *t, unsigned first, unsigned level,
                      bool linear)
{
    static const float at[4][2] = {{.31f, .43f}, {.77f, .12f}, {.02f, .98f}, {.55f, .71f}};
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}, .sampler = {t->form}};
    struct sgx535_fs_instruction ir[14] = {
        {.op = SGX535_FS_INPUT},
        {.op = SGX535_FS_INPUT, .comp = 1},
        {.op = SGX535_FS_UNIFORM},
        {.op = SGX535_FS_IF, .src = {2}},
        {.op = SGX535_FS_TEX, .dim = 2, .src = {0, 1}},
        {.op = SGX535_FS_ENDIF},
    };
    for (uint8_t c = 0; c < 4; c++) {
        ir[6 + c] = (struct sgx535_fs_instruction){.op = SGX535_FS_TEXC, .comp = c, .src = {4}};
        ir[10 + c] = (struct sgx535_fs_instruction){
            .op = SGX535_FS_OUTPUT, .index = c, .src = {(uint16_t)(6 + c)}};
    }
    CHECK(sgx535_fs_compile(ir, ARRAY_SIZE(ir), &key, &p) == SGX535_FS_OK);
    CHECK(p.color_form == SGX535_FS_COLOR_FLOAT && p.iteration_count == 1);
    memset(&sim, 0, sizeof(sim));
    sim.sample = rows_texel, sim.sample_data = &first;
    for (uint32_t c = 1; c < p.constant_count; c++) {
        const struct sgx535_fs_constant *k = &p.constant[c];
        if (k->kind == SGX535_FS_CONSTANT_LITERAL)
            sim.sa[c] = k->value;
        else if (k->kind == SGX535_FS_CONSTANT_UNIFORM)
            sim.sa[c] = sgx535_sim_bits(1);
        else
            CHECK(poulsback_fragment_texture_constant(t, 1, k->kind, k->value, &sim.sa[c]));
        /* the model knows a level by its number, not by its address */
        if (k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL)
            sim.sa[c] = UINT32_C(0x7e000000) | (k->value >> 4 & 15u) << 4;
    }
    for (unsigned n = 0; n < 4; n++)
        for (unsigned c = 0; c < 2; c++)
            sim.pixel[n].pa[p.iteration[0].pa + c] = sgx535_sim_bits(at[n][c]);
    /* (the end is the link's) */
    memcpy(code, p.words, p.instruction_count * 8u);
    code[p.instruction_count * 2u] = 0;
    code[p.instruction_count * 2u + 1u] = UINT32_C(0xf8040140);
    CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
    for (unsigned n = 0; n < 4; n++) {
        const float w = (float)(59u >> (first + level)), h = (float)(33u >> (first + level)),
                    x = at[n][0] * w - .5f, y = at[n][1] * h - .5f;
        float want[3] = {0};
        for (unsigned tap = 0; tap < 4; tap++) {
            const float fx = x - floorf(x), fy = y - floorf(y),
                        weight = (tap & 1u ? fx : 1 - fx) * (tap >> 1 ? fy : 1 - fy),
                        c[3] = {(floorf(x) + (float)(tap & 1u) + .5f) / w,
                                (floorf(y) + (float)(tap >> 1) + .5f) / h};
            const uint32_t texel = rows_texel(&first, level, 0, linear ? c : at[n], 2);
            for (unsigned ch = 0; ch < 3; ch++)
                want[ch] += weight * (float)(texel >> (16 - 8 * ch) & 255u) / 255.0f;
        }
        for (unsigned ch = 0; ch < 3; ch++)
            CHECK(fabsf(sgx535_sim_f32(sim.pixel[n].r[p.color[ch].number]) - want[ch]) < 1e-4f);
    }
}

/* LOD clamps that leave one level of a chain in rows: USE's filter weighs with the size of the level
 * that the words name. Clamps that leave one of two filters: the words name it for both. */
static void clamped_lod_reads(int fd)
{
    static const struct {
        unsigned level; /* of a 59x33 chain */
        float min, max;
    } levels[] = {{0, -1000, 0}, {1, 1, 1}, {2, 2, 2}, {4, 4, 4}, {5, 5, 1000}, {5, 7, 1000}};
    static const struct {
        unsigned min_mip;
        float min, max;
        bool mag_linear, minifies, magnifies;
    } filters[] = {{PIPE_TEX_MIPFILTER_NONE, -1000, 1000, true, false, false},
                   {PIPE_TEX_MIPFILTER_NONE, 0, 1000, true, false, false},
                   {PIPE_TEX_MIPFILTER_NONE, .25f, 1000, true, true, false},
                   {PIPE_TEX_MIPFILTER_NONE, .25f, 1000, false, true, false},
                   {PIPE_TEX_MIPFILTER_NONE, -1000, 0, true, false, true},
                   {PIPE_TEX_MIPFILTER_NONE, -1000, .25f, true, false, false},
                   /* GL magnifies up to a LOD of 0.5 here */
                   {PIPE_TEX_MIPFILTER_NEAREST, .5f, 1000, true, false, false},
                   {PIPE_TEX_MIPFILTER_NEAREST, .75f, 1000, true, true, false},
                   {PIPE_TEX_MIPFILTER_LINEAR, -1000, .5f, true, false, true},
                   {PIPE_TEX_MIPFILTER_LINEAR, .25f, 1000, false, true, false}};
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-clamped-lod", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    struct pipe_resource d = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                              .width0 = 59,
                              .height0 = 33,
                              .depth0 = 1,
                              .array_size = 1,
                              .last_level = 5,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *chain = screen.resource_create(&screen, &d);
    d.width0 = d.height0 = 32, d.last_level = 0;
    struct pipe_resource *one = screen.resource_create(&screen, &d);
    CHECK(chain && one);
    struct poulsback_fragment_texture t;
    bool shadow;
    for (unsigned k = 0; k < 4u * ARRAY_SIZE(levels); k++) {
        const unsigned level = levels[k / 4u].level, w = 59u >> level, h = MAX2(33u >> level, 1u),
                       wrap = k & 1u ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        const struct pipe_sampler_state s = {.wrap_s = wrap,
                                             .wrap_t = wrap,
                                             .wrap_r = wrap,
                                             .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .min_mip_filter = k & 2u ? PIPE_TEX_MIPFILTER_LINEAR
                                                                      : PIPE_TEX_MIPFILTER_NEAREST,
                                             .min_lod = levels[k / 4u].min,
                                             .max_lod = levels[k / 4u].max};
        const float size[2] = {(float)w, (float)h};
        capture_sampled(&c, chain, &s, d.format, 5, &t, &shadow);
        /* USE wraps, then filters; the unit filters at the edge */
        CHECK(!shadow && t.form.linear == (k & 1u) && !t.form.stride_levels);
        CHECK((t.words[1] & 0xffffffu) == ((w - 1u) << 12 | (h - 1u)));
        for (unsigned axis = 0; axis < 2; axis++) {
            uint32_t word;
            CHECK(poulsback_fragment_texture_constant(&t, 1, SGX535_FS_CONSTANT_TEXSIZE, axis,
                                                      &word) &&
                  !memcmp(&word, &size[axis], sizeof(word)));
        }
    }
    for (unsigned k = 0; k < ARRAY_SIZE(filters); k++) {
        const bool mag = filters[k].mag_linear;
        const struct pipe_sampler_state s = {
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = mag ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = filters[k].min_mip,
            .min_lod = filters[k].min,
            .max_lod = filters[k].max};
        capture_sampled(&c, one, &s, d.format, 0, &t, &shadow);
        /* a filter that USE makes leaves NEAREST in the words */
        const unsigned magnified = t.form.linear ? 1u : t.words[0] >> 12 & 3u,
                       minified = t.form.linear ? 1u : t.words[0] >> 10 & 3u;
        CHECK(!t.form.depth_levels);
        CHECK(magnified == (filters[k].minifies ? !mag : mag));
        CHECK(minified == (filters[k].magnifies ? mag : !mag));
    }
    /* A chain in rows whose MIN_LOD leaves the NEAREST of two filters keeps the copy that both filters
     * read, with that filter in the words and all else as under LINEAR ones. */
    static const float least[] = {.75f, 1, 2};
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE};
    for (unsigned k = 0; k < 2u * ARRAY_SIZE(least) * ARRAY_SIZE(wraps); k++) {
        const unsigned wrap = wraps[k / 2u % ARRAY_SIZE(wraps)];
        struct pipe_sampler_state s = {.wrap_s = wrap,
                                       .wrap_t = wrap,
                                       .wrap_r = wrap,
                                       .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                       .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                       .min_mip_filter = k & 1u ? PIPE_TEX_MIPFILTER_LINEAR
                                                                : PIPE_TEX_MIPFILTER_NEAREST,
                                       .min_lod = least[k / 2u / ARRAY_SIZE(wraps)],
                                       .max_lod = 1000};
        struct poulsback_fragment_texture both;
        capture_sampled(&c, chain, &s, d.format, 5, &t, &shadow);
        CHECK(shadow && !t.form.apron && !t.form.linear && !t.form.wrap[0] && !t.form.wrap[1]);
        s.min_img_filter = PIPE_TEX_FILTER_LINEAR;
        capture_sampled(&c, chain, &s, d.format, 5, &both, &shadow);
        /* but LINEAR magnification where the words drop the MIN_LOD */
        const uint32_t kept = k & 1u && least[k / 2u / ARRAY_SIZE(wraps)] < 1 ? 1u << 12 : 0;
        CHECK(shadow && (t.words[0] & 15u << 10) == kept && both.words[0] & 15u << 10 &&
              !((t.words[0] ^ both.words[0]) & ~(15u << 10)) && t.words[1] == both.words[1] &&
              t.words[2] == both.words[2]);
    }
    /* With a fraction in a clamp the second words name the whole copy, without the bias that takes
     * its larger texels back: USE's LOD is the texture's own. */
    static const struct {
        float min, max, bias;
    } cut[] = {{.25f, 1000, 0}, {-1000, 2.5f, 0}, {.25f, 1.5f, -1}};
    for (unsigned k = 0; k < 2u * ARRAY_SIZE(cut); k++) {
        const struct pipe_sampler_state s = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                             .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                             .wrap_r = PIPE_TEX_WRAP_REPEAT,
                                             .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .mag_img_filter = k & 1u ? PIPE_TEX_FILTER_LINEAR
                                                                      : PIPE_TEX_FILTER_NEAREST,
                                             .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                             .min_lod = cut[k / 2u].min,
                                             .max_lod = cut[k / 2u].max,
                                             .lod_bias = cut[k / 2u].bias};
        const float size[2] = {59, 33};
        capture_sampled(&c, chain, &s, d.format, 5, &t, &shadow);
        CHECK(shadow && t.form.fractional_lod_clamp == (cut[k / 2u].bias != 0.0f ? 2u : 1u));
        CHECK(t.lod_words[2] == t.words[2]);
        CHECK((t.lod_words[0] >> 21 & 63u) == 31u && (t.words[0] >> 21 & 63u) < 31u);
        for (unsigned axis = 0; axis < 2; axis++) {
            uint32_t word;
            CHECK(poulsback_fragment_texture_constant(&t, 1, SGX535_FS_CONSTANT_TEXSIZE, axis,
                                                      &word) &&
                  !memcmp(&word, &size[axis], sizeof(word)));
        }
    }
    /* An sRGB chain in rows whose clamps leave one level under NEAREST_MIPMAP_* is read from that
     * level's own texels under any filters and wraps; with two levels left, or in a UNORM format,
     * from the copy. */
    static const struct {
        float min, max;
        unsigned level; /* 0: two are left */
    } single[] = {{1.5f, 1.5f, 1},   {1, 1.5f, 1},  {2.5f, 2.5f, 2},  {3, 3.5f, 3},
                  {3.75f, 3.75f, 4}, {4.75f, 9, 5}, {1.5f, 1.75f, 0}, {1.25f, 2, 0},
                  {.5f, 1.5f, 0},    {0, .75f, 0},  {3.25f, 3.75f, 0}};
    d = *chain;
    d.format = PIPE_FORMAT_B8G8R8A8_SRGB;
    struct pipe_resource *gamma = screen.resource_create(&screen, &d);
    CHECK(gamma && d.width0 == 59);
    for (unsigned k = 0; k < 24u * ARRAY_SIZE(single); k++) {
        /* from level 0, then from level 1, whose clamps count from there */
        const unsigned i = k / 24u, wrap = wraps[k / 4u % 3u];
        sampled_first = k / 12u % 2u;
        const unsigned level = single[i].level ? MIN2(single[i].level + sampled_first, 5u) : 0;
        const bool past = single[i].min >= (float)(5u - sampled_first);
        const bool min = k & 1u, mag = !min || k & 2u;
        const struct pipe_sampler_state s = {
            .wrap_s = wrap,
            .wrap_t = wrap,
            .wrap_r = wrap,
            .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
            .min_lod = single[i].min,
            .max_lod = single[i].max};
        capture_sampled(&c, gamma, &s, d.format, 5, &t, &shadow);
        CHECK(shadow == !level);
        CHECK(!level || (t.width == 59u >> level && t.height == MAX2(33u >> level, 1u)));
        capture_sampled(&c, chain, &s, chain->format, 5, &t, &shadow);
        CHECK(shadow == !past);
    }
    /* Under a LINEAR mip filter it is read from a whole MIN_LOD's level where the MAX_LOD comes
     * before the next one, under a LINEAR filter and clamped to its edges; else from the copy. */
    static const struct {
        float min, max;
        unsigned level;
    } parts_of[] = {{1, 1.5f, 1}, {3, 3.5f, 3},     {4, 4.9f, 4},   {1, 2, 0},      {3, 4.5f, 0},
                    {1, 1000, 0}, {1.25f, 1.5f, 0}, {.5f, 1.5f, 0}, {2.9f, 3.5f, 0}};
    for (unsigned k = 0; k < 32u * ARRAY_SIZE(parts_of); k++) {
        const unsigned i = k / 32u, on = k >> 2 & 3u;
        sampled_first = k >> 4 & 1u;
        /* (a MIN_LOD at the last level leaves that one to every read) */
        const bool past = parts_of[i].min >= (float)(5u - sampled_first);
        const bool min = k & 1u, mag = k & 2u;
        const struct pipe_sampler_state s = {
            .wrap_s = on & 1u ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = on & 2u ? PIPE_TEX_WRAP_MIRROR_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = parts_of[i].min,
            .max_lod = parts_of[i].max};
        const unsigned level = parts_of[i].level && (past || (!on && (min || mag)))
                                   ? parts_of[i].level + sampled_first
                                   : 0;
        capture_sampled(&c, gamma, &s, d.format, 5, &t, &shadow);
        CHECK(shadow == !level);
        CHECK(!level || (t.width == 59u >> level && t.height == MAX2(33u >> level, 1u)));
        capture_sampled(&c, chain, &s, chain->format, 5, &t, &shadow);
        CHECK(shadow == !past);
    }
    sampled_first = 0;
    /* The words hold MIN_LOD as a whole level: the nearest one, a half down, under NEAREST_MIPMAP_*,
     * which is GL's there, and the whole part under a LINEAR mip filter. A step up stays out where an
     * explicit LOD's bias has no words. */
    static const struct {
        float min, bias;
        unsigned level[2]; /* LINEAR last */
    } whole[] = {{.25f, 0, {0, 0}},  {.5f, 0, {0, 0}},   {.75f, 0, {1, 0}},  {1, 0, {1, 1}},
                 {1.25f, 0, {1, 1}}, {1.5f, 0, {1, 1}},  {1.75f, 0, {2, 1}}, {2.5f, 0, {2, 2}},
                 {2.75f, 0, {3, 2}}, {3.75f, 0, {3, 3}}, {3.75f, 1, {4, 3}}, {2.75f, -1, {2, 2}},
                 {.75f, -1, {1, 0}}, {.75f, -3, {0, 0}}, {4.75f, 0, {5, 4}}, {5.75f, 0, {6, 5}},
                 {9, 0, {6, 6}},     {-1, 0, {0, 0}}};
    d.format = chain->format, d.width0 = d.height0 = 64, d.last_level = 6;
    struct pipe_resource *square = screen.resource_create(&screen, &d);
    CHECK(square);
    for (unsigned k = 0; k < 8u * ARRAY_SIZE(whole); k++) {
        const unsigned i = k / 8u, level = whole[i].level[k & 1u];
        const bool blend = k & 1u, mag = k & 2u, min = k & 4u;
        const struct pipe_sampler_state s = {
            .wrap_s = PIPE_TEX_WRAP_REPEAT,
            .wrap_t = PIPE_TEX_WRAP_REPEAT,
            .wrap_r = PIPE_TEX_WRAP_REPEAT,
            .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = blend ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
            .lod_bias = whole[i].bias,
            .min_lod = whole[i].min,
            .max_lod = 1000};
        capture_sampled(&c, square, &s, d.format, 6, &t, &shadow);
        CHECK(!shadow && (t.words[1] & 15u) == 6u - level &&
              (t.words[1] >> 16 & 15u) == 6u - level);
        CHECK(t.lod_rebase == (level < 6u ? level : 0u));
        /* one filter where MIN_LOD leaves one, but the program's own where nothing holds MIN_LOD */
        const bool lost = whole[i].min > .5f && !level && mag,
                   one_filter = whole[i].min > (mag && !min ? .5f : 0.0f) && !lost;
        CHECK((t.words[0] >> 10 & 3u) == min &&
              (t.words[0] >> 12 & 3u) == (one_filter ? min : mag));
    }
    /* A read at a LOD of its own takes the sampler's bias alone from a chain in rows, not what the
     * resampled copy's larger levels take off it. The words start at the level that GL reads at
     * MIN_LOD, for the reads by gradients: where that leaves such a read no bias, it alone has the
     * whole view's words. A container's words have no bias: USE adds it. */
    enum {
        BGRA = PIPE_FORMAT_B8G8R8A8_UNORM,
        SRGB = PIPE_FORMAT_B8G8R8A8_SRGB,
        RGB565 = PIPE_FORMAT_B5G6R5_UNORM
    };
    static const struct {
        uint16_t width, height;
        bool nearest, blend;
        enum pipe_format format;
        float bias, min;
        /* the words' first level, their bias for such a read, or the clamp's form without one */
        unsigned level, eighths, clamp;
    } own[] = {{33, 33, false, false, BGRA, 0, 3.6f, 4, 0, 3},
               {33, 33, false, false, BGRA, 0, 3.75f, 4, 0, 3},
               {33, 33, false, false, BGRA, 0, 3.8f, 4, 0, 3},
               {40, 40, false, false, BGRA, -.5f, 3.6f, 4, 0, 4},
               {40, 40, false, false, BGRA, -.5f, 3.8f, 4, 0, 4},
               {40, 20, false, false, BGRA, -.5f, 3.7f, 4, 0, 4},
               {20, 20, false, false, RGB565, -3.5f, .7f, 1, 0, 4},
               {33, 33, false, false, BGRA, -1.5f, 3.5f, 3, 0, 4},
               {33, 33, false, false, SRGB, 0, 3.6f, 4, 0, 3},
               {33, 33, false, false, BGRA, 0, 4, 4, 0, 3},
               {33, 33, false, true, BGRA, 0, 4, 4, 0, 3},
               {33, 33, false, false, BGRA, 0, 2.6f, 3, 7, 0},
               {33, 33, false, false, BGRA, 0, 3.4f, 3, 7, 0},
               {40, 40, false, false, BGRA, -.5f, 2.6f, 3, 3, 0},
               {48, 48, false, true, BGRA, 1, 0, 0, 39, 0},
               {48, 48, false, true, BGRA, 3.875f, 0, 0, 62, 0},
               {48, 48, false, true, BGRA, -3.875f, 0, 0, 0, 0},
               {48, 48, false, true, BGRA, -1, 1.5f, 1, 15, 2},
               {48, 48, false, true, SRGB, .5f, 0, 0, 35, 0},
               {48, 48, true, true, BGRA, 1, 0, 0, 31, 0}};
    d.width0 = d.height0 = 64;
    for (unsigned k = 0; k < ARRAY_SIZE(own); k++) {
        const unsigned filter = own[k].nearest ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
        const struct pipe_sampler_state s = {
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = filter,
            .mag_img_filter = filter,
            .min_mip_filter = own[k].blend ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
            .lod_bias = own[k].bias,
            .min_lod = own[k].min,
            /* past the first level, a half where MIN_LOD is one */
            .max_lod = own[k].clamp > 2u ? own[k].min + 1.0f : 1000.0f};
        struct pipe_resource n = *chain;
        const unsigned last = util_logbase2(own[k].width), wide = util_logbase2_ceil(own[k].width),
                       high = util_logbase2_ceil(own[k].height);
        n.width0 = own[k].width, n.height0 = own[k].height, n.last_level = (uint8_t)last;
        n.format = own[k].format;
        struct pipe_resource *r = screen.resource_create(&screen, &n);
        uint32_t word = 0;
        CHECK(r);
        capture_sampled(&c, r, &s, n.format, last, &t, &shadow);
        CHECK(shadow && (t.form.apron == SGX535_FS_APRON_CONTAINER) == own[k].nearest);
        if (t.lod_rebase != own[k].level || t.form.fractional_lod_clamp != own[k].clamp)
            fprintf(stderr, "own LOD %u: level %u for %u, clamp %u for %u\n", k, t.lod_rebase,
                    own[k].level, t.form.fractional_lod_clamp, own[k].clamp);
        CHECK((t.words[1] >> 16 & 15u) == wide - own[k].level &&
              (t.words[1] & 15u) == high - own[k].level && t.lod_rebase == own[k].level);
        CHECK(t.form.fractional_lod_clamp == own[k].clamp);
        CHECK(poulsback_fragment_texture_constant(&t, 1, SGX535_FS_CONSTANT_TEXTURE,
                                                  SGX535_FS_TEXTURE_EXPLICIT,
                                                  &word) == (own[k].clamp < 3u));
        if (own[k].clamp > 2u) { /* level 0 and no bias: MIN_LOD and the sampler's bias are USE's */
            CHECK((t.lod_words[1] >> 16 & 15u) == wide && (t.lod_words[0] >> 21 & 63u) == 31u);
            /* a half is GL's lower level, so the unit gets a LOD below it */
            const float hair = own[k].min == 3.5f ? 1.0f / 64.0f : 0.0f,
                        lod[3] = {own[k].bias, own[k].min - hair, own[k].min + 1.0f - hair};
            CHECK(!memcmp(t.lod, lod, sizeof(lod)));
            word = own[k].eighths << 21;
        }
        if ((word >> 21 & 63u) != own[k].eighths)
            fprintf(stderr, "own LOD %u: level %u, bias field %u for %u\n", k, t.lod_rebase,
                    word >> 21 & 63u, own[k].eighths);
        CHECK((word >> 21 & 63u) == own[k].eighths);
        /* the unit decodes the copy: no read of it asks for a decode's words */
        CHECK(t.form.decode == SGX535_FS_DECODE_NONE);
        poulsback_context_texture_units_release(&c);
        screen.resource_destroy(&screen, r);
    }
    /* A cube's words name level 0: both filters are the program's, and USE has the fraction under
     * NEAREST_MIPMAP_*. */
    d.target = PIPE_TEXTURE_CUBE, d.array_size = 6;
    struct pipe_resource *cube = screen.resource_create(&screen, &d);
    CHECK(cube);
    for (unsigned k = 0; k < 2; k++) {
        const struct pipe_sampler_state s = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                             .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .min_mip_filter = k ? PIPE_TEX_MIPFILTER_LINEAR
                                                                 : PIPE_TEX_MIPFILTER_NEAREST,
                                             .min_lod = .75f,
                                             .max_lod = 1000};
        capture_sampled(&c, cube, &s, d.format, 6, &t, &shadow);
        CHECK(!shadow && (t.words[1] & 15u) == 6u && !(t.words[0] >> 10 & 3u));
        CHECK(t.words[0] >> 12 & 3u && !t.form.padded_cube == k && t.form.padded_min == !k);
    }
    /* Clamps that leave one of two filters and, under a LINEAR mip filter, a part of level 1: a
     * padded cube and a chain in rows wrapped in USE have no form that blends it in. */
    static const struct {
        float min, max;
        bool mag_linear, rows, padded; /* the reads that draw */
    } parts[] = {{.25f, .5f, false, false, false},  {.6f, .8f, true, false, false},
                 {.25f, .75f, false, false, false}, {0, .5f, true, true, true},
                 {-1000, 0, false, true, true},     {1, 1, false, true, false}};
    d.width0 = d.height0 = 60, d.last_level = 5;
    struct pipe_resource *padded = screen.resource_create(&screen, &d);
    d = (struct pipe_resource){.target = PIPE_TEXTURE_2D,
                               .format = PIPE_FORMAT_B5G6R5_UNORM,
                               .width0 = 59,
                               .height0 = 33,
                               .depth0 = 1,
                               .array_size = 1,
                               .last_level = 5,
                               .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *rows = screen.resource_create(&screen, &d);
    CHECK(padded && rows);
    for (unsigned k = 0; k < 3u * ARRAY_SIZE(parts); k++) {
        const unsigned i = k / 3u,
                       wrap = k % 3u ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        const bool faces = k % 3u == 2u, mag = parts[i].mag_linear;
        const struct pipe_sampler_state s = {
            .wrap_s = wrap,
            .wrap_t = wrap,
            .wrap_r = wrap,
            .min_img_filter = mag ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = parts[i].min,
            .max_lod = parts[i].max};
        struct pipe_resource *r = faces ? padded : rows;
        const char *why = try_sampled(&c, r, &s, r->format, 5, &t, &shadow);
        /* the unit reads level 0 of a chain in rows clamped to its edges */
        CHECK(!why == (faces ? parts[i].padded : !(k % 3u) || parts[i].rows));
        CHECK(!why || i == 5 || strstr(why, "more than its words hold"));
    }
    /* Clamps that leave one of two filters where the copy, or words of whole levels, would read
     * others than GL's: refused, and the states beside them drawn, from the levels' own texels. */
    enum { CLAMP = PIPE_TEX_WRAP_CLAMP, REPEAT = PIPE_TEX_WRAP_REPEAT };
    enum { BORDER = PIPE_TEX_WRAP_CLAMP_TO_BORDER, EDGE = PIPE_TEX_WRAP_CLAMP_TO_EDGE };
    static const struct {
        uint8_t texture; /* the 64x64 one, the BGRA8 or the RGB565 chain in rows */
        bool copy;       /* the chain may have one */
        uint8_t wrap, min, mag;
        bool blend;
        float min_lod, bias, max_lod;
        bool refused;
        uint8_t level; /* the one that is read, or 0 */
        bool shadow;
    } left[] = {/* GL_CLAMP, which took the copy */
                {2, true, CLAMP, 0, 1, false, 1, 0, 1000, true, 0, false},
                {2, true, CLAMP, 0, 1, true, 1.5f, 0, 1.5f, true, 0, false},
                {2, true, CLAMP, 0, 1, false, 1.5f, 0, 1.5f, false, 1, false},
                {2, true, CLAMP, 0, 1, true, 2, 0, 2, false, 2, false},
                {1, true, CLAMP, 0, 1, true, 1.5f, 0, 1.5f, false, 0, false},
                {2, true, CLAMP, 0, 0, true, 1.5f, 0, 1000, false, 0, true},
                /* rows that USE wraps */
                {2, false, REPEAT, 1, 0, true, 1.5f, 0, 1.5f, true, 0, false},
                {2, false, REPEAT, 0, 1, true, 1, 0, 1.5f, true, 0, false},
                {2, false, REPEAT, 1, 0, true, 1, 0, 1, false, 1, false},
                {2, false, REPEAT, 1, 0, false, 1.5f, 0, 1.5f, false, 1, false},
                {2, false, REPEAT, 0, 0, true, 1.5f, 0, 1.5f, false, 1, false},
                {2, false, EDGE, 1, 0, true, 1.5f, 0, 1.5f, false, 1, false},
                {1, false, REPEAT, 1, 0, true, 1.5f, 0, 1.5f, false, 0, false},
                {2, true, REPEAT, 1, 0, true, 1.5f, 0, 2.5f, false, 0, true},
                {2, true, REPEAT, 1, 0, true, .25f, 0, .5f, true, 0, false},
                {1, true, REPEAT, 1, 0, true, .25f, 0, .5f, false, 0, false},
                /* a border under a LINEAR mip filter */
                {0, true, BORDER, 0, 1, true, 1.5f, 0, 1000, true, 0, false},
                {0, true, BORDER, 0, 1, true, 1, 0, 2.5f, true, 0, false},
                {0, true, BORDER, 0, 1, true, 2, 0, 1000, false, 0, false},
                {0, true, BORDER, 0, 1, true, 1, 0, 6.5f, false, 0, false},
                {0, true, BORDER, 0, 1, true, 6.5f, 0, 1000, false, 0, false},
                {0, true, BORDER, 0, 0, true, 1.5f, 0, 1000, false, 0, false},
                {0, true, REPEAT, 0, 1, true, 1.5f, 0, 1000, false, 0, false},
                {1, true, BORDER, 0, 1, true, 1.5f, 0, 1000, false, 0, false},
                /* and under a NEAREST one, whose words start a level early */
                {0, true, BORDER, 0, 1, false, 3.75f, 0, 1000, true, 0, false},
                {0, true, BORDER, 0, 1, false, 2.75f, -1, 1000, true, 0, false},
                {0, true, BORDER, 0, 1, false, 2.75f, 0, 1000, false, 0, false},
                {0, true, BORDER, 0, 0, false, 3.75f, 0, 1000, false, 0, false},
                {0, true, REPEAT, 0, 1, false, 3.75f, 0, 1000, false, 0, false}};
    struct pipe_resource *bare[2];
    for (unsigned k = 0; k < 2; k++) {
        d.format = k ? rows->format : chain->format;
        bare[k] = screen.resource_create(&screen, &d);
        CHECK(bare[k]);
        poulsback_resource_shadow_disqualify(bare[k]);
    }
    for (unsigned k = 0; k < 3u * ARRAY_SIZE(left); k++) {
        /* on both axes, then on one beside CLAMP_TO_EDGE */
        const unsigned i = k / 3u, wrap = left[i].wrap, level = left[i].level;
        struct pipe_resource *r = !left[i].texture        ? square
                                  : !left[i].copy         ? bare[left[i].texture - 1u]
                                  : left[i].texture == 1u ? chain
                                                          : rows;
        const struct pipe_sampler_state s = {
            .wrap_s = k % 3u == 1u ? EDGE : wrap,
            .wrap_t = k % 3u == 2u ? EDGE : wrap,
            .wrap_r = EDGE,
            .min_img_filter = left[i].min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = left[i].mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter =
                left[i].blend ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
            .lod_bias = left[i].bias,
            .min_lod = left[i].min_lod,
            .max_lod = left[i].max_lod};
        const char *why = try_sampled(&c, r, &s, r->format, r->last_level, &t, &shadow);
        CHECK(!why == !left[i].refused);
        CHECK(!why || strstr(why, "more than its words hold"));
        CHECK(why || shadow == left[i].shadow);
        CHECK(!level || (t.width == 59u >> level && t.height == 33u >> level));
    }
    /* A BGRA8 chain in rows without a copy names the level that clamps hold a read of two filters
     * at, but for a part of the next, for the reads inside control flow. */
    static const struct {
        float min, max;
        uint8_t held;
        bool alike; /* the filters */
        unsigned wrap;
    } holds[] = {{3, 3.5f, 4, false, EDGE},     {1, 1.9f, 2, false, EDGE},
                 {3, 3.5f, 0, true, EDGE},      {3, 4, 0, false, EDGE},
                 {3.25f, 3.5f, 0, false, EDGE}, {3, 3.5f, 0, false, REPEAT},
                 {3, 3.5f, 0, false, BORDER}};
    for (unsigned k = 0; k < 4u * ARRAY_SIZE(holds); k++) {
        const unsigned i = k / 4u;
        const bool min = k & 1u, mag = min == holds[i].alike;
        sampled_first = k >> 1 & 1u;
        const struct pipe_sampler_state s = {
            .wrap_s = holds[i].wrap,
            .wrap_t = EDGE,
            .wrap_r = EDGE,
            .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
            .lod_bias = -3,
            .min_lod = holds[i].min,
            .max_lod = holds[i].max};
        capture_sampled(&c, bare[0], &s, bare[0]->format, 5, &t, &shadow);
        CHECK(!shadow && t.form.stride_mip_linear && t.form.stride_spatial_linear == min);
        CHECK(t.form.stride_held == holds[i].held && t.form.stride_held < t.form.stride_levels);
        /* words and size of a level count from the view's first */
        if (holds[i].held) {
            const unsigned level = holds[i].held - 1u, w = 59u >> (level + sampled_first),
                           h = 33u >> (level + sampled_first);
            const float size[2] = {(float)w, (float)h};
            CHECK((t.level_words[level][0][1] >> 12 & 0xfffu) == w - 1u);
            CHECK(!memcmp(t.level_size[level], size, sizeof(size)));
            struct sgx535_texture_layout layout;
            CHECK(!poulsback_resource_texture(bare[0], &layout));
            CHECK(t.level_words[level][0][2] - t.level_words[0][0][2] ==
                  layout.level_offset[level + sampled_first] - layout.level_offset[sampled_first]);
            held_read(&t, sampled_first, level, min);
        }
    }
    sampled_first = 0;
    /* The clamps count from the view's first level: a MAX_LOD past its last one drops nothing, and
     * a chain in rows reads one level of it. */
    sampled_first = 1;
    for (unsigned k = 0; k < 4; k++) {
        const bool level = k & 1u;
        const struct pipe_sampler_state s = {
            .wrap_s = level ? PIPE_TEX_WRAP_CLAMP : PIPE_TEX_WRAP_CLAMP_TO_BORDER,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
            .min_mip_filter = level ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_LINEAR,
            .min_lod = 1,
            .max_lod = level ? 1
                       : k   ? 4.5f
                             : 5.5f};
        struct pipe_resource *r = level ? rows : square;
        const char *why = try_sampled(&c, r, &s, r->format, r->last_level, &t, &shadow);
        CHECK(!why == (k != 2) && !shadow && (!level || (t.width == 14 && t.height == 8)));
    }
    sampled_first = 0;
    /* A chain in rows that no memory is left to copy reads its own rows, as one without a copy: one
     * level, and never a level and a part of the next but clamped to its edges, where it drops the
     * part. */
    d = *rows;
    struct pipe_resource *full = screen.resource_create(&screen, &d);
    CHECK(full);
    for (unsigned k = 0; k < 16; k++) {
        const bool linear = k & 1u, blend = k & 2u, part = k & 4u, edge = k & 8u;
        const struct pipe_sampler_state s = {
            .wrap_s = edge ? EDGE : REPEAT,
            .wrap_t = edge ? EDGE : REPEAT,
            .wrap_r = EDGE,
            .min_img_filter = linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = linear ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
            .min_mip_filter = blend ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
            .min_lod = part ? 1.5f : 1,
            .max_lod = part ? 1.5f : 1};
        multi_create_refusals = 1000;
        const char *why = try_sampled(&c, full, &s, d.format, 5, &t, &shadow);
        multi_create_refusals = 0;
        CHECK(!why == (edge || !blend || !part));
        CHECK(!why || strstr(why, "more than its words hold"));
        CHECK(why || (!shadow && t.width == 29 && t.height == 16));
    }
    /* A refused GL_CLAMP leaves a chain in rows its container, and one read from its own level too;
     * equal nearest filters under GL_CLAMP keep drawing, also from the copy that a LINEAR filter
     * has resampled for good. */
    d = *rows;
    struct pipe_resource *held = screen.resource_create(&screen, &d);
    CHECK(held);
    static const struct {
        unsigned wrap, min, mag, mip;
        float least, most;
        bool draws, copy, container;
    } turns[] = {{PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST,
                  PIPE_TEX_MIPFILTER_LINEAR, 0, 1000, true, true, true},
                 {PIPE_TEX_WRAP_CLAMP, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR,
                  PIPE_TEX_MIPFILTER_NEAREST, 1, 1000, false, false, false},
                 {PIPE_TEX_WRAP_CLAMP, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR,
                  PIPE_TEX_MIPFILTER_LINEAR, 1.5f, 1.5f, false, false, false},
                 {PIPE_TEX_WRAP_CLAMP, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR,
                  PIPE_TEX_MIPFILTER_NEAREST, 5, 1000, true, false, false},
                 {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST,
                  PIPE_TEX_MIPFILTER_LINEAR, 0, 1000, true, true, true},
                 {PIPE_TEX_WRAP_CLAMP, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST,
                  PIPE_TEX_MIPFILTER_LINEAR, 0, 1000, true, true, true},
                 {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_LINEAR,
                  PIPE_TEX_MIPFILTER_LINEAR, 0, 1000, true, true, false},
                 {PIPE_TEX_WRAP_CLAMP, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST,
                  PIPE_TEX_MIPFILTER_LINEAR, 0, 1000, true, true, false}};
    for (unsigned k = 0; k < ARRAY_SIZE(turns); k++) {
        const struct pipe_sampler_state s = {.wrap_s = turns[k].wrap,
                                             .wrap_t = turns[k].wrap,
                                             .wrap_r = turns[k].wrap,
                                             .min_img_filter = turns[k].min,
                                             .mag_img_filter = turns[k].mag,
                                             .min_mip_filter = turns[k].mip,
                                             .min_lod = turns[k].least,
                                             .max_lod = turns[k].most};
        const char *why = try_sampled(&c, held, &s, held->format, 5, &t, &shadow);
        CHECK(!why == turns[k].draws && (!why || strstr(why, "more than its words hold")));
        CHECK(why || (shadow == turns[k].copy &&
                      (t.form.apron == SGX535_FS_APRON_CONTAINER) == turns[k].container));
    }
    /* RGBA32F of which MIN_LOD leaves the nearest filter: refused where the words start a level
     * early, but on a cube, whose LOD is USE's. The unit does not filter it: no words name LINEAR. */
    static const struct {
        float min, bias, max;
        bool refused;
    } wide[] = {{.75f, -3, 1000, true},  {.6f, -3, 1000, true},  {3.75f, 0, 1000, true},
                {2.75f, -1, 1000, true}, {.75f, 0, 1000, false}, {2.75f, 0, 1000, false},
                {1, -3, 1000, false},    {2.25f, 0, 1000, false}};
    struct pipe_resource *floats[3];
    for (unsigned k = 0; k < 3; k++) {
        d = (struct pipe_resource){.target = k == 0   ? PIPE_TEXTURE_2D
                                             : k == 1 ? PIPE_TEXTURE_3D
                                                      : PIPE_TEXTURE_CUBE,
                                   .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                   .width0 = 32,
                                   .height0 = 32,
                                   .depth0 = k == 1 ? 32 : 1,
                                   .array_size = k == 2 ? 6 : 1,
                                   .last_level = 5,
                                   .bind = PIPE_BIND_SAMPLER_VIEW};
        floats[k] = screen.resource_create(&screen, &d);
        CHECK(floats[k]);
    }
    for (unsigned k = 0; k < 12u * ARRAY_SIZE(wide); k++) {
        const unsigned i = k / 12u, way = k % 3u, wrap = k / 3u % 2u ? REPEAT : EDGE;
        const bool alike = k / 6u % 2u;
        const struct pipe_sampler_state s = {.wrap_s = wrap,
                                             .wrap_t = wrap,
                                             .wrap_r = wrap,
                                             .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                             .mag_img_filter = alike ? PIPE_TEX_FILTER_NEAREST
                                                                     : PIPE_TEX_FILTER_LINEAR,
                                             .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
                                             .lod_bias = wide[i].bias,
                                             .min_lod = wide[i].min,
                                             .max_lod = wide[i].max};
        const char *why = try_sampled(&c, floats[way], &s, d.format, 5, &t, &shadow);
        CHECK(!why == (alike || way == 2 || !wide[i].refused));
        CHECK(!why || strstr(why, "RGBA32F or a mipmapped texture"));
        CHECK(why || !(t.words[0] >> 10 & 15u));
        CHECK(way != 2 || t.form.padded_cube);
    }
    /* A view of a padded cube's first level has no other to start at. */
    for (unsigned k = 0; k < 2; k++) {
        const struct pipe_sampler_state s = {
            .wrap_s = EDGE,
            .wrap_t = EDGE,
            .wrap_r = EDGE,
            .min_img_filter = k ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = k ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
            .min_lod = .75f,
            .max_lod = 1000};
        capture_sampled(&c, padded, &s, padded->format, 0, &t, &shadow);
    }
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    for (unsigned k = 0; k < 3; k++)
        screen.resource_destroy(&screen, floats[k]);
    screen.resource_destroy(&screen, held);
    screen.resource_destroy(&screen, full);
    screen.resource_destroy(&screen, bare[1]);
    screen.resource_destroy(&screen, bare[0]);
    screen.resource_destroy(&screen, rows);
    screen.resource_destroy(&screen, padded);
    screen.resource_destroy(&screen, cube);
    screen.resource_destroy(&screen, square);
    screen.resource_destroy(&screen, gamma);
    screen.resource_destroy(&screen, one);
    screen.resource_destroy(&screen, chain);
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* Word 0 of an sRGB read that USE decodes: without GAMMA; nearest where USE takes the taps, with the
 * sampler's filters where USE decodes what the unit filtered (a padded cube). */
static void srgb_decode_words(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-srgb-decode", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    struct pipe_resource d = {.target = PIPE_TEXTURE_CUBE,
                              .format = PIPE_FORMAT_B8G8R8A8_SRGB,
                              .width0 = 60,
                              .height0 = 60,
                              .depth0 = 1,
                              .array_size = 6,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *cube = screen.resource_create(&screen, &d);
    d.target = PIPE_TEXTURE_2D, d.array_size = 1;
    struct pipe_resource *flat = screen.resource_create(&screen, &d);
    CHECK(cube && flat);
    for (unsigned k = 0; k < 8; k++) {
        const unsigned min = k & 1u, mag = k >> 1 & 1u;
        struct pipe_resource *r = k & 4u ? flat : cube;
        const struct pipe_sampler_state s = {
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .max_lod = 1000};
        struct poulsback_fragment_texture t;
        bool shadow;
        capture_sampled(&c, r, &s, d.format, 0, &t, &shadow);
        CHECK(!shadow && t.words[0] >> 27 & 1u);
        /* the 2D texture is decoded in USE under GL_LINEAR alone, in its own four taps */
        CHECK(t.form.decode ==
                  (r == cube || k == 7u ? SGX535_FS_DECODE_DEPENDENT : SGX535_FS_DECODE_NONE) &&
              t.form.decode_linear == (k == 7u));
        const uint32_t filters = k & 4u ? 0 : t.words[0] & 15u << 10;
        CHECK(k & 4u || filters == (min << 10 | mag << 12));
        CHECK(t.rows_bias == (k == 5u ? 1u : 0u)); /* 60 rows are 0.09 of a level short of 64 */
        for (uint32_t value = 0; value <= SGX535_FS_TEXTURE_EXPLICIT;
             value += SGX535_FS_TEXTURE_EXPLICIT) {
            uint32_t word;
            CHECK(poulsback_fragment_texture_constant(&t, 1, SGX535_FS_CONSTANT_TEXTURE_DECODE,
                                                      value, &word));
            /* an explicit LOD gets back what two filters over rows took off the bias */
            CHECK(word == ((t.words[0] & ~(1u << 27 | 15u << 10)) | filters) +
                              (value ? (uint32_t)t.rows_bias << 21 : 0u));
        }
    }
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, flat);
    screen.resource_destroy(&screen, cube);
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* GL's nearest mip level (GL 4.6 8.14.3) at a LAMBDA already clamped to MIN/MAX_LOD. */
static unsigned gl_nearest_level(float lambda, unsigned last)
{
    const unsigned d = lambda > 0.5f ? (unsigned)ceilf(lambda - 0.5f) : 0u;
    return MIN2(d, last);
}

/* The highest level MIPMAPCLAMP (DOUTT0 20:17, inclusive) lets the unit read from level 0 of a
 * chain of LEVELS: the field, or the chain's last level when the field counts the levels. */
static unsigned clamp_level(uint32_t word0, unsigned levels)
{
    return MIN2(word0 >> 17 & 15u, levels - 1u);
}

/* A POT 32x32 chain (BGRA8 and the packed 16-bit formats) of six levels, each one colour (level k: KEY[k]), viewed
 * from level 0 under a fractional MAX_LOD. NEAREST_MIPMAP_NEAREST: the unit's nearest level up to
 * the words' inclusive MIPMAPCLAMP is GL's nearest level of the clamped lambda, on either side of
 * the half-level boundary (1.5 keeps level 1, 1.6 reaches level 2). NEAREST_MIPMAP_LINEAR on
 * R5G6B5 under MAX_LOD 1.5: the fractional colour LOD form, its full-view words reaching level 2,
 * so GL's equal blend of levels 1 and 2 has both; the ordinary words keep their cap of 1. */
static void fractional_max_lod_levels(int fd)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B5G6R5_UNORM,
                                               PIPE_FORMAT_B5G5R5A1_UNORM,
                                               PIPE_FORMAT_B4G4R4A4_UNORM};
    static const uint32_t key[4][6] = {
        {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffff00u, 0xff00ffffu, 0xffff00ffu},
        {0xf800u, 0x07e0u, 0x001fu, 0xffe0u, 0x07ffu, 0xf81fu},
        {0xfc00u, 0x83e0u, 0x801fu, 0xffe0u, 0x83ffu, 0xfc1fu},
        {0xff00u, 0xf0f0u, 0xf00fu, 0xfff0u, 0xf0ffu, 0xff0fu}};
    static const float max_lod[] = {0.4f, 0.6f, 1.4f, 1.5f, 1.6f, 2.5f, 2.6f, 4.75f};
    static const unsigned expected_last[] = {0, 1, 1, 1, 2, 2, 3, 5};
    static const float lambda[] = {0.0f, 0.3f,  0.55f, 1.2f, 1.45f, 1.55f, 1.65f,
                                   2.2f, 2.55f, 2.7f,  3.4f, 4.6f,  9.0f};
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-fractional-max-lod", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++) {
        const struct pipe_resource d = {.target = PIPE_TEXTURE_2D,
                                        .format = formats[f],
                                        .width0 = 32,
                                        .height0 = 32,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .last_level = 5,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        const unsigned bytes = f ? 2u : 4u, bo = multi_next;
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&d, &layout) && layout.type == SGX535_TEXTYPE_2D &&
              layout.levels == 6);
        struct pipe_resource *r = screen.resource_create(&screen, &d);
        CHECK(r && multi_next == bo + 1u);
        const uint64_t va = GPU_VA + UINT64_C(0x400000) * (1u + bo);
        for (unsigned level = 0; level < 6; level++) {
            const struct pipe_box all = {.width = 32 >> level, .height = 32 >> level, .depth = 1};
            struct pipe_transfer *tr = NULL;
            uint8_t *map = c.base.texture_map(&c.base, r, level, PIPE_MAP_WRITE, &all, &tr);
            CHECK(map && tr);
            for (int y = 0; y < all.height; y++)
                for (int x = 0; x < all.width; x++)
                    memcpy(map + (size_t)y * tr->stride + (size_t)x * bytes, &key[f][level], bytes);
            c.base.texture_unmap(&c.base, tr);
        }
        /* the colour each level's words read: level k's first texel at the words' address
         * plus the layout's offset of level k */
        uint8_t *pages = mmap(NULL, multi_size[bo], PROT_READ, MAP_SHARED, multi_memory,
                              (off_t)multi_offset[bo]);
        CHECK(pages != MAP_FAILED);
        uint32_t colour[6];
        for (unsigned level = 0; level < 6; level++) {
            const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
            unsigned stride = 0;
            uintptr_t layer = 0;
            uint8_t *texel = poulsback_texture_staging(&layout, pages, level, &one, true, &stride,
                                                       &layer, NULL, 0);
            CHECK(texel);
            colour[level] = 0;
            memcpy(&colour[level], texel, bytes);
            free(texel);
            CHECK(colour[level] == key[f][level]);
        }
        for (unsigned m = 0; m < ARRAY_SIZE(max_lod); m++) {
            const struct pipe_sampler_state ss = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                  .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                  .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                  .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                  .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                  .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
                                                  .max_lod = max_lod[m]};
            struct poulsback_fragment_texture sample;
            bool shadow;
            capture_sampled(&c, r, &ss, formats[f], 5, &sample, &shadow);
            const unsigned cap = clamp_level(sample.words[0], 6);
            CHECK(!shadow && !sample.form.fractional_lod_clamp && sample.words[2] == va &&
                  (sample.words[0] >> 9 & 1u) == 0u && cap == expected_last[m]);
            for (unsigned k = 0; k < ARRAY_SIZE(lambda); k++) {
                const unsigned unit = MIN2(gl_nearest_level(lambda[k], 5), cap),
                               gl = gl_nearest_level(MIN2(lambda[k], max_lod[m]), 5);
                CHECK(colour[unit] == colour[gl]);
            }
        }
        /* NEAREST_MIPMAP_LINEAR under MAX_LOD 1.5 and minified lambda 3: GL blends 1 and 2 */
        const struct pipe_sampler_state blend = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                 .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                 .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                                 .max_lod = 1.5f};
        struct poulsback_fragment_texture sample;
        bool shadow;
        capture_sampled(&c, r, &blend, formats[f], 5, &sample, &shadow);
        float lod_min, lod_max;
        memcpy(&lod_min, &sample.lod[1], sizeof(float));
        memcpy(&lod_max, &sample.lod[2], sizeof(float));
        const float clamped = MIN2(3.0f, lod_max), weight = clamped - floorf(clamped);
        const unsigned low = (unsigned)floorf(clamped), high = low + 1u;
        CHECK(!shadow && sample.form.fractional_lod_clamp && lod_max == 1.5f && lod_min == 0.0f &&
              clamp_level(sample.words[0], 6) == 1u && (sample.lod_words[0] >> 9 & 1u) &&
              (sample.lod_words[0] >> 17 & 15u) == 6u && sample.lod_words[1] == sample.words[1] &&
              sample.lod_words[2] == va);
        /* both levels of the blend are inside the full-view words and contribute */
        CHECK(low == 1u && high == 2u && weight == 0.5f &&
              high <= clamp_level(sample.lod_words[0], 6) && colour[low] != colour[high]);
        if (f == 1) {
            /* the R5G6B5 blend: each channel half level 1's, half level 2's */
            static const uint8_t shift[3] = {11, 5, 0}, width[3] = {5, 6, 5};
            for (unsigned ch = 0; ch < 3; ch++) {
                const uint32_t mask = (1u << width[ch]) - 1u;
                const float a = (float)(colour[low] >> shift[ch] & mask) / (float)mask,
                            b = (float)(colour[high] >> shift[ch] & mask) / (float)mask,
                            mixed = a + (b - a) * weight;
                CHECK(fabsf(mixed - 0.5f * (a + b)) < 1e-6f && (a != b) == (mixed != a));
            }
        }
        munmap(pages, multi_size[bo]);
        pipe_resource_reference(&r, NULL);
    }
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

static int test_resample_pot(const struct sgx535_texture_layout *src_layout,
                             const void *src_storage, unsigned src_level,
                             const struct sgx535_texture_layout *dst_layout, void *dst_storage,
                             unsigned dst_level)
{
    void *dst = NULL;
    uint32_t stride = 0;
    const int ret = poulsback_texture_pot_level(src_layout, src_storage, src_level, dst_layout,
                                                dst_level, false, &dst, &stride);
    if (ret)
        return ret;
    const struct pipe_box box = {
        .width = (int)(dst_layout->width >> dst_level ? dst_layout->width >> dst_level : 1u),
        .height = (int)(dst_layout->height >> dst_level ? dst_layout->height >> dst_level : 1u),
        .depth = 1};
    const bool ok =
        poulsback_texture_write(dst_layout, dst_storage, dst_level, &box, dst, stride, 0);
    free(dst);
    return ok ? 0 : -EINVAL;
}

/* An sRGB chain of D's shape is read through the power-of-two copy that its UNORM twin takes, by
 * the same words but for GAMMA: the container under nearest filters, the resampled copy under a
 * linear one. Without a copy no read of it samples nearest instead of filtering. */
static void srgb_chain_copies(struct poulsback_context *c, const struct pipe_resource *d)
{
    static const enum pipe_format formats[2][2] = {
        {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_SRGB},
        {PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B8G8R8X8_SRGB}};
    /* min, mag, mip: the container first, since a filtered read resamples the copy for good */
    static const uint8_t filters[][3] = {
        {PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_MIPFILTER_LINEAR},
        {PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_LINEAR},
        {PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_NEAREST},
        {PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_MIPFILTER_NEAREST},
        {PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_NEAREST}};
    c->base.sampler_view_destroy = destroy_sampler_view;
    for (unsigned f = 0; f < 2; f++) {
        struct poulsback_fragment_texture twin[ARRAY_SIZE(filters)], t;
        struct pipe_sampler_state s = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                       .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .max_lod = 1000.0f};
        for (unsigned srgb = 0; srgb < 2; srgb++) {
            struct pipe_resource templ = *d;
            templ.format = formats[f][srgb];
            struct pipe_resource *r = c->base.screen->resource_create(c->base.screen, &templ);
            bool shadow;
            CHECK(r);
            for (unsigned k = 0; k < ARRAY_SIZE(filters); k++) {
                s.min_img_filter = filters[k][0], s.mag_img_filter = filters[k][1];
                s.min_mip_filter = filters[k][2];
                capture_sampled(c, r, &s, templ.format, d->last_level, &t, &shadow);
                CHECK(shadow && !t.form.linear && !t.form.stride_levels &&
                      (t.form.apron == SGX535_FS_APRON_CONTAINER) == !k);
                if (!srgb) {
                    twin[k] = t;
                    continue;
                }
                CHECK(t.words[0] == (twin[k].words[0] | UINT32_C(1) << 27) &&
                      t.words[1] == twin[k].words[1] &&
                      !memcmp(t.lod, twin[k].lod, sizeof(t.lod)) &&
                      !memcmp(t.form.wrap, twin[k].form.wrap, sizeof(t.form.wrap)) &&
                      t.form.container_unit_lod == twin[k].form.container_unit_lod &&
                      t.form.result == SGX535_FS_RESULT_U16X4 &&
                      t.form.decode == SGX535_FS_DECODE_NONE);
            }
            if (srgb) { /* a render into it takes the copy away */
                poulsback_resource_shadow_disqualify(r);
                s.min_img_filter = s.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
                s.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
                capture_sampled(c, r, &s, templ.format, d->last_level, &t, &shadow);
                CHECK(!shadow && t.form.stride_levels && t.form.decode_linear &&
                      t.form.decode == SGX535_FS_DECODE_ALWAYS);
            }
            pipe_resource_reference(&r, NULL);
        }
    }
}

static void npot_pot_resample_unit(int fd)
{
    struct sgx535_texture_layout src_l, dst_l;
    CHECK(sgx535_texture_layout_init(&src_l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 128,
                                     112, 1, 7, true) == SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_layout_init(&dst_l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 128,
                                     128, 1, 7, false) == SGX535_TEXTURE_OK);
    void *src = calloc(1, (size_t)src_l.size);
    void *dst = calloc(1, (size_t)dst_l.size);
    uint32_t *lin = malloc(128u * 112u * 4u);
    CHECK(src && dst && lin);
    for (uint32_t y = 0; y < 112; y++)
        for (uint32_t x = 0; x < 128; x++)
            lin[y * 128u + x] = 0xff000000u | (x << 16) | (y << 8) | ((x ^ y) & 0xffu);
    const struct pipe_box sbox = {.width = 128, .height = 112, .depth = 1};
    const struct pipe_box dbox = {.width = 128, .height = 128, .depth = 1};
    CHECK(poulsback_texture_write(&src_l, src, 0, &sbox, lin, 128u * 4u, 0));
    CHECK(!test_resample_pot(&src_l, src, 0, &dst_l, dst, 0));

    unsigned pstride = 0;
    uintptr_t player = 0;
    uint32_t *got =
        poulsback_texture_staging(&dst_l, dst, 0, &dbox, true, &pstride, &player, NULL, 0);
    CHECK(got);
    for (uint32_t dy = 0; dy < 128; dy++) {
        float sy_f = ((float)dy + 0.5f) * 112.0f / 128.0f - 0.5f;
        if (sy_f < 0.0f)
            sy_f = 0.0f;
        if (sy_f > 111.0f)
            sy_f = 111.0f;
        uint32_t y0 = (uint32_t)floorf(sy_f);
        uint32_t y1 = y0 + 1u < 112u ? y0 + 1u : 111u;
        float fy = sy_f - (float)y0;
        for (uint32_t x = 0; x < 128; x++) {
            uint32_t p0 = lin[y0 * 128u + x], p1 = lin[y1 * 128u + x];
            uint32_t g = got[dy * 128u + x];
            /* POT X-axis has zero horizontal blending: R channel = x must be bit-exact. */
            CHECK(((g >> 16) & 0xffu) == x);
            CHECK((g >> 24) == 0xffu);
            for (unsigned sh = 0; sh < 16; sh += 8) {
                float c0 = (float)((p0 >> sh) & 0xffu);
                float c1 = (float)((p1 >> sh) & 0xffu);
                int ref = (int)lrintf(c0 + (c1 - c0) * fy);
                int act = (int)((g >> sh) & 0xffu);
                CHECK(abs(act - ref) <= 1);
            }
        }
    }
    free(got);

    /* Error & format checks: U8 (1B), B5G6R5 (2B), R8G8B8A8 (4B), an encoded copy rejected. */
    struct sgx535_texture_layout dxt_l = dst_l;
    dxt_l.encoded = SGX535_TEXEL_DXT1;
    CHECK(test_resample_pot(&src_l, src, 0, &dxt_l, dst, 0) == -EINVAL);
    CHECK(test_resample_pot(NULL, src, 0, &dst_l, dst, 0) == -EINVAL);

    static const enum sgx535_texel_format odd_fmts[3] = {SGX535_TEXEL_U8, SGX535_TEXEL_B5G6R5_UNORM,
                                                         SGX535_TEXEL_R8G8B8A8_UNORM};
    static const uint32_t odd_fills[3] = {0xaau, 0x7beeu, 0x12345678u};
    for (unsigned fi = 0; fi < 3; fi++) {
        struct sgx535_texture_layout os, od;
        CHECK(sgx535_texture_layout_init(&os, SGX535_TEXTURE_2D, odd_fmts[fi], 3, 3, 1, 1, true) ==
              SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_layout_init(&od, SGX535_TEXTURE_2D, odd_fmts[fi], 4, 4, 1, 1, false) ==
              SGX535_TEXTURE_OK);
        void *sbuf = calloc(1, (size_t)os.size);
        void *dbuf = calloc(1, (size_t)od.size);
        uint8_t *sfill = calloc(9, os.element_bytes);
        CHECK(sbuf && dbuf && sfill);
        for (unsigned i = 0; i < 9; i++)
            for (unsigned b = 0; b < os.element_bytes; b++)
                sfill[i * os.element_bytes + b] = (uint8_t)(odd_fills[fi] >> (b * 8u));
        const struct pipe_box ob3 = {.width = 3, .height = 3, .depth = 1};
        const struct pipe_box ob4 = {.width = 4, .height = 4, .depth = 1};
        CHECK(poulsback_texture_write(&os, sbuf, 0, &ob3, sfill, 3u * os.element_bytes, 0));
        CHECK(!test_resample_pot(&os, sbuf, 0, &od, dbuf, 0));
        unsigned rstride = 0;
        uintptr_t rlayer = 0;
        uint8_t *rgot =
            poulsback_texture_staging(&od, dbuf, 0, &ob4, true, &rstride, &rlayer, NULL, 0);
        CHECK(rgot);
        for (unsigned i = 0; i < 16; i++)
            for (unsigned b = 0; b < os.element_bytes; b++)
                CHECK(rgot[i * os.element_bytes + b] == (uint8_t)(odd_fills[fi] >> (b * 8u)));
        free(rgot);
        free(sfill);
        free(dbuf);
        free(sbuf);
    }

    free(lin);
    free(dst);
    free(src);

    /* Verify framebuffer() disqualifies an eligible NPOT mipmapped texture cleanly. */
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    const struct pipe_resource td = {.target = PIPE_TEXTURE_2D,
                                     .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                     .width0 = 128,
                                     .height0 = 112,
                                     .depth0 = 1,
                                     .array_size = 1,
                                     .last_level = 7,
                                     .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    multi_memory = memfd_create("poulsback-npot-fbo", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &td);
    CHECK(r);
    struct poulsback_context c = {.base = {.screen = &screen}};
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    struct sgx535_texture_layout pot_l;
    struct poulsback_ws_image *pot_img = NULL;
    uint64_t pot_gen = 0;
    CHECK(!poulsback_resource_pot_acquire(r, &pot_l, &pot_gen, &pot_img) && pot_img && pot_gen);
    CHECK(!poulsback_ws_image_unref(pot_img));

    const struct pipe_framebuffer_state fb = {
        .width = 128, .height = 112, .nr_cbufs = 1, .cbufs = {{.texture = r, .format = r->format}}};
    c.base.set_framebuffer_state(&c.base, &fb);
    pot_img = NULL;
    CHECK(poulsback_resource_pot_acquire(r, &pot_l, &pot_gen, &pot_img) == -EOPNOTSUPP &&
          !pot_img && !pot_gen);
    const struct pipe_framebuffer_state empty = {0};
    c.base.set_framebuffer_state(&c.base, &empty);
    pipe_resource_reference(&r, NULL);

    /* 100x60 -> 128x64: unaligned layout size ((size & 127) == 64), tail level 7 populated from
     * level 6, dirty level 6 updates tail level 7, and vertex-stage capture stays refused. */
    struct poulsback_context vc = {.base = {.screen = &screen}};
    poulsback_resource_context_init(&vc.base);
    poulsback_context_state_init(&vc);
    CHECK(!poulsback_sampler_bank_create(&vc.base, &vc.samplers));
    const struct pipe_resource t100 = {.target = PIPE_TEXTURE_2D,
                                       .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                       .width0 = 100,
                                       .height0 = 60,
                                       .depth0 = 1,
                                       .array_size = 1,
                                       .last_level = 6,
                                       .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *r100 = screen.resource_create(&screen, &t100);
    struct pipe_transfer *tr100 = NULL;
    const struct pipe_box bx1 = {.width = 1, .height = 1, .depth = 1};
    uint32_t *p6 = vc.base.texture_map(&vc.base, r100, 6, PIPE_MAP_WRITE, &bx1, &tr100);
    CHECK(r100 && p6 && tr100);
    *p6 = 0xff334455u;
    vc.base.texture_unmap(&vc.base, tr100);
    const uint64_t bo_before = multi_next;
    CHECK(!poulsback_resource_pot_acquire(r100, &pot_l, &pot_gen, &pot_img) && pot_img &&
          (pot_l.size & 127u) == 64u && pot_l.levels == 8u && multi_next == bo_before + 1u);
    CHECK(!poulsback_ws_image_unref(pot_img));
    CHECK((multi_size[bo_before] & 127u) == 0 && multi_size[bo_before] >= pot_l.size);
    uint8_t *tail_map = mmap(NULL, multi_size[bo_before], PROT_READ, MAP_SHARED, multi_memory,
                             (off_t)multi_offset[bo_before]);
    CHECK(tail_map != MAP_FAILED);
    unsigned tstride = 0;
    uintptr_t tlayer = 0;
    uint32_t *tpx =
        poulsback_texture_staging(&pot_l, tail_map, 7, &bx1, true, &tstride, &tlayer, NULL, 0);
    CHECK(tpx && *tpx == 0xff334455u);
    free(tpx);

    p6 = vc.base.texture_map(&vc.base, r100, 6, PIPE_MAP_WRITE, &bx1, &tr100);
    CHECK(p6 && tr100);
    *p6 = 0xff667788u;
    vc.base.texture_unmap(&vc.base, tr100);
    CHECK(!poulsback_resource_pot_acquire(r100, &pot_l, &pot_gen, &pot_img) && pot_img);
    CHECK(!poulsback_ws_image_unref(pot_img));
    munmap(tail_map, multi_size[bo_before]);
    /* the changed texture's shadow is a BO of its own, which later changes write in place */
    const unsigned changed_bo = (unsigned)bo_before + 1u;
    CHECK(multi_next == changed_bo + 1u);
    tail_map = multi_pages(changed_bo);
    tpx = poulsback_texture_staging(&pot_l, tail_map, 7, &bx1, true, &tstride, &tlayer, NULL, 0);
    CHECK(tpx && *tpx == 0xff667788u);
    free(tpx);

    const struct pipe_sampler_state mip_lin = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR,
                                               .max_lod = 6.0f};
    const struct pipe_sampler_view v100_desc = {.target = PIPE_TEXTURE_2D,
                                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                .u.tex = {.first_level = 0, .last_level = 6},
                                                .swizzle_r = PIPE_SWIZZLE_X,
                                                .swizzle_g = PIPE_SWIZZLE_Y,
                                                .swizzle_b = PIPE_SWIZZLE_Z,
                                                .swizzle_a = PIPE_SWIZZLE_W};
    void *vs_state = NULL;
    struct pipe_sampler_view *v100 = NULL;
    struct poulsback_texture_capture vcap = {0};
    struct poulsback_fragment_texture vsample = {0};
    const char *vwhy = NULL;
    CHECK(!poulsback_sampler_state_create(vc.samplers, &mip_lin, &vs_state));
    CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, &vs_state));
    CHECK(!poulsback_sampler_view_create(vc.samplers, r100, &v100_desc, &v100));
    CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, 0, &v100));
    /* a vertex unit reads the chain as the fragment stage's form names it: its seven stride
     * levels, each bilinear in USE, blended by GL's LINEAR mip filter made in USE */
    {
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
        CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_VERTEX, 1, 0, &vsample, &vwhy,
                                                  &vcap) &&
              !vcap.shadow[0] && vsample.form.stride_mip_linear);
        poulsback_vertex_forms(1u, &vsample, forms);
        CHECK(forms[0].expand && forms[0].levels == 7u && forms[0].mip == 2u &&
              forms[0].min_linear && forms[0].mag_linear &&
              forms[0].wrap[0] == SGX535_VERTEX_WRAP_REPEAT &&
              forms[0].wrap[1] == SGX535_VERTEX_WRAP_REPEAT);
    }
    CHECK(!poulsback_context_texture_capture_release(&vcap));
    CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&v100, NULL);
    CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(vc.samplers, vs_state));

    /* copy_region() into an NPOT dst marks dst_level dirty and rebuilds the POT
     * shadow with updated texels (st moves levels into a texture that gained more). */
    struct pipe_resource *r100_src = screen.resource_create(&screen, &t100);
    CHECK(r100_src);
    struct pipe_transfer *tr_src = NULL;
    void *m_src = vc.base.texture_map(&vc.base, r100_src, 6, PIPE_MAP_WRITE, &bx1, &tr_src);
    CHECK(m_src && tr_src);
    *(uint32_t *)m_src = 0xffaabbccu;
    vc.base.texture_unmap(&vc.base, tr_src);
    struct poulsback_slab_stats st_before = {0}, st_after = {0};
    poulsback_resource_buffer_counts(&screen, &st_before);
    vc.base.resource_copy_region(&vc.base, r100, 6, 0, 0, 0, r100_src, 6, &bx1);
    pot_img = NULL;
    CHECK(!poulsback_resource_pot_acquire(r100, &pot_l, &pot_gen, &pot_img) && pot_img);
    poulsback_resource_buffer_counts(&screen, &st_after);
    CHECK(st_after.pot_hits == st_before.pot_hits + 1u);
    CHECK(st_after.pot_rebuilds == st_before.pot_rebuilds + 1u);
    {
        uint32_t *tpx6 =
            poulsback_texture_staging(&pot_l, tail_map, 6, &bx1, true, &tstride, &tlayer, NULL, 0);
        uint32_t *tpx7 =
            poulsback_texture_staging(&pot_l, tail_map, 7, &bx1, true, &tstride, &tlayer, NULL, 0);
        CHECK(tpx6 && *tpx6 == 0xffaabbccu);
        CHECK(tpx7 && *tpx7 == 0xffaabbccu);
        free(tpx6);
        free(tpx7);
    }
    munmap(tail_map, multi_size[changed_bo]);
    CHECK(!poulsback_ws_image_unref(pot_img));
    pipe_resource_reference(&r100_src, NULL);
    pipe_resource_reference(&r100, NULL);

    {
        /* 1-level 2D POT linear/stride surface with REPEAT/MIRROR_REPEAT promotes to a twiddled
         * POT shadow for HW repeat/bilinear sampling in either stage, while CLAMP_TO_EDGE stays on
         * stride and 1-level NPOT stays refused by pot_acquire. */
        const struct pipe_resource tpot1 = {.target = PIPE_TEXTURE_2D,
                                            .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                            .width0 = 32,
                                            .height0 = 32,
                                            .depth0 = 1,
                                            .array_size = 1,
                                            .last_level = 0,
                                            .bind = PIPE_BIND_SAMPLER_VIEW};
        struct pipe_resource *rpot1 = screen.resource_create(&screen, &tpot1);
        struct pipe_resource *rpot1_src = screen.resource_create(&screen, &tpot1);
        CHECK(rpot1 && rpot1_src);
        vc.base.sampler_view_destroy = destroy_sampler_view;
        uint32_t *pm = vc.base.texture_map(&vc.base, rpot1, 0, PIPE_MAP_WRITE, &bx1, &tr100);
        CHECK(pm && tr100);
        *pm = 0xff123456u;
        vc.base.texture_unmap(&vc.base, tr100);

        const struct pipe_sampler_state s_rep = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                                 .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                                 .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                 .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                 .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                                 .max_lod = 1000};
        const struct pipe_sampler_state s_clamp = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                   .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                   .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
        void *st_rep = NULL, *st_clamp = NULL;
        struct pipe_sampler_view *v_pot1 = NULL;
        const struct pipe_sampler_view v_desc = {.target = PIPE_TEXTURE_2D,
                                                 .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                                 .swizzle_r = PIPE_SWIZZLE_X,
                                                 .swizzle_g = PIPE_SWIZZLE_Y,
                                                 .swizzle_b = PIPE_SWIZZLE_Z,
                                                 .swizzle_a = PIPE_SWIZZLE_1};
        CHECK(!poulsback_sampler_state_create(vc.samplers, &s_rep, &st_rep));
        CHECK(!poulsback_sampler_state_create(vc.samplers, &s_clamp, &st_clamp));
        CHECK(!poulsback_sampler_view_create(vc.samplers, rpot1, &v_desc, &v_pot1));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &v_pot1));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st_rep));

        struct poulsback_texture_capture fcap1 = {0};
        struct poulsback_fragment_texture ftex1[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        const char *fwhy1 = NULL;
        const uint64_t bo1 = multi_next;
        CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, ftex1, &fwhy1,
                                                  &fcap1) &&
              fcap1.shadow[0] && !ftex1[0].form.linear && fcap1.shadow_gen[0]);
        /* A vertex unit has no USE-side wrap: it reads the same shadow under the same words, as a
         * draw captures it (the fragment units first, one hold of the shadow). The words are the
         * absolute ones of a one-level twiddled 2D: DOUTT0 bias 0 (DADJUST 31), MIPMAPCLAMP 15 (no
         * mipmapping), mag/min filter (each its own), no mip filter, U/V REPEAT (0) or FLIP (1),
         * R 0; DOUTT1 type 2D (0), B8G8R8A8 (12), log2 sizes 5 and 5; DOUTT2 the shadow's address.
         * On the vertex unit MIPMAPCLAMP 15 on a 2D target, and a replace LOD above 0 against it,
         * are new there. */
        static const struct {
            unsigned wrap, min, mag;
            uint32_t word0;
        } vreads[] = {
            {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_LINEAR, 0x03fe1400u},
            {PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_LINEAR,
             0x03fe1448u},
            {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST, 0x03fe0000u},
            {PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_NEAREST,
             0x03fe0048u},
            {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR, 0x03fe1000u},
            {PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_FILTER_LINEAR, PIPE_TEX_FILTER_NEAREST,
             0x03fe0448u},
        };
        const uint32_t shadow_va = (uint32_t)(GPU_VA + UINT64_C(0x400000) * (1u + bo1));
        CHECK(ftex1[0].words[0] == vreads[0].word0 && ftex1[0].words[1] == 0x0c050005u &&
              ftex1[0].words[2] == shadow_va);
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, 0, &v_pot1));
        for (unsigned k = 0; k < ARRAY_SIZE(vreads); k++) {
            const struct pipe_sampler_state s_vs = {.wrap_s = vreads[k].wrap,
                                                    .wrap_t = vreads[k].wrap,
                                                    .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                    .min_img_filter = vreads[k].min,
                                                    .mag_img_filter = vreads[k].mag,
                                                    .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                                    .max_lod = 1000.0f};
            void *st_vs = NULL;
            struct poulsback_texture_capture vcap1 = {0};
            struct poulsback_fragment_texture vtex1[SGX535_VERTEX_SAMPLERS] = {{{0}}},
                                              ftex2[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
            const char *vwhy1 = NULL;
            CHECK(!poulsback_sampler_state_create(vc.samplers, &s_vs, &st_vs));
            CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, &st_vs));
            CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, ftex2,
                                                      &vwhy1, &vcap1) &&
                  !poulsback_context_textures_capture(&vc, MESA_SHADER_VERTEX, 1u, 0, vtex1, &vwhy1,
                                                      &vcap1));
            CHECK(vcap1.count == 1 && vcap1.resource[0] == rpot1 && vcap1.shadow[0] &&
                  vcap1.image[0] == fcap1.image[0] && vcap1.shadow_gen[0] == fcap1.shadow_gen[0]);
            CHECK(vtex1[0].words[0] == vreads[k].word0 && vtex1[0].words[1] == 0x0c050005u &&
                  vtex1[0].words[2] == shadow_va);
            CHECK(!vtex1[0].form.linear && !vtex1[0].form.wrap[0] && !vtex1[0].form.wrap[1] &&
                  vtex1[0].form.result == SGX535_FS_RESULT_U8X4 && !vtex1[0].lod_cutoff);
            CHECK(k || !memcmp(vtex1[0].words, ftex1[0].words, sizeof(vtex1[0].words)));
            CHECK(!poulsback_context_texture_capture_release(&vcap1));
            CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 1, NULL));
            CHECK(!poulsback_sampler_state_delete(vc.samplers, st_vs));
        }
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_VERTEX, 0, 0, 1, NULL));
        CHECK(!poulsback_context_texture_capture_release(&fcap1));
        uint8_t *pot1_map = mmap(NULL, multi_size[bo1], PROT_READ, MAP_SHARED, multi_memory,
                                 (off_t)multi_offset[bo1]);
        CHECK(pot1_map != MAP_FAILED);
        CHECK(!poulsback_resource_pot_acquire(rpot1, &pot_l, &pot_gen, &pot_img) && pot_img);
        unsigned ps1 = 0;
        uintptr_t pl1 = 0;
        uint32_t *ppx =
            poulsback_texture_staging(&pot_l, pot1_map, 0, &bx1, true, &ps1, &pl1, NULL, 0);
        CHECK(ppx && (*ppx | 0xff000000u) == 0xff123456u);
        free(ppx);
        CHECK(!poulsback_ws_image_unref(pot_img));

        /* CLAMP_TO_EDGE on 1-level POT keeps HW stride without POT shadow. */
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st_clamp));
        memset(&fcap1, 0, sizeof(fcap1));
        CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, ftex1, &fwhy1,
                                                  &fcap1) &&
              !fcap1.shadow[0] && !ftex1[0].form.linear && !ftex1[0].form.wrap[0] &&
              !ftex1[0].form.wrap[1]);
        CHECK(!poulsback_context_texture_capture_release(&fcap1));

        /* copy_region into level 0 marks POT shadow dirty and rebuilds on next acquire. */
        uint32_t *pms = vc.base.texture_map(&vc.base, rpot1_src, 0, PIPE_MAP_WRITE, &bx1, &tr100);
        CHECK(pms && tr100);
        *pms = 0xff789abcu;
        vc.base.texture_unmap(&vc.base, tr100);
        struct poulsback_slab_stats s_before = {0}, s_after = {0};
        poulsback_resource_buffer_counts(&screen, &s_before);
        vc.base.resource_copy_region(&vc.base, rpot1, 0, 0, 0, 0, rpot1_src, 0, &bx1);
        pot_img = NULL;
        CHECK(!poulsback_resource_pot_acquire(rpot1, &pot_l, &pot_gen, &pot_img) && pot_img);
        poulsback_resource_buffer_counts(&screen, &s_after);
        CHECK(s_after.pot_rebuilds == s_before.pot_rebuilds + 1u);
        munmap(pot1_map, multi_size[bo1]);
        pot1_map = multi_pages(multi_next - 1u); /* the changed texture's shadow */
        ppx = poulsback_texture_staging(&pot_l, pot1_map, 0, &bx1, true, &ps1, &pl1, NULL, 0);
        CHECK(ppx && (*ppx | 0xff000000u) == 0xff789abcu);
        free(ppx);
        CHECK(!poulsback_ws_image_unref(pot_img));
        munmap(pot1_map, multi_size[multi_next - 1u]);

        /* 1-level NPOT (30x32) stays refused by pot_acquire. */
        struct pipe_resource tnpot1 = tpot1;
        tnpot1.width0 = 30;
        struct pipe_resource *rnpot1 = screen.resource_create(&screen, &tnpot1);
        CHECK(rnpot1);
        pot_img = NULL;
        CHECK(poulsback_resource_pot_acquire(rnpot1, &pot_l, &pot_gen, &pot_img) == -EOPNOTSUPP &&
              !pot_img);
        pipe_resource_reference(&rnpot1, NULL);

        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&v_pot1, NULL);
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, st_rep));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, st_clamp));

        /* A 16-bit texture of one level has stride rows of its own (st asks for a render target):
         * the same shadow, each filter its own. */
        for (unsigned k = 0; k < 4; k++) {
            struct pipe_resource t565 = tpot1;
            struct pipe_sampler_state s565 = s_rep;
            struct pipe_sampler_view d565 = v_desc, *v565 = NULL;
            struct poulsback_fragment_texture ftex565[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
            struct poulsback_texture_capture cap565 = {0};
            struct sgx535_texture_layout l565;
            const char *why565 = NULL;
            void *st565 = NULL;
            t565.format = d565.format = PIPE_FORMAT_B5G6R5_UNORM;
            t565.bind |= PIPE_BIND_RENDER_TARGET;
            struct pipe_resource *r565 = screen.resource_create(&screen, &t565);
            CHECK(r565 && !poulsback_resource_texture(r565, &l565) &&
                  l565.type == SGX535_TEXTYPE_STRIDE);
            s565.min_img_filter = k & 1u ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
            s565.mag_img_filter = k & 2u ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
            CHECK(!poulsback_sampler_state_create(vc.samplers, &s565, &st565));
            CHECK(!poulsback_sampler_view_create(vc.samplers, r565, &d565, &v565));
            CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &v565));
            CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st565));
            CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, ftex565,
                                                      &why565, &cap565) &&
                  cap565.shadow[0] && !ftex565[0].form.linear && !ftex565[0].form.wrap[0] &&
                  !ftex565[0].form.wrap[1]);
            CHECK((ftex565[0].words[0] & 0x3c00u) == ((k & 2u) << 11 | (k & 1u) << 10) &&
                  ftex565[0].words[1] >> 29 == SGX535_TEXTYPE_2D);
            CHECK(!poulsback_context_texture_capture_release(&cap565));
            CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
            CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
            CHECK(!poulsback_sampler_state_delete(vc.samplers, st565));
            pipe_sampler_view_reference(&v565, NULL);
            pipe_resource_reference(&r565, NULL);
        }
        pipe_resource_reference(&rpot1_src, NULL);
        pipe_resource_reference(&rpot1, NULL);
    }

    srgb_chain_copies(&vc, &t100);
    poulsback_context_texture_units_release(&vc);
    CHECK(!poulsback_sampler_bank_close(vc.samplers) &&
          !poulsback_sampler_bank_destroy(vc.samplers));
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* The container shadow of an NPOT chain holds each level unscaled in the top-left
 * corner of its power-of-two level, its last column and row repeated; a nearest read at c*N/P
 * (the APRON map: plus 1/128 texel where USE wraps the axis) returns GL's texel floor(c*N_k) at
 * every level k <= v2(N), where N_k = N >> k is that level's exact ratio, and may not above it
 * (docs/internals/mesa/resources.md). */
static void npot_container_unit(void)
{
    static const uint32_t sizes[][2] = {{96, 80}, {24, 40}, {100, 36}, {3, 5}};
    unsigned above_differs = 0;
    for (unsigned si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        const uint32_t n[2] = {sizes[si][0], sizes[si][1]};
        uint32_t p[2] = {1u, 1u}, last = 0;
        for (unsigned a = 0; a < 2; a++)
            while (p[a] < n[a])
                p[a] <<= 1;
        while ((MAX2(n[0], n[1]) >> (last + 1u)) != 0u)
            last++;
        unsigned plast = 0;
        while ((MAX2(p[0], p[1]) >> (plast + 1u)) != 0u)
            plast++;
        struct sgx535_texture_layout src_l, dst_l;
        CHECK(sgx535_texture_layout_init(&src_l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                         n[0], n[1], 1, last, true) == SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_layout_init(&dst_l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                         p[0], p[1], 1, plast, false) == SGX535_TEXTURE_OK);
        void *src = calloc(1, (size_t)src_l.size);
        void *dst = calloc(1, (size_t)dst_l.size);
        uint32_t *lin = malloc((size_t)n[0] * n[1] * 4u);
        CHECK(src && dst && lin);
        /* R = x, G = y, B = level: every texel of every level distinct */
        for (unsigned lv = 0; lv <= last; lv++) {
            const uint32_t w = MAX2(n[0] >> lv, 1u), h = MAX2(n[1] >> lv, 1u);
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++)
                    lin[y * w + x] = 0xff000000u | x << 16 | y << 8 | lv;
            const struct pipe_box box = {.width = (int)w, .height = (int)h, .depth = 1};
            CHECK(poulsback_texture_write(&src_l, src, lv, &box, lin, w * 4u, 0));
        }
        for (unsigned lv = 0; lv <= plast; lv++) {
            const unsigned slv = MIN2(lv, last);
            const uint32_t sw = MAX2(n[0] >> slv, 1u), sh = MAX2(n[1] >> slv, 1u);
            const uint32_t dw = MAX2(p[0] >> lv, 1u), dh = MAX2(p[1] >> lv, 1u);
            void *level = NULL;
            uint32_t stride = 0;
            CHECK(
                !poulsback_texture_pot_level(&src_l, src, slv, &dst_l, lv, true, &level, &stride));
            const struct pipe_box box = {.width = (int)dw, .height = (int)dh, .depth = 1};
            CHECK(level && poulsback_texture_write(&dst_l, dst, lv, &box, level, stride, 0));
            free(level);
            unsigned pstride = 0;
            uintptr_t player = 0;
            uint32_t *got =
                poulsback_texture_staging(&dst_l, dst, lv, &box, true, &pstride, &player, NULL, 0);
            CHECK(got);
            for (uint32_t y = 0; y < dh; y++)
                for (uint32_t x = 0; x < dw; x++)
                    CHECK(got[y * (pstride / 4u) + x] ==
                          (0xff000000u | MIN2(x, sw - 1u) << 16 | MIN2(y, sh - 1u) << 8 | slv));
            /* the read model, per axis: GL's nearest texel against the container's (levels past
             * the chain's last are never read) */
            for (unsigned a = 0; a < 2 && lv <= last; a++) {
                const uint32_t nk = MAX2(n[a] >> lv, 1u), pk = MAX2(p[a] >> lv, 1u);
                const bool exact = lv <= (unsigned)__builtin_ctz(n[a]);
                for (unsigned wrapped = 0; wrapped < 2; wrapped++) {
                    unsigned differs = 0;
                    for (unsigned i = 0; i < 4096u; i++) {
                        const float c = ((float)i + 0.5f) / 4096.0f;
                        const uint32_t gl = MIN2((uint32_t)floorf(c * (float)nk), nk - 1u);
                        const float coord = c * (float)n[a] / (float)p[a] +
                                            (wrapped ? 1.0f / 128.0f / (float)p[a] : 0.0f);
                        const uint32_t texel = MIN2((uint32_t)floorf(coord * (float)pk), pk - 1u);
                        /* a texel past the level's own repeats its edge */
                        const uint32_t read = MIN2(texel, nk - 1u);
                        /* 1/128 texel of a wrapped axis moves a read only within that distance
                         * of GL's next texel: not a sample of this grid */
                        const float into = c * (float)nk - floorf(c * (float)nk);
                        if (read != gl && !(wrapped && into > 1.0f - 1.0f / 64.0f))
                            differs++;
                    }
                    if (exact)
                        CHECK(!differs);
                    else
                        above_differs += differs;
                }
            }
            free(got);
        }
        free(lin);
        free(src);
        free(dst);
    }
    /* the bound is real: some level above v2(N) reads another texel than GL's */
    CHECK(above_differs);
    /* the contract of the resample function */
    struct sgx535_texture_layout l;
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 4, 4, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    void *out = NULL;
    uint32_t stride = 0;
    CHECK(poulsback_texture_pot_level(NULL, &l, 0, &l, 0, true, &out, &stride) == -EINVAL);
    CHECK(poulsback_texture_pot_level(&l, &l, 1, &l, 0, true, &out, &stride) == -EINVAL);
}

/* A one-level BGRA stride image of a side that is not a power of two: its apron
 * copy is (w + 2) x (h + 2) stride texels, rows of align((w + 2) * 4, 128) B, every border texel
 * the wrapped neighbour (GL REPEAT), for 3x5, 33x17, 100x60 and 2046x2; a REPEAT + LINEAR unit
 * reads it with the unit's words (DOUTT1 (w + 1) << 12 | (h + 1)), MIRRORED_REPEAT keeps the
 * image with the unit filtering, and a second rebuild right after the previous drops the apron
 * for good (the USE filter again). */
static void apron_shadow(int fd)
{
    static const unsigned sizes[][2] = {{3, 5}, {33, 17}, {100, 60}, {2046, 2}};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    multi_memory = memfd_create("poulsback-apron", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context vc = {.base = {.screen = &screen}};
    poulsback_resource_context_init(&vc.base);
    poulsback_context_state_init(&vc);
    CHECK(!poulsback_sampler_bank_create(&vc.base, &vc.samplers));
    for (unsigned z = 0; z < ARRAY_SIZE(sizes); z++) {
        const uint32_t w = sizes[z][0], h = sizes[z][1];
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = w,
                                        .height0 = h,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        struct pipe_resource *r = screen.resource_create(&screen, &t);
        struct pipe_transfer *tr = NULL;
        const struct pipe_box all = {.width = (int)w, .height = (int)h, .depth = 1};
        uint8_t *m = vc.base.texture_map(&vc.base, r, 0, PIPE_MAP_WRITE, &all, &tr);
        CHECK(r && m && tr);
        for (uint32_t y = 0; m && y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t v = 0xff000000u | (x & 0xfffu) << 12 | y;
                memcpy(m + (size_t)y * tr->stride + (size_t)x * 4u, &v, 4);
            }
        vc.base.texture_unmap(&vc.base, tr);
        struct sgx535_texture_layout l;
        struct poulsback_ws_image *img = NULL;
        uint64_t gen = 0;
        const unsigned bo = multi_next;
        CHECK(poulsback_resource_pot_acquire(r, &l, &gen, &img) == -EOPNOTSUPP && !img);
        CHECK(!poulsback_resource_apron_acquire(r, &l, &gen, &img) && img && gen &&
              multi_next == bo + 1u);
        CHECK(l.type == SGX535_TEXTYPE_STRIDE && l.levels == 1u && l.width == w + 2u &&
              l.height == h + 2u && l.level_pitch[0] == ((w + 2u) * 4u + 127u) / 128u * 128u);
        uint8_t *map = mmap(NULL, multi_size[bo], PROT_READ, MAP_SHARED, multi_memory,
                            (off_t)multi_offset[bo]);
        CHECK(map != MAP_FAILED);
        const struct pipe_box copy = {.width = (int)w + 2, .height = (int)h + 2, .depth = 1};
        unsigned stride = 0;
        uintptr_t layer = 0;
        uint32_t *got =
            poulsback_texture_staging(&l, map, 0, &copy, true, &stride, &layer, NULL, 0);
        CHECK(got && stride == (w + 2u) * 4u);
        unsigned wrong = 0;
        for (uint32_t y = 0; got && y < h + 2u; y++)
            for (uint32_t x = 0; x < w + 2u; x++)
                wrong += got[y * (w + 2u) + x] !=
                         (0xff000000u | ((x + w - 1u) % w & 0xfffu) << 12 | (y + h - 1u) % h);
        CHECK(!wrong);
        free(got);
        munmap(map, multi_size[bo]);
        CHECK(!poulsback_ws_image_unref(img));
        pipe_resource_reference(&r, NULL);
    }

    /* the sampler forms, then the rebuild guard, on 30 x 32 */
    const struct pipe_resource t30 = {.target = PIPE_TEXTURE_2D,
                                      .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                      .width0 = 30,
                                      .height0 = 32,
                                      .depth0 = 1,
                                      .array_size = 1,
                                      .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *r30 = screen.resource_create(&screen, &t30);
    CHECK(r30);
    const struct pipe_sampler_state repeat = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                              .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                              .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                              .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                              .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                              .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    struct pipe_sampler_state mirrored = repeat, mixed = repeat;
    mirrored.wrap_s = mirrored.wrap_t = PIPE_TEX_WRAP_MIRROR_REPEAT;
    mixed.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
    void *st_repeat = NULL, *st_mirrored = NULL, *st_mixed = NULL;
    struct pipe_sampler_view *view = NULL;
    const struct pipe_sampler_view v_desc = {.target = PIPE_TEXTURE_2D,
                                             .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                             .swizzle_r = PIPE_SWIZZLE_X,
                                             .swizzle_g = PIPE_SWIZZLE_Y,
                                             .swizzle_b = PIPE_SWIZZLE_Z,
                                             .swizzle_a = PIPE_SWIZZLE_1};
    CHECK(!poulsback_sampler_state_create(vc.samplers, &repeat, &st_repeat));
    CHECK(!poulsback_sampler_state_create(vc.samplers, &mirrored, &st_mirrored));
    CHECK(!poulsback_sampler_state_create(vc.samplers, &mixed, &st_mixed));
    CHECK(!poulsback_sampler_view_create(vc.samplers, r30, &v_desc, &view));
    CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    void *const states[3] = {st_repeat, st_mirrored, st_mixed};
    for (unsigned k = 0; k < 3; k++) {
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        const char *why = NULL;
        void *state = states[k];
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(
            !poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why, &cap));
        if (k == 0)
            CHECK(cap.shadow[0] && tex[0].form.apron == 1 && !tex[0].form.linear &&
                  tex[0].form.wrap[0] == SGX535_FS_WRAP_REPEAT &&
                  tex[0].form.wrap[1] == SGX535_FS_WRAP_REPEAT &&
                  (tex[0].words[1] & 0xffffffu) == (31u << 12 | 33u) && tex[0].width == 30u &&
                  tex[0].stored_size[0] == 32u && tex[0].stored_size[1] == 34u);
        else if (k == 1)
            CHECK(!cap.shadow[0] && tex[0].form.apron == 2 && !tex[0].form.linear &&
                  tex[0].form.wrap[0] == SGX535_FS_WRAP_MIRRORED &&
                  (tex[0].words[1] & 0xffffffu) == (29u << 12 | 31u));
        else /* REPEAT with a CLAMP_TO_EDGE axis: the USE filter, as before */
            CHECK(!cap.shadow[0] && !tex[0].form.apron && tex[0].form.linear);
        CHECK(!poulsback_context_texture_capture_release(&cap));
    }
    /* A draw inside the texel-centre box reads the REPEAT binding as the image itself, stride
     * CLAMP_TO_EDGE with the unit filtering (DOUTT1 (w - 1) << 12 | (h - 1)); both caches keep
     * the verdict: in, out (the apron copy), in again with one binding, its words those of a
     * CLAMP_TO_EDGE binding. MIRRORED_REPEAT and a REPEAT with a CLAMP_TO_EDGE axis are no box
     * texture. The CLAMP_TO_EDGE binding, which the unit filters on the image as it is, is the
     * bias route's texture (docs/internals/mesa/resources.md#linear-coordinate-bias); none of the others is. */
    uint32_t clamp_words[3] = {0};
    {
        struct pipe_sampler_state clamp = repeat;
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        const char *why = NULL;
        void *st_clamp = NULL;
        clamp.wrap_s = clamp.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        CHECK(!poulsback_sampler_state_create(vc.samplers, &clamp, &st_clamp));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st_clamp));
        CHECK(
            !poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why, &cap));
        memcpy(clamp_words, tex[0].words, sizeof(clamp_words));
        struct poulsback_sampler_binding b;
        uint32_t bw = 0, bh = 0;
        CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
        CHECK(poulsback_context_bias_texture(&b, &bw, &bh) && bw == 30u && bh == 32u &&
              !poulsback_context_box_texture(&b, &bw, &bh));
        /* a coordinate the program computes takes the NPOT axes' bias in USE */
        CHECK(tex[0].form.apron == SGX535_FS_APRON_BIAS && !tex[0].form.linear &&
              tex[0].form.wrap[0] == SGX535_FS_WRAP_HW && tex[0].form.wrap[1] == SGX535_FS_WRAP_HW);
        CHECK(!poulsback_context_texture_capture_release(&cap));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, st_clamp));
    }
    for (unsigned k = 0; k < 4; k++) {
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        struct poulsback_sampler_binding b;
        const char *why = NULL;
        void *state = states[k == 3 ? 1 : 0];
        uint32_t bw = 0, bh = 0;
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
        CHECK(poulsback_context_box_texture(&b, &bw, &bh) == (k < 3) &&
              (k == 3 || (bw == 30u && bh == 32u)) &&
              !poulsback_context_bias_texture(&b, &bw, &bh));
        if (k == 3) {
            state = states[2];
            CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
            CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
            CHECK(!poulsback_context_box_texture(&b, &bw, &bh));
            break;
        }
        CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, k == 1 ? 0u : 1u,
                                                  tex, &why, &cap));
        if (k == 1)
            CHECK(cap.shadow[0] && tex[0].form.apron == 1 &&
                  tex[0].form.wrap[0] == SGX535_FS_WRAP_REPEAT &&
                  (tex[0].words[1] & 0xffffffu) == (31u << 12 | 33u));
        else
            CHECK(!cap.shadow[0] && !tex[0].form.apron && !tex[0].form.linear &&
                  tex[0].form.wrap[0] == SGX535_FS_WRAP_HW &&
                  tex[0].form.wrap[1] == SGX535_FS_WRAP_HW &&
                  (tex[0].words[1] & 0xffffffu) == (29u << 12 | 31u) && tex[0].width == 30u &&
                  !memcmp(tex[0].words, clamp_words, sizeof(clamp_words)));
        CHECK(!poulsback_context_texture_capture_release(&cap));
    }
    struct pipe_transfer *tr = NULL;
    const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
    struct sgx535_texture_layout l;
    struct poulsback_ws_image *img = NULL;
    uint64_t gen = 0;
    struct poulsback_slab_stats before = {0}, after = {0};
    poulsback_resource_buffer_counts(&screen, &before);
    for (unsigned write = 0; write < 2; write++) {
        uint32_t *m = vc.base.texture_map(&vc.base, r30, 0, PIPE_MAP_WRITE, &one, &tr);
        CHECK(m && tr);
        *m = 0xff010203u + write;
        vc.base.texture_unmap(&vc.base, tr);
        img = NULL;
        const int got = poulsback_resource_apron_acquire(r30, &l, &gen, &img);
        CHECK(write ? got == -EOPNOTSUPP && !img : !got && img);
        if (img)
            CHECK(!poulsback_ws_image_unref(img));
    }
    poulsback_resource_buffer_counts(&screen, &after);
    CHECK(after.apron_rebuilds == before.apron_rebuilds + 1u && after.apron_hits > 0u &&
          after.apron_bytes >= before.apron_bytes);
    {
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        const char *why = NULL;
        void *state = st_repeat;
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why,
                                                  &cap) &&
              !cap.shadow[0] && !tex[0].form.apron && tex[0].form.linear);
        CHECK(!poulsback_context_texture_capture_release(&cap));
    }
    CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    for (unsigned k = 0; k < 3; k++)
        CHECK(!poulsback_sampler_state_delete(vc.samplers, states[k]));
    {
        /* A RECT view of a one-level RECT image under CLAMP_TO_EDGE LINEAR takes the bias route
         * too: the shader hands the unit the program-computed coordinate * 1/size that the
         * lowered RECT fetch makes, so a blit from a rectangle texture reads the bytes a 2D
         * source of the same image reads; REPEAT is still no box texture. */
        struct pipe_resource rect = t30;
        rect.target = PIPE_TEXTURE_RECT;
        struct pipe_resource *rr = screen.resource_create(&screen, &rect);
        struct pipe_sampler_view r_desc = v_desc, *rview = NULL;
        struct pipe_sampler_state clamp = repeat;
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        struct poulsback_sampler_binding b;
        const char *why = NULL;
        void *st_clamp = NULL, *st_repeat_rect = NULL;
        uint32_t bw = 0, bh = 0;
        r_desc.target = PIPE_TEXTURE_RECT;
        clamp.wrap_s = clamp.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        CHECK(rr && !poulsback_sampler_view_create(vc.samplers, rr, &r_desc, &rview));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &rview));
        CHECK(!poulsback_sampler_state_create(vc.samplers, &clamp, &st_clamp));
        CHECK(!poulsback_sampler_state_create(vc.samplers, &repeat, &st_repeat_rect));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st_clamp));
        CHECK(
            !poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why, &cap));
        CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
        CHECK(poulsback_context_bias_texture(&b, &bw, &bh) && bw == 30u && bh == 32u &&
              !poulsback_context_box_texture(&b, &bw, &bh));
        CHECK(tex[0].form.apron == SGX535_FS_APRON_BIAS && !tex[0].form.linear &&
              tex[0].form.wrap[0] == SGX535_FS_WRAP_HW && tex[0].form.wrap[1] == SGX535_FS_WRAP_HW);
        CHECK(!poulsback_context_texture_capture_release(&cap));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                             &st_repeat_rect));
        CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
        CHECK(!poulsback_context_box_texture(&b, &bw, &bh) &&
              !poulsback_context_bias_texture(&b, &bw, &bh));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&rview, NULL);
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, st_clamp));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, st_repeat_rect));
        pipe_resource_reference(&rr, NULL);
    }
    {
        /* The bias route of a laid-out texture: level 0 of an NPOT one's private levels read
         * without a mip filter (st allocates a chain while the minification filter is still
         * mipmapped); a mip filter, a NEAREST filter or a POT size keeps the coordinate. */
        struct pipe_resource chain = t30, pot = t30;
        chain.format = pot.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        chain.last_level = 4;
        pot.width0 = pot.height0 = 32u, pot.last_level = 5;
        struct pipe_resource *rc = screen.resource_create(&screen, &chain),
                             *rp = screen.resource_create(&screen, &pot);
        struct sgx535_texture_layout laid;
        CHECK(rc && rp && !poulsback_resource_texture(rc, &laid) &&
              laid.type == SGX535_TEXTYPE_STRIDE);
        struct poulsback_sampler_binding b = {.sampler = repeat,
                                              .target = PIPE_TEXTURE_2D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .last_level = 4,
                                              .resource = rc};
        uint32_t bw = 0, bh = 0;
        b.sampler.wrap_s = b.sampler.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        CHECK(poulsback_context_bias_texture(&b, &bw, &bh) && bw == 30u && bh == 32u);
        b.sampler.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
        CHECK(!poulsback_context_bias_texture(&b, &bw, &bh));
        b.sampler.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
        b.sampler.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
        CHECK(!poulsback_context_bias_texture(&b, &bw, &bh));
        b.sampler.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
        b.resource = rp, b.last_level = 5;
        CHECK(!poulsback_context_bias_texture(&b, &bw, &bh));
        /* laid-out chains are no stride image of the route's own; a POT one-level BGRA8 stride
         * image is (its 1/128 texel on every axis), and not the NPOT rules' texture */
        CHECK(!poulsback_context_stride_bias_texture(&b, &bw, &bh));
        b.resource = rc, b.last_level = 4;
        CHECK(!poulsback_context_stride_bias_texture(&b, &bw, &bh));
        struct pipe_resource one = t30;
        one.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        one.width0 = one.height0 = 32u, one.last_level = 0;
        struct pipe_resource *ro = screen.resource_create(&screen, &one);
        CHECK(ro && poulsback_resource_texture(ro, &laid));
        {
            /* sway's read of a window, min LINEAR and mag NEAREST: a fragment read's words take the
             * sides' distance to the next powers of two (30 x 17: 0.91 of a level) off their LOD
             * bias, so that the size as it is stays NEAREST; a vertex read's do not */
            struct pipe_resource window = one;
            window.width0 = 30u, window.height0 = 17u;
            struct pipe_resource *rw = screen.resource_create(&screen, &window);
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            const struct pipe_sampler_view whole = {.target = PIPE_TEXTURE_2D,
                                                    .format = window.format,
                                                    .swizzle_r = PIPE_SWIZZLE_X,
                                                    .swizzle_g = PIPE_SWIZZLE_Y,
                                                    .swizzle_b = PIPE_SWIZZLE_Z,
                                                    .swizzle_a = PIPE_SWIZZLE_W};
            struct pipe_sampler_state two = b.sampler;
            two.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
            two.max_lod = 15.0f;
            CHECK(rw && !poulsback_sampler_bank_create(&c.base, &c.samplers));
            for (unsigned k = 0; k < 6; k++) {
                const mesa_shader_stage stage = k & 1u ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
                const unsigned taken = k == 0 ? 8u : k == 2 ? 7u : 0u;
                struct poulsback_texture_capture capture = {0};
                struct poulsback_fragment_texture sample = {0};
                struct pipe_sampler_view *view = NULL;
                const char *why = NULL;
                void *bound = NULL;
                two.min_img_filter = k / 2u == 1 ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
                two.mag_img_filter = k / 2u == 0 ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
                CHECK(!poulsback_sampler_view_create(c.samplers, rw, &whole, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, stage, 0, 1, 0, &view));
                CHECK(!poulsback_sampler_state_create(c.samplers, &two, &bound));
                CHECK(!poulsback_sampler_states_bind(c.samplers, stage, 0, 1, &bound));
                CHECK(
                    !poulsback_context_textures_capture(&c, stage, 1, 0, &sample, &why, &capture));
                CHECK(sample.words[1] >> 29 == SGX535_TEXTYPE_STRIDE && sample.rows_bias == taken &&
                      (sample.words[0] >> 21 & 63u) == 31u - taken);
                CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, stage, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, bound));
                CHECK(!poulsback_sampler_views_bind(c.samplers, stage, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
            /* The unit filters what the words say, for a vertex read two filters whose LOD clamps
             * do not leave one; the program's bias for LINEAR goes with both of them LINEAR (of a
             * laid-out texture only without a mip filter). */
            struct pipe_resource red_window = window;
            red_window.format = PIPE_FORMAT_R8_UNORM;
            struct pipe_resource *rr = screen.resource_create(&screen, &red_window);
            CHECK(rr && !poulsback_resource_texture(rr, &laid));
            for (unsigned k = 0; k < 2u * 2u * 4u * 3u * 5u * 3u; k++) {
                static const float range[][2] = {
                    {0, 15}, {0, 0}, {0.25f, 15}, {0.5f, 0.5f}, {1, 15}};
                static const float bias[] = {0, 0.5f, -1};
                static const uint8_t mip[] = {PIPE_TEX_MIPFILTER_NONE, PIPE_TEX_MIPFILTER_NEAREST,
                                              PIPE_TEX_MIPFILTER_LINEAR};
                const mesa_shader_stage stage = k & 1u ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
                const bool red = k >> 1 & 1u, min = k >> 2 & 1u, mag = k >> 3 & 1u;
                const unsigned rest = k >> 4;
                struct pipe_sampler_view desc = whole, *view = NULL;
                struct poulsback_texture_capture capture = {0};
                struct poulsback_fragment_texture sample = {0};
                const char *why = NULL;
                void *bound = NULL;
                desc.format = red ? red_window.format : window.format;
                two.min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
                two.mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
                two.min_mip_filter = mip[rest % 3u];
                two.min_lod = range[rest / 3u % 5u][0], two.max_lod = range[rest / 3u % 5u][1];
                two.lod_bias = bias[rest / 15u];
                CHECK(!poulsback_sampler_view_create(c.samplers, red ? rr : rw, &desc, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, stage, 0, 1, 0, &view));
                CHECK(!poulsback_sampler_state_create(c.samplers, &two, &bound));
                CHECK(!poulsback_sampler_states_bind(c.samplers, stage, 0, 1, &bound));
                CHECK(
                    !poulsback_context_textures_capture(&c, stage, 1, 0, &sample, &why, &capture));
                const bool linear =
                    (sample.words[0] >> 10 & 3u) == 1u && (sample.words[0] >> 12 & 3u) == 1u;
                if (!linear || !red || two.min_mip_filter == PIPE_TEX_MIPFILTER_NONE)
                    CHECK(sample.form.apron ==
                          (linear ? SGX535_FS_APRON_BIAS : SGX535_FS_APRON_NONE));
                CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, stage, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, bound));
                CHECK(!poulsback_sampler_views_bind(c.samplers, stage, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
            poulsback_context_texture_units_release(&c);
            pipe_resource_reference(&rr, NULL);
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
            screen.resource_destroy(&screen, rw);
        }
        b.resource = ro, b.last_level = 0;
        CHECK(poulsback_context_stride_bias_texture(&b, &bw, &bh) && bw == 32u && bh == 32u &&
              !poulsback_context_bias_texture(&b, &bw, &bh));
        /* a MAX_LOD of 0 leaves the magnification filter of two, a MIN_LOD above 0 the other */
        for (unsigned k = 0; k < 6; k++) {
            const bool mag = k & 1u;
            b.sampler.min_img_filter = mag ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
            b.sampler.mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
            b.sampler.min_lod = k / 2u == 2u ? 1 : -1000;
            b.sampler.max_lod = k / 2u == 1u ? 0 : 1000;
            CHECK(poulsback_context_stride_bias_texture(&b, &bw, &bh) == (k == 3u || k == 4u));
        }
        b.sampler.min_img_filter = b.sampler.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
        b.sampler.min_lod = repeat.min_lod, b.sampler.max_lod = repeat.max_lod;
        /* either axis off a power of two takes the NPOT rules, both on one neither */
        for (unsigned k = 0; k < 2; k++) {
            one.height0 = k ? 30u : 32u;
            pipe_resource_reference(&ro, NULL);
            ro = screen.resource_create(&screen, &one);
            CHECK(ro);
            b.resource = ro;
            b.sampler.wrap_s = b.sampler.wrap_t = PIPE_TEX_WRAP_REPEAT;
            CHECK(poulsback_context_box_texture(&b, &bw, &bh) == (k == 1u) &&
                  !poulsback_context_bias_texture(&b, &bw, &bh));
            b.sampler.wrap_s = b.sampler.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
            CHECK(poulsback_context_bias_texture(&b, &bw, &bh) == (k == 1u) &&
                  !poulsback_context_box_texture(&b, &bw, &bh));
            /* one axis of each wrap mode is neither's */
            for (unsigned s = 0; s < 2; s++) {
                b.sampler.wrap_s = s ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
                b.sampler.wrap_t = s ? PIPE_TEX_WRAP_CLAMP_TO_EDGE : PIPE_TEX_WRAP_REPEAT;
                CHECK(!poulsback_context_box_texture(&b, &bw, &bh) &&
                      !poulsback_context_bias_texture(&b, &bw, &bh));
            }
        }
        CHECK(bw == 32u && bh == 30u);
        pipe_resource_reference(&ro, NULL);
        pipe_resource_reference(&rc, NULL);
        pipe_resource_reference(&rp, NULL);
    }
    pipe_resource_reference(&r30, NULL);
    poulsback_context_texture_units_release(&vc);
    CHECK(!poulsback_sampler_bank_close(vc.samplers) &&
          !poulsback_sampler_bank_destroy(vc.samplers));
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* An NPOT 2D texture of one or two 8-bit channels, stride as every NPOT 2D texture is (a RED/RG
 * texture st binds as a render target or a sampled-only one alike; imported planes:
 * plane_import_bias), is filtered by the unit at level 0 like a BGRA8 one, so a LINEAR
 * CLAMP_TO_EDGE read takes the NPOT axes' bias
 * (docs/internals/mesa/resources.md#linear-coordinate-bias): 14/1024 texel on the 160, 120 and 320
 * axes. A POT size keeps the unbiased read, and the POT vertex route stays BGRA8's. */
static void npot_mono_bias(int fd)
{
    static const struct {
        enum pipe_format format;
        uint32_t width, height;
        bool biased, sampled_only; /* sampled_only: SAMPLER_VIEW alone (NPOT 2D: stride anyway) */
    } cases[] = {{PIPE_FORMAT_R8G8_UNORM, 160, 120, true},
                 {PIPE_FORMAT_R8_UNORM, 320, 120, true},
                 {PIPE_FORMAT_R8G8_UNORM, 32, 16, false},
                 {PIPE_FORMAT_R8_UNORM, 64, 16, false},
                 {PIPE_FORMAT_R8G8_UNORM, 160, 120, true, true},
                 {PIPE_FORMAT_L8_UNORM, 160, 120, true, true},
                 {PIPE_FORMAT_A8_UNORM, 320, 120, true, true},
                 {PIPE_FORMAT_I8_UNORM, 160, 120, true, true},
                 {PIPE_FORMAT_L8A8_UNORM, 320, 120, true, true}};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    multi_memory = memfd_create("poulsback-mono-bias", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context vc = {.base = {.screen = &screen}};
    poulsback_resource_context_init(&vc.base);
    poulsback_context_state_init(&vc);
    CHECK(!poulsback_sampler_bank_create(&vc.base, &vc.samplers));
    const struct pipe_sampler_state clamp = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                             .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                             .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    void *st_clamp = NULL;
    CHECK(!poulsback_sampler_state_create(vc.samplers, &clamp, &st_clamp));
    CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &st_clamp));
    for (unsigned k = 0; k < ARRAY_SIZE(cases); k++) {
        const struct pipe_resource t = {
            .target = PIPE_TEXTURE_2D,
            .format = cases[k].format,
            .width0 = cases[k].width,
            .height0 = cases[k].height,
            .depth0 = 1,
            .array_size = 1,
            .bind = cases[k].sampled_only ? PIPE_BIND_SAMPLER_VIEW
                                          : PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct pipe_resource *r = screen.resource_create(&screen, &t);
        struct sgx535_texture_layout laid;
        CHECK(r && !poulsback_resource_texture(r, &laid) && laid.type == SGX535_TEXTYPE_STRIDE);
        const struct pipe_sampler_view v_desc = {.target = PIPE_TEXTURE_2D,
                                                 .format = cases[k].format,
                                                 .swizzle_r = PIPE_SWIZZLE_X,
                                                 .swizzle_g = PIPE_SWIZZLE_Y,
                                                 .swizzle_b = PIPE_SWIZZLE_0,
                                                 .swizzle_a = PIPE_SWIZZLE_1};
        struct pipe_sampler_view *view = NULL;
        CHECK(!poulsback_sampler_view_create(vc.samplers, r, &v_desc, &view));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        struct poulsback_sampler_binding b;
        const char *why = NULL;
        uint32_t bw = 0, bh = 0;
        CHECK(
            !poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why, &cap));
        CHECK(!poulsback_sampler_binding_peek(vc.samplers, MESA_SHADER_FRAGMENT, 0, &b));
        /* a laid-out texture is never a box or vertex-route texture; these two guard the callers
         * without LEVELS against a later admission */
        CHECK(poulsback_context_bias_texture(&b, &bw, &bh) == cases[k].biased &&
              !poulsback_context_stride_bias_texture(&b, &bw, &bh) &&
              !poulsback_context_box_texture(&b, &bw, &bh));
        /* the unit filters the plane itself; NPOT: the map's bias, 14/1024 on each axis */
        CHECK(!tex[0].form.linear && tex[0].form.wrap[0] == SGX535_FS_WRAP_HW &&
              tex[0].form.wrap[1] == SGX535_FS_WRAP_HW && tex[0].width == cases[k].width &&
              tex[0].height == cases[k].height);
        CHECK(tex[0].form.apron == (cases[k].biased ? SGX535_FS_APRON_BIAS : SGX535_FS_APRON_NONE));
        if (cases[k].biased)
            CHECK(sgx535_fs_npot_bias_steps(tex[0].width) == 14u &&
                  sgx535_fs_npot_bias_steps(tex[0].height) == 14u);
        CHECK(!poulsback_context_texture_capture_release(&cap));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        pipe_resource_reference(&r, NULL);
    }
    CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(vc.samplers, st_clamp));
    poulsback_context_texture_units_release(&vc);
    CHECK(!poulsback_sampler_bank_close(vc.samplers) &&
          !poulsback_sampler_bank_destroy(vc.samplers));
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* A texture's level0: one filter in both directions, and no mip filter or a view of one level. The
 * sampler's bias and LOD range have no part in it. */
static void level0_samplers(int fd)
{
    enum { LEVELS = 3 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    multi_memory = memfd_create("poulsback-level0", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct poulsback_context vc = {.base = {.screen = &screen}};
    poulsback_resource_context_init(&vc.base);
    poulsback_context_state_init(&vc);
    CHECK(!poulsback_sampler_bank_create(&vc.base, &vc.samplers));
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 32,
                                    .height0 = 32,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .last_level = LEVELS - 1,
                                    .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *r = screen.resource_create(&screen, &t);
    CHECK(r);
    for (unsigned k = 0; k < 2u * 2u * 3u * 3u * 2u; k++) {
        const unsigned min = k & 1u, mag = k >> 1 & 1u, mip = (k >> 2) % 3u,
                       levels = (k >> 2) / 3u % 3u, shifted = k >= 36u;
        const struct pipe_sampler_state state = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                 .min_img_filter = min,
                                                 .mag_img_filter = mag,
                                                 .min_mip_filter = mip,
                                                 .lod_bias = shifted ? 2.0f : 0.0f,
                                                 .max_lod = 1000.0f};
        const struct pipe_sampler_view desc = {
            .target = PIPE_TEXTURE_2D,
            .format = t.format,
            .swizzle_r = PIPE_SWIZZLE_X,
            .swizzle_g = PIPE_SWIZZLE_Y,
            .swizzle_b = PIPE_SWIZZLE_Z,
            .swizzle_a = PIPE_SWIZZLE_W,
            .u.tex = {.first_level = levels ? 1 : 0, .last_level = levels == 2 ? 1 : 2}};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture tex[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
        const char *why = NULL;
        void *bound = NULL;
        CHECK(!poulsback_sampler_state_create(vc.samplers, &state, &bound));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, &bound));
        CHECK(!poulsback_sampler_view_create(vc.samplers, r, &desc, &view));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        if (!poulsback_context_textures_capture(&vc, MESA_SHADER_FRAGMENT, 1u, 0, tex, &why, &cap))
            CHECK(tex[0].level0 == (min == mag && (mip == PIPE_TEX_MIPFILTER_NONE || levels == 2)));
        else
            CHECK(false);
        CHECK(!poulsback_context_texture_capture_release(&cap));
        CHECK(!poulsback_sampler_views_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        CHECK(!poulsback_sampler_states_bind(vc.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(vc.samplers, bound));
        pipe_sampler_view_reference(&view, NULL);
    }
    pipe_resource_reference(&r, NULL);
    poulsback_context_texture_units_release(&vc);
    CHECK(!poulsback_sampler_bank_close(vc.samplers) &&
          !poulsback_sampler_bank_destroy(vc.samplers));
    CHECK(!multi_live && !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* Imported video planes are stride textures of their own pitch, so a LINEAR CLAMP_TO_EDGE read of
 * an NPOT plane takes the NPOT axes' bias (docs/internals/mesa/resources.md#linear-coordinate-bias): NV12's 1920x1080
 * Y and 960x540 UV planes, and a lone GR88 or R8 layer (a VA export's, as mpv imports it); a NEAREST
 * filter keeps the coordinate. */
static void plane_import_bias(int fd)
{
    enum { W = 1920, H = 1080, PITCH = 2048, UV = PITCH * 1088 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource y = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_R8_UNORM,
                              .width0 = W,
                              .height0 = H,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource uv = y;
    uv.format = PIPE_FORMAT_R8G8_UNORM;
    uv.width0 = W / 2;
    uv.height0 = H / 2;
    struct winsys_handle hy = {.type = WINSYS_HANDLE_TYPE_FD,
                               .handle = (unsigned)fd,
                               .stride = PITCH,
                               .format = PIPE_FORMAT_NV12,
                               .modifier = DRM_FORMAT_MOD_INVALID};
    struct winsys_handle huv = hy;
    huv.plane = 1;
    huv.offset = UV;
    struct poulsback_sampler_binding b = {.sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                      .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                      .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE},
                                          .target = PIPE_TEXTURE_2D};
    uint32_t bw = 0, bh = 0;
    plane_mode = true;
    plane_bo_size = (uint64_t)PITCH * 1088 * 3 / 2;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *second = screen.resource_from_handle(&screen, &uv, &huv, 0);
    CHECK(second);
    y.next = second;
    struct pipe_resource *first = screen.resource_from_handle(&screen, &y, &hy, 0);
    CHECK(first && first->next == second);
    b.format = PIPE_FORMAT_R8_UNORM, b.resource = first;
    CHECK(poulsback_context_bias_texture(&b, &bw, &bh) && bw == W && bh == H);
    b.format = PIPE_FORMAT_R8G8_UNORM, b.resource = second;
    CHECK(poulsback_context_bias_texture(&b, &bw, &bh) && bw == W / 2 && bh == H / 2);
    b.sampler.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
    CHECK(!poulsback_context_bias_texture(&b, &bw, &bh));
    b.sampler.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
    pipe_resource_reference(&first, NULL);
    y.next = NULL;
    /* a lone layer of its own format, plane 0, LINEAR */
    struct winsys_handle layer = huv;
    layer.plane = 0;
    layer.format = PIPE_FORMAT_R8G8_UNORM;
    layer.modifier = DRM_FORMAT_MOD_LINEAR;
    struct pipe_resource *lone = screen.resource_from_handle(&screen, &uv, &layer, 0);
    b.resource = lone;
    CHECK(lone && poulsback_context_bias_texture(&b, &bw, &bh) && bw == W / 2 && bh == H / 2);
    screen.resource_destroy(&screen, lone);
    struct winsys_handle ylayer = hy;
    ylayer.format = PIPE_FORMAT_R8_UNORM;
    ylayer.modifier = DRM_FORMAT_MOD_LINEAR;
    lone = screen.resource_from_handle(&screen, &y, &ylayer, 0);
    b.format = PIPE_FORMAT_R8_UNORM, b.resource = lone;
    CHECK(lone && poulsback_context_bias_texture(&b, &bw, &bh) && bw == W && bh == H);
    screen.resource_destroy(&screen, lone);
    /* the 16-bit forms EGL lists as dma-buf formats (the screen samples them): a LINEAR RGB565,
     * ARGB1555 or ARGB4444 dma-buf imports as a sampled stride texture, and the modifier callback,
     * which Mesa asks first, says so without listing a modifier for them */
    static const enum pipe_format sixteen[] = {PIPE_FORMAT_B5G6R5_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM,
                                               PIPE_FORMAT_B4G4R4A4_UNORM};
    for (unsigned f = 0; f < ARRAY_SIZE(sixteen); f++) {
        struct pipe_resource rgb = y;
        rgb.format = sixteen[f];
        rgb.width0 = W / 2;                                          /* 2-byte texels in PITCH */
        rgb.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET; /* Mesa's import adds it */
        struct winsys_handle hrgb = ylayer;
        hrgb.format = sixteen[f];
        lone =
            screen.resource_from_handle(&screen, &rgb, &hrgb, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
        CHECK(lone && lone->format == sixteen[f]);
        screen.resource_destroy(&screen, lone);
        bool external = true;
        int listed = -1;
        CHECK(screen.is_dmabuf_modifier_supported(&screen, DRM_FORMAT_MOD_LINEAR, sixteen[f],
                                                  &external) &&
              !external);
        CHECK(!screen.is_dmabuf_modifier_supported(&screen, DRM_FORMAT_MOD_LINEAR + 1u, sixteen[f],
                                                   NULL));
        screen.query_dmabuf_modifiers(&screen, sixteen[f], 0, NULL, NULL, &listed);
        CHECK(!listed);
    }
    static const enum pipe_format planes[] = {PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8G8_UNORM,
                                              PIPE_FORMAT_B8G8R8A8_UNORM};
    for (unsigned f = 0; f < ARRAY_SIZE(planes); f++)
        CHECK(screen.is_dmabuf_modifier_supported(&screen, DRM_FORMAT_MOD_LINEAR, planes[f], NULL));
    /* LINEAR is the one modifier listed, external only for a YUV format
     * (docs/internals/mesa/index.md) */
    static const enum pipe_format named[] = {PIPE_FORMAT_R8_UNORM,
                                             PIPE_FORMAT_R8G8_UNORM,
                                             PIPE_FORMAT_B8G8R8A8_UNORM,
                                             PIPE_FORMAT_B8G8R8X8_UNORM,
                                             PIPE_FORMAT_NV12,
                                             PIPE_FORMAT_YV12,
                                             PIPE_FORMAT_YUYV};
    for (unsigned f = 0; f < ARRAY_SIZE(named); f++) {
        const bool yuv = f >= 4;
        uint64_t modifier[2] = {DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_INVALID};
        unsigned outside[2] = {2, 2};
        bool external = !yuv;
        int listed = -1;
        screen.query_dmabuf_modifiers(&screen, named[f], 2, modifier, outside, &listed);
        CHECK(listed == 1 && modifier[0] == DRM_FORMAT_MOD_LINEAR && outside[0] == yuv);
        CHECK(modifier[1] == DRM_FORMAT_MOD_INVALID && outside[1] == 2);
        CHECK(screen.is_dmabuf_modifier_supported(&screen, DRM_FORMAT_MOD_LINEAR, named[f],
                                                  &external) &&
              external == yuv);
    }
    CHECK(!screen.is_dmabuf_modifier_supported(&screen, DRM_FORMAT_MOD_LINEAR, PIPE_FORMAT_L8_UNORM,
                                               NULL));
    CHECK(!poulsback_resource_domain_destroy(domain));
    plane_mode = false;
}

/* Decode the descriptors produced by real sampler/resource callbacks. Both
 * views retain the same backing; only GAMMA and its return class change. */
static void twin_views(int fd)
{
    static const struct {
        enum pipe_format linear, srgb;
        unsigned native;
        bool alpha_one;
    } formats[] = {
        {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_SRGB, SGX535_TEXFORMAT_B8G8R8A8, false},
        {PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B8G8R8X8_SRGB, SGX535_TEXFORMAT_B8G8R8A8, true},
        {PIPE_FORMAT_DXT1_RGB, PIPE_FORMAT_DXT1_SRGB, SGX535_TEXFORMAT_DXT1, true},
        {PIPE_FORMAT_DXT1_RGBA, PIPE_FORMAT_DXT1_SRGBA, SGX535_TEXFORMAT_DXT1, false},
        {PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT3_SRGBA, SGX535_TEXFORMAT_DXT3, false},
        {PIPE_FORMAT_DXT5_RGBA, PIPE_FORMAT_DXT5_SRGBA, SGX535_TEXFORMAT_DXT5, false}};
    static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_1D, PIPE_TEXTURE_2D,
                                                       PIPE_TEXTURE_CUBE, PIPE_TEXTURE_3D};
    unsigned objects = 0, captures = 0;
    const unsigned before_syncs = syncs, before_primes = primes;
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned storage_srgb = 0; storage_srgb < 2; storage_srgb++)
            for (unsigned target = 0; target < ARRAY_SIZE(targets); target++)
                for (unsigned levels = 0; levels < 2; levels++) {
                    if (f >= 2 && (targets[target] == PIPE_TEXTURE_3D ||
                                   (targets[target] == PIPE_TEXTURE_CUBE && levels)))
                        continue;
                    struct pipe_screen screen = {0};
                    struct poulsback_resource_domain *domain;
                    struct pipe_resource description = {
                        .target = targets[target],
                        .format = storage_srgb ? formats[f].srgb : formats[f].linear,
                        .width0 = 32,
                        .height0 = targets[target] == PIPE_TEXTURE_1D ? 1 : 32,
                        .depth0 = targets[target] == PIPE_TEXTURE_3D ? 4 : 1,
                        .array_size = targets[target] == PIPE_TEXTURE_CUBE ? 6 : 1,
                        .last_level = levels ? 2 : 0,
                        .bind = PIPE_BIND_SAMPLER_VIEW};
                    struct sgx535_texture_layout layout, original_layout;
                    const bool laid_out = poulsback_texture_layout(&description, &layout);
                    if (laid_out) {
                        uint32_t bytes;
                        CHECK(poulsback_texture_storage_bytes(&layout, &bytes));
                        expected_bytes = bytes;
                    } else
                        expected_bytes = 128u * description.height0;
                    expected_bytes = (expected_bytes + 4095u) & ~UINT64_C(4095);
                    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
                    struct pipe_resource *r = screen.resource_create(&screen, &description);
                    CHECK(r && r->format == description.format);
                    const unsigned allocation_count = creates;
                    if (laid_out)
                        CHECK(!poulsback_resource_texture(r, &original_layout));
                    struct poulsback_context c = {
                        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
                    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
                    const struct pipe_sampler_state sampler = {
                        .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                        .max_lod = 8};
                    void *state = NULL;
                    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         &state));
                    for (unsigned level = 0; level <= r->last_level; level++) {
                        uint32_t words[3] = {0};
                        for (unsigned mode = 0; mode < (f ? 2u : 4u); mode++) {
                            const unsigned view_srgb = mode & 1u;
                            const unsigned view_format = mode >= 2 ? 1u : f;
                            const bool alpha_one = formats[view_format].alpha_one;
                            struct pipe_sampler_view *view = NULL;
                            const struct pipe_sampler_view d = {
                                .target = r->target,
                                .format = view_srgb ? formats[view_format].srgb
                                                    : formats[view_format].linear,
                                .u.tex = {.first_level = level,
                                          .last_level = r->last_level,
                                          .last_layer = r->array_size - 1u},
                                .swizzle_r = PIPE_SWIZZLE_Z,
                                .swizzle_g = PIPE_SWIZZLE_X,
                                .swizzle_b = PIPE_SWIZZLE_Y,
                                .swizzle_a = PIPE_SWIZZLE_W};
                            CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
                            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0,
                                                                1, 0, &view));
                            struct poulsback_texture_capture capture = {0};
                            struct poulsback_fragment_texture sample = {0};
                            const char *why = NULL;
                            const int ret = poulsback_context_textures_capture(
                                &c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why, &capture);
                            /* a cube from a level above 0: the chain's words from level 0 and
                             * USE's level the first (POT_BASE, no mipmap filter) */
                            if (r->target == PIPE_TEXTURE_CUBE && level)
                                CHECK(!ret && capture.count == 1 &&
                                      sample.form.padded_cube == SGX535_FS_PADDED_POT_BASE &&
                                      sample.form.padded_first == level &&
                                      sample.form.padded_levels == level + 1u &&
                                      (sample.words[1] & 0xffffu) == 5u);
                            else {
                                CHECK(!ret && capture.count == 1 && capture.resource[0] == r);
                                CHECK(sample.handle == HANDLE && sample.words[2] >= GPU_VA &&
                                      (sample.words[1] >> 24 & 31u) == formats[f].native &&
                                      (sample.words[0] >> 27 & 1u) == view_srgb);
                                CHECK(sample.form.result ==
                                      (view_srgb ? SGX535_FS_RESULT_U16X4 : SGX535_FS_RESULT_U8X4));
                                CHECK(sample.form.swizzle[0] == SGX535_FS_SWIZZLE_B &&
                                      sample.form.swizzle[1] == SGX535_FS_SWIZZLE_R &&
                                      sample.form.swizzle[2] == SGX535_FS_SWIZZLE_G &&
                                      sample.form.swizzle[3] == (alpha_one ? SGX535_FS_SWIZZLE_ONE
                                                                           : SGX535_FS_SWIZZLE_A));
                                if (view_srgb)
                                    CHECK((sample.words[0] ^ words[0]) == (1u << 27) &&
                                          sample.words[1] == words[1] &&
                                          sample.words[2] == words[2]);
                                memcpy(words, sample.words, sizeof(words));
                                captures++;
                                /* the same binding again: the unit's kept words */
                                struct poulsback_texture_capture again = {0};
                                struct poulsback_fragment_texture kept = {0};
                                CHECK(!poulsback_context_texture_capture_release(&capture));
                                CHECK(!poulsback_context_textures_capture(
                                          &c, MESA_SHADER_FRAGMENT, 1, 0, &kept, &why, &again) &&
                                      again.count == 1 && again.resource[0] == r &&
                                      !memcmp(&kept, &sample, sizeof(kept)));
                                capture = again;
                            }
                            CHECK(!poulsback_context_texture_capture_release(&capture));
                            CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0,
                                                                0, 1, NULL));
                            pipe_sampler_view_reference(&view, NULL);
                        }
                    }
                    struct sgx535_texture_layout after;
                    poulsback_context_texture_units_release(&c);
                    CHECK(r->format == description.format && r->reference.count == 1 &&
                          creates == allocation_count && live_bytes == expected_bytes);
                    if (laid_out)
                        CHECK(!poulsback_resource_texture(r, &after) &&
                              !memcmp(&original_layout, &after, sizeof(after)));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         NULL));
                    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                    CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                          !poulsback_sampler_bank_destroy(c.samplers));
                    screen.resource_destroy(&screen, r);
                    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
                    objects++;
                }
    CHECK(syncs == before_syncs && primes == before_primes);
    printf(
        "poulsback-private-mip: %u twin storage objects, %u descriptor captures; no CPU writes\n",
        objects, captures);
}

/* A vertex unit's capture is the fragment unit's for the same view: the same state words (a view
 * from a level above the texture's first rebases them; a read whose lambda USE computes has
 * neither bias nor minimum LOD in them), result and swizzle, which are the vertex program's form
 * (poulsback_vertex_forms). A 1D, 2D, rectangle, cube or 3D texture of any texel class is read;
 * what the texture unit does not do alone (a wrap of a stride surface, the border, a bilinear
 * read in USE, float planes, GL's lambda under a LOD bias or clamp) is a form that EXPANDs
 * (sgx535_vertex_nir_texture), as are GL's level, the padded maps and the decode of an sRGB chain.
 * What has no vertex form yet is refused by name: each row asserts the text of its own cause (a
 * filtered sRGB cube, which the fragment stage reads through the unit's gamma read). */
static void vertex_views(int fd)
{
    enum { REFUSED = 0xff, UNIT = 3 };
    static const struct {
        enum pipe_texture_target target;
        enum pipe_format format;
        unsigned last_level, first_level, wrap, mip, texel;
        const char *why;
        bool rebased;  /* its words differ from the case before */
        unsigned edge; /* the texture's side: 32 when 0 */
        /* the sampler's min and mag filters (0: NEAREST), and the form's LOD cutoff: min
         * NEAREST_MIPMAP_* with mag LINEAR, however many levels the texture has */
        unsigned min_img, mag_img;
        bool cutoff;
        /* the sampler's LOD bias, MIN_LOD and MAX_LOD (0: the test's 8) */
        float bias, min_lod, max_lod;
        /* the form's reads are made in USE; their lambda is (the words then differ from the
         * fragment unit's); an sRGB storage decoded in USE; the read is bilinear in USE */
        bool expand, lod, decode, linear;
        /* the form's levels chosen in USE (form_mip 2: LINEAR), and its padded cube's map */
        uint8_t levels, form_mip, cube;
        bool alone; /* the fragment unit reads other words (a power-of-two copy) or none */
        /* the view the LOD clamps leave: the side of its first level; the words of the case before
         */
        unsigned side;
        bool same;
    } cases[] = {
#define NEAR PIPE_TEX_MIPFILTER_NEAREST
#define NONE PIPE_TEX_MIPFILTER_NONE
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 1, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 2, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8X8_UNORM, 3, 0, PIPE_TEX_WRAP_MIRROR_REPEAT, NONE,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_L8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_A8_UNORM, 0, 0, PIPE_TEX_WRAP_REPEAT, NONE,
         SGX535_FS_RESULT_U8},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_L8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NONE,
         SGX535_FS_RESULT_U88},
    /* the LOD cutoff: GL reads an LOD up to 0.5 as magnification under min NEAREST_MIPMAP_* and
         * mag LINEAR (ES 2.0 3.7.7), the texture unit's magnification ends at 0 */
#define MINF(f) .min_img = PIPE_TEX_FILTER_##f
#define MAGF(f) .mag_img = PIPE_TEX_FILTER_##f
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST), MAGF(LINEAR), .cutoff = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST),
         MAGF(LINEAR), .cutoff = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST), MAGF(LINEAR)},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(LINEAR), MAGF(LINEAR)},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(LINEAR),
         MAGF(LINEAR)},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(LINEAR), MAGF(NEAREST)},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST), MAGF(LINEAR), .cutoff = true},
        /* a texture of one level: the state decides, not the levels (GL's constant depends on the
         * filter, and a stride surface or a one-level twiddled texture has the unit's min path
         * for an LOD above 0 as well) */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST), MAGF(LINEAR)},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, MINF(NEAREST), MAGF(LINEAR), .cutoff = true},
#undef MINF
#undef MAGF
        /* a stride surface under hardware wraps is read as it is; its USE-side wrap is not (a
         * power-of-two one under REPEAT or MIRRORED_REPEAT is read from its twiddled shadow:
         * npot_pot_resample_unit) */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_REPEAT, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .expand = true},
        /* a cube, laid out as one: the unit takes three coordinates and picks the face */
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4},
        /* a cube whose edge is not a power of two is stored padded and read in USE: its direction
         * mapped into the logical texels, of one level or of GL's nearest level; a power-of-two
         * cube viewed from level 1 reads its level made in USE through the chain's words */
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .expand = true, .cube = SGX535_FS_PADDED_REMAP},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .expand = true, .form_mip = 1,
         .cube = SGX535_FS_PADDED_CHAIN},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 1, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, .expand = true, .form_mip = 1,
         .cube = SGX535_FS_PADDED_POT_BASE},
        /* a volume whose sides are not powers of two: each coordinate mapped into the stored
         * texels, one level, or GL's levels under a mip filter */
        {PIPE_TEXTURE_3D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .expand = true, .levels = 1},
        {PIPE_TEXTURE_3D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .expand = true, .levels = 4, .form_mip = 1},
        {PIPE_TEXTURE_3D, PIPE_FORMAT_B8G8R8A8_SRGB, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U16X4, NULL, false, 30, .expand = true, .decode = true, .levels = 1},
        /* a volume (the unit's, three coordinates) and a line (a 2D texture of height 1); a
         * border made in USE; a gamma read */
        {PIPE_TEXTURE_3D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_1D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_BORDER, NEAR,
         SGX535_FS_RESULT_U8X4, .expand = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U16X4, .expand = true, .decode = true},
        /* a stride surface under both filters LINEAR and clamp to edge is the unit's own read
         * (its REPEAT is the USE-side wrap refused above) */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR},
        /* a chain of stride levels (a side that is not a power of two): each level through its
         * own words, GL's level made in USE; a texel of more than a dword (F16 planes, four F32 planes) is read a plane at a
         * time; an sRGB read decodes its storage's texels in USE (nearest, or one level's bilinear
         * read), and is refused where the unit would filter encoded texels */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, .expand = true, .levels = 4, .form_mip = 1},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R16G16B16A16_FLOAT, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_F16X4, .expand = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R32G32B32A32_FLOAT, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_F32X4, .expand = true},
        /* such a chain under the other filters and wraps, of every texel class: the filters are
         * made in USE too */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true, .levels = 4, .form_mip = 1,
         .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true, .levels = 4, .form_mip = 1,
         .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U16X4, NULL, false, 33, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true, .decode = true, .levels = 4,
         .form_mip = 1, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B5G6R5_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, false, 33,
         .min_img = PIPE_TEX_FILTER_LINEAR, .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .levels = 4, .form_mip = 2, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R16G16B16A16_FLOAT, 2, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_F16X4, NULL, false, 33,
         .min_img = PIPE_TEX_FILTER_LINEAR, .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .levels = 3, .form_mip = 2, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_L8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8, NULL, false, 33,
         .min_img = PIPE_TEX_FILTER_LINEAR, .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .levels = 4, .form_mip = 2, .alone = true},
        /* a wrap made in USE under different filters or a mip filter, with levels and with one */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, .min_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .levels = 4, .form_mip = 1, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B5G6R5_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_BORDER,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, false, 33,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .cutoff = true, .expand = true, .levels = 4,
         .form_mip = 2, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_BORDER, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 32, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true, .levels = 4, .form_mip = 1,
         .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B5G6R5_UNORM, 0, 0, PIPE_TEX_WRAP_MIRROR_REPEAT, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .levels = 1, .alone = true},
        /* an sRGB view the texture unit would filter encoded: its levels through their own
         * words without gamma, the decode, filters and level made in USE */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U16X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_NEAREST,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .cutoff = true, .expand = true, .decode = true,
         .levels = 4, .form_mip = 1},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 3, 0, PIPE_TEX_WRAP_REPEAT,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U16X4, NULL, false, 0,
         .min_img = PIPE_TEX_FILTER_LINEAR, .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .decode = true, .levels = 4, .form_mip = 2},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U16X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR, .expand = true,
         .decode = true, .levels = 1},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_SRGB, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         REFUSED, "an sRGB view filtered by the unit", false, 0, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U16X4, .expand = true, .decode = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_SRGB, 0, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U16X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .expand = true, .decode = true, .linear = true},
#define CUT .min_img = PIPE_TEX_FILTER_NEAREST, .mag_img = PIPE_TEX_FILTER_LINEAR
        /* the cutoff pair under a LOD bias or a clamp: GL magnifies by the biased, clamped LOD
         * (a MAX_LOD of 0.5 or less makes every read magnified: the unit's read of level 0 by the
         * magnification filter), which USE computes before the cutoff; the defaults, a MAX_LOD of
         * the last level or more and the other filters keep the words' */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .cutoff = true, .bias = 0.25f, .expand = true,
         .lod = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .cutoff = true, .bias = -0.25f, .expand = true,
         .lod = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .cutoff = true, .min_lod = 0.25f,
         .expand = true, .lod = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .max_lod = 0.25f, .side = 32, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .max_lod = 0.5f, .side = 32, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .side = 32, .same = true},
        /* a MIN_LOD past the cutoff: no read is magnified */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NONE,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR, .min_lod = 0.5f,
         .side = 32, .same = true, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .cutoff = true, .max_lod = 1000.0f},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .cutoff = true, .max_lod = 0.75f,
         .expand = true, .lod = true},
        /* a whole MIN_LOD: words from a later level, from which an explicit LOD would count */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, .min_lod = 1.0f, .expand = true, .lod = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, .min_lod = 2.0f, .expand = true,
         .lod = true},
        /* one level is left, which every LOD reads by the minification filter: the view is that
         * level, whose size the filters made in USE count in */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, true, .min_lod = 3.0f, .side = 4, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, .min_img = PIPE_TEX_FILTER_LINEAR, .min_lod = 3.5f,
         .expand = true, .linear = true, .side = 4, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_REPEAT,
         PIPE_TEX_MIPFILTER_LINEAR, SGX535_FS_RESULT_U8X4, NULL, false, 33,
         .min_img = PIPE_TEX_FILTER_LINEAR, .mag_img = PIPE_TEX_FILTER_LINEAR, .min_lod = 2.0f,
         .max_lod = 2.0f, .expand = true, .linear = true, .side = 8, .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R32G32B32A32_FLOAT, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_F32X4, NULL, false, 0, CUT, .min_lod = 3.0f, .expand = true, .side = 4,
         .alone = true},
        /* a cube's words cannot start past its first level: they stay the whole view's, for the
         * last level too, and lambda is USE's; a padded cube's level is chosen there */
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .min_lod = 3.0f, .expand = true, .lod = true,
         .alone = true, .same = true},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, CUT, .min_lod = 3.0f, .max_lod = 1.0f,
         .expand = true, .lod = true, .alone = true, .same = true},
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 30, CUT, .min_lod = 50.0f, .expand = true, .lod = true,
         .form_mip = 1, .cube = SGX535_FS_PADDED_CHAIN, .alone = true},
        /* one level under a mip filter: the state's cutoff holds for it too */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B5G6R5_UNORM, 0, 0, PIPE_TEX_WRAP_REPEAT, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 33, CUT, .cutoff = true, .expand = true, .levels = 1,
         .alone = true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 3, 0, PIPE_TEX_WRAP_CLAMP_TO_EDGE, NEAR,
         SGX535_FS_RESULT_U8X4, NULL, false, 0, .min_img = PIPE_TEX_FILTER_LINEAR,
         .mag_img = PIPE_TEX_FILTER_LINEAR, .bias = 0.5f, .min_lod = 0.25f, .max_lod = 0.25f,
         .expand = true, .lod = true},
#undef CUT
#undef NEAR
#undef NONE
    };
    const unsigned before_syncs = syncs, before_primes = primes;
    uint32_t before[3] = {0};
    unsigned taken = 0;
    for (unsigned n = 0; n < ARRAY_SIZE(cases); n++) {
        struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 16.0f}};
        struct poulsback_resource_domain *domain;
        const enum pipe_texture_target target = cases[n].target;
        const unsigned edge = cases[n].edge ? cases[n].edge : 32u;
        struct pipe_resource description = {.target = target,
                                            .format = cases[n].format,
                                            .width0 = edge,
                                            .height0 = target == PIPE_TEXTURE_1D ? 1 : edge,
                                            .depth0 = target == PIPE_TEXTURE_3D ? 4 : 1,
                                            .array_size = target == PIPE_TEXTURE_CUBE ? 6 : 1,
                                            .last_level = cases[n].last_level,
                                            .bind = PIPE_BIND_SAMPLER_VIEW};
        struct sgx535_texture_layout layout;
        if (poulsback_texture_layout(&description, &layout)) {
            uint32_t bytes;
            CHECK(poulsback_texture_storage_bytes(&layout, &bytes));
            expected_bytes = bytes;
        } else
            expected_bytes = 128u * description.height0;
        expected_bytes = (expected_bytes + 4095u) & ~UINT64_C(4095);
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create(&screen, &description);
        CHECK(r);
        struct poulsback_context c = {
            .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        const struct pipe_sampler_state sampler = {.wrap_s = cases[n].wrap,
                                                   .wrap_t = cases[n].wrap,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_img_filter = cases[n].min_img,
                                                   .mag_img_filter = cases[n].mag_img,
                                                   .min_mip_filter = cases[n].mip,
                                                   .lod_bias = cases[n].bias,
                                                   .min_lod = cases[n].min_lod,
                                                   .max_lod =
                                                       cases[n].max_lod ? cases[n].max_lod : 8.0f};
        const struct pipe_sampler_view d = {.target = r->target,
                                            .format = r->format,
                                            .u.tex = {.first_level = cases[n].first_level,
                                                      .last_level = r->last_level,
                                                      .last_layer = r->array_size - 1u},
                                            .swizzle_r = PIPE_SWIZZLE_X,
                                            .swizzle_g = PIPE_SWIZZLE_Y,
                                            .swizzle_b = PIPE_SWIZZLE_Z,
                                            .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
        /* the same view and state on the fragment unit 0 and the vertex unit UNIT */
        for (unsigned stage = 0; stage < 2; stage++) {
            const mesa_shader_stage s = stage ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
            const unsigned unit = stage ? UNIT : 0;
            CHECK(!poulsback_sampler_states_bind(c.samplers, s, unit, 1, &state));
            CHECK(!poulsback_sampler_views_bind(c.samplers, s, unit, 1, 0, &view));
        }
        struct poulsback_texture_capture fcap = {0}, vcap = {0};
        struct poulsback_fragment_texture fragment[SGX535_FS_MAX_SAMPLERS] = {{{0}}},
                                          vertex[SGX535_VERTEX_SAMPLERS] = {{{0}}};
        const char *fwhy = NULL, *vwhy = NULL;
        int fret = -EOPNOTSUPP;
        if (cases[n].texel != REFUSED && !cases[n].alone)
            fret = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1u, 0, fragment,
                                                      &fwhy, &fcap);
        const int vret = poulsback_context_textures_capture(&c, MESA_SHADER_VERTEX, 1u << UNIT, 0,
                                                            vertex, &vwhy, &vcap);
        if (cases[n].texel == REFUSED) {
            CHECK(vret == -EOPNOTSUPP && vwhy && strstr(vwhy, cases[n].why));
        } else {
            struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
            CHECK((!fret || cases[n].alone) && !vret && vcap.count == 1 && vcap.resource[0] == r &&
                  vcap.image[0] && !vcap.depth[0] && !vcap.shadow[0]);
            /* each level's own words: its storage, nearest, without gamma or a mip filter */
            for (unsigned k = 0; vertex[UNIT].vertex_levels && k < cases[n].levels; k++)
                CHECK(vertex[UNIT].level_words[k][0][2] == GPU_VA + layout.level_offset[k] &&
                      !(vertex[UNIT].level_words[k][0][0] & (UINT32_C(1) << 27)) &&
                      vertex[UNIT].form.stride_levels == cases[n].levels);
            CHECK((cases[n].alone || cases[n].lod || vertex[UNIT].vertex_levels ||
                   !memcmp(fragment[0].words, vertex[UNIT].words, sizeof(vertex[UNIT].words))) &&
                  (cases[n].alone || fragment[0].handle == vertex[UNIT].handle) &&
                  vertex[UNIT].handle == HANDLE && vertex[UNIT].words[2] >= GPU_VA);
            /* a lambda in USE: the sampler's bias, MIN_LOD, MAX_LOD and the bias limit */
            if (cases[n].lod) {
                const float lod[4] = {sampler.lod_bias, sampler.min_lod, sampler.max_lod, 16.0f};
                CHECK(vertex[UNIT].lod_use && !memcmp(vertex[UNIT].lod, lod, sizeof(lod)));
            }
            CHECK(vertex[UNIT].form.result == cases[n].texel &&
                  (cases[n].alone ||
                   !memcmp(vertex[UNIT].form.swizzle, fragment[0].form.swizzle, 4)));
            /* the unit's form for the program's variant: the texel class and the swizzle */
            poulsback_vertex_forms(1u << UNIT, vertex, forms);
            for (unsigned u = 0; u < SGX535_VERTEX_SAMPLERS; u++) {
                const struct sgx535_vertex_sampler none = {0};
                if (u == UNIT)
                    CHECK(
                        forms[u].texel ==
                            (cases[n].decode ? SGX535_VERTEX_TEXEL_U8X4 : cases[n].texel) &&
                        forms[u].decode == cases[n].decode && forms[u].linear == cases[n].linear &&
                        !memcmp(forms[u].swizzle, vertex[UNIT].form.swizzle, 4) &&
                        forms[u].lod_cutoff == cases[n].cutoff &&
                        forms[u].expand == cases[n].expand && forms[u].lod == cases[n].lod &&
                        forms[u].levels == cases[n].levels && forms[u].mip == cases[n].form_mip &&
                        forms[u].cube == cases[n].cube &&
                        (!forms[u].levels || (forms[u].min_linear == (sampler.min_img_filter ==
                                                                      PIPE_TEX_FILTER_LINEAR) &&
                                              forms[u].mag_linear == (sampler.mag_img_filter ==
                                                                      PIPE_TEX_FILTER_LINEAR))) &&
                        forms[u].target == (target == PIPE_TEXTURE_CUBE ? SGX535_VERTEX_TARGET_CUBE
                                            : target == PIPE_TEXTURE_3D ? SGX535_VERTEX_TARGET_3D
                                                                        : SGX535_VERTEX_TARGET_2D));
                else
                    CHECK(!memcmp(&forms[u], &none, sizeof(none)));
            }
            if (cases[n].rebased)
                CHECK(memcmp(vertex[UNIT].words, before, sizeof(before)));
            if (cases[n].same)
                CHECK(!memcmp(vertex[UNIT].words, before, sizeof(before)));
            if (cases[n].side)
                CHECK(vertex[UNIT].width == cases[n].side &&
                      vertex[UNIT].words[2] ==
                          GPU_VA + layout.level_offset[util_logbase2(edge / cases[n].side)]);
            memcpy(before, vertex[UNIT].words, sizeof(before));
            taken++;
        }
        /* a vertex unit is not kept in the fragment units' cache */
        CHECK(!c.texture_unit[UNIT].resource);
        CHECK(!poulsback_context_texture_capture_release(&vcap));
        CHECK(!poulsback_context_texture_capture_release(&fcap));
        for (unsigned stage = 0; stage < 2; stage++) {
            const mesa_shader_stage s = stage ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
            CHECK(!poulsback_sampler_views_bind(c.samplers, s, stage ? UNIT : 0, 0, 1, NULL));
            CHECK(!poulsback_sampler_states_bind(c.samplers, s, stage ? UNIT : 0, 1, NULL));
        }
        /* nothing is bound at the vertex unit now: refused, nothing held */
        memset(&vcap, 0, sizeof(vcap));
        CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_VERTEX, 1u << UNIT, 0, vertex,
                                                 &vwhy, &vcap) == -EOPNOTSUPP &&
              !vcap.count);
        pipe_sampler_view_reference(&view, NULL);
        poulsback_context_texture_units_release(&c);
        CHECK(r->reference.count == 1); /* neither capture kept anything */
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
    CHECK(taken == 70u && syncs == before_syncs && primes == before_primes);
    printf("poulsback-private-mip: %u vertex unit captures as the fragment unit's, %zu refused\n",
           taken, ARRAY_SIZE(cases) - taken);
}

/* A depth texture on a vertex unit: its planes are read as a B8G8R8A8 stride surface (a packed
 * D24S8), whose depth USE decodes from bytes 0-2 (an expanded form; a bilinear read over four
 * nearest taps) and compares with the reference where the sampler asks, the border depth outside.
 * The fragment unit's capture of the same view and state is what the depth tests above check. */
static void vertex_depth_views(int fd)
{
    static const struct {
        bool min_linear, mag_linear, compare, border;
    } cases[] = {{false, false, false, false},
                 {false, false, true, false},
                 {true, true, false, false},
                 /* a bilinear compare per tap, bordered too (sgx535_vertex_nir_texture) */
                 {true, true, true, false},
                 {true, true, true, true},
                 {false, false, true, true},
                 /* the LOD chooses between two filters */
                 {false, true, false, false},
                 {true, false, true, true}};
    const unsigned before_syncs = syncs, before_primes = primes;
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                        .width0 = 32,
                                        .height0 = 32,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
    depth_sampling = true;
    expected_bytes = poulsback_frame_depth_bytes(description.width0, description.height0);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r && !live_bytes);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    engine_alloc = true;
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    const struct pipe_sampler_view d = {.target = r->target,
                                        .format = r->format,
                                        .swizzle_r = PIPE_SWIZZLE_X,
                                        .swizzle_g = PIPE_SWIZZLE_X,
                                        .swizzle_b = PIPE_SWIZZLE_X,
                                        .swizzle_a = PIPE_SWIZZLE_1};
    struct pipe_sampler_view *view = NULL;
    CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, 0, &view));
    for (unsigned n = 0; n < ARRAY_SIZE(cases); n++) {
        const struct pipe_sampler_state sampler = {
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = cases[n].border ? PIPE_TEX_WRAP_CLAMP_TO_BORDER : PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter =
                cases[n].min_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter =
                cases[n].mag_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .compare_mode =
                cases[n].compare ? PIPE_TEX_COMPARE_R_TO_TEXTURE : PIPE_TEX_COMPARE_NONE,
            .compare_func = PIPE_FUNC_LESS,
            .max_lod = 1000.0f}; /* with 0 every read is magnified: one filter is left */
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture sample[SGX535_VERTEX_SAMPLERS] = {{{0}}};
        const unsigned refs = r->reference.count;
        const char *why = NULL;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, &state));
        const int e =
            poulsback_context_textures_capture(&c, MESA_SHADER_VERTEX, 1u, 0, sample, &why, &cap);
        const bool mixed = cases[n].min_linear != cases[n].mag_linear;
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
        poulsback_vertex_forms(1u, sample, forms);
        CHECK(!e && sample[0].form.result == SGX535_FS_RESULT_D24S8 && forms[0].expand &&
              forms[0].texel == SGX535_VERTEX_TEXEL_D24S8 && forms[0].levels == mixed &&
              forms[0].linear == (cases[n].min_linear && !mixed) &&
              forms[0].min_linear == (mixed && cases[n].min_linear) &&
              forms[0].mag_linear == (mixed && cases[n].mag_linear) &&
              forms[0].wrap[1] == (cases[n].border ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW) &&
              forms[0].compare == (cases[n].compare ? PIPE_FUNC_LESS + 1u : 0u));
        CHECK(!poulsback_context_texture_capture_release(&cap) && r->reference.count == refs);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_VERTEX, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_VERTEX, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    CHECK(!poulsback_ws_render_destroy(c.render) && !indices_live && !context_live && !engine_live);
    CHECK(r->reference.count == 1 && live_bytes == expected_bytes);
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    depth_sampling = false;
    CHECK(syncs == before_syncs && primes == before_primes && sync_objects == sync_destroys);
    printf("poulsback-private-mip: %zu depth textures on a vertex unit\n", ARRAY_SIZE(cases));
}

static struct pipe_resource *slice_test_resource;
static bool slice_test_complete;
static unsigned slice_test_flushes;
static void slice_test_flush(struct pipe_context *context, struct pipe_fence_handle **fence,
                             unsigned flags)
{
    (void)fence;
    (void)flags;
    ++slice_test_flushes;
    if (slice_test_complete)
        CHECK(!poulsback_resource_slice_end(slice_test_resource, context));
}

/* Pending canonical volume is owned even while only its staging frame is open. */
static void slice_owner_fixture(int fd)
{
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 8,
                                              .height0 = 8,
                                              .depth0 = 8,
                                              .array_size = 1,
                                              .last_level = 3,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    CHECK(poulsback_texture_layout(&description, &layout));
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    struct pipe_context writer = {.screen = &screen, .flush = slice_test_flush},
                        other = {.screen = &screen};
    poulsback_resource_context_init(&writer);
    poulsback_resource_context_init(&other);
    CHECK(r && !poulsback_resource_slice_begin(r, &writer));
    CHECK(poulsback_resource_slice_access(r, &writer) == 1);
    CHECK(poulsback_resource_slice_access(r, &other) == -EBUSY);
    CHECK(poulsback_resource_slice_begin(r, &other) == -EBUSY);
    CHECK(poulsback_resource_slice_end(r, &other) == -EINVAL);
    poulsback_resource_slice_hold(r, &other);
    CHECK(poulsback_resource_slice_access(r, &writer) == 1);
    CHECK(!poulsback_resource_slice_end(r, &writer) && !poulsback_resource_slice_access(r, &other));
    CHECK(!poulsback_resource_slice_begin(r, &writer));
    slice_test_resource = r;
    slice_test_complete = false;
    slice_test_flushes = 0;
    const struct pipe_box box = {.width = 1, .height = 1, .depth = 1};
    struct pipe_transfer *transfer = NULL;
    CHECK(!other.texture_map(&other, r, 0, PIPE_MAP_READ, &box, &transfer) && !transfer);
    CHECK(!writer.texture_map(&writer, r, 0, PIPE_MAP_READ, &box, &transfer) && !transfer);
    CHECK(slice_test_flushes == 1 && poulsback_resource_slice_access(r, &writer) == 1);
    slice_test_complete = true;
    CHECK(writer.texture_map(&writer, r, 0, PIPE_MAP_READ, &box, &transfer) && transfer);
    CHECK(slice_test_flushes == 2 && !poulsback_resource_slice_access(r, &writer));
    CHECK(poulsback_resource_slice_begin(r, &writer) == -EBUSY);
    writer.texture_unmap(&writer, transfer);
    CHECK(!poulsback_resource_slice_begin(r, &writer));
    CHECK(!poulsback_resource_generate_mipmap(&other, r, r->format, 0, 3, 0, 0));
    slice_test_complete = false;
    CHECK(!poulsback_resource_generate_mipmap(&writer, r, r->format, 0, 3, 0, 0));
    CHECK(poulsback_resource_slice_access(r, &writer) == 1);
    slice_test_complete = true;
    CHECK(poulsback_resource_generate_mipmap(&writer, r, r->format, 0, 3, 0, 0));
    CHECK(!poulsback_resource_slice_access(r, &writer));
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!poulsback_resource_slice_begin(r, &writer));
        poulsback_resource_slice_hold(r, &writer);
        CHECK(poulsback_resource_slice_access(r, &writer) == -EIO);
        CHECK(poulsback_resource_slice_access(r, &other) == -EIO);
        CHECK(poulsback_resource_slice_end(r, &writer) == -EIO);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    puts("slice owner: reservation, foreign EBUSY, refusal, end and HOLD retention");
}

/* Mesa's software mip generation holds a source and a destination level. */
static void concurrent_levels(int fd)
{
    const struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                              .format = PIPE_FORMAT_R16G16B16A16_FLOAT,
                                              .width0 = 8,
                                              .height0 = 8,
                                              .depth0 = 1,
                                              .array_size = 1,
                                              .last_level = 3,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    CHECK(poulsback_texture_layout(&description, &layout));
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r);
    struct pipe_context context = {.screen = &screen};
    poulsback_resource_context_init(&context);
    const struct pipe_box source = {.width = 8, .height = 8, .depth = 1};
    const struct pipe_box target = {.width = 4, .height = 4, .depth = 1};
    struct pipe_transfer *from = NULL, *to = NULL, *alias = NULL;
    const unsigned sync_before = syncs;
    void *read = context.texture_map(&context, r, 0, PIPE_MAP_READ, &source, &from);
    uint8_t *write = context.texture_map(&context, r, 1, PIPE_MAP_WRITE, &target, &to);
    CHECK(read && write);
    CHECK(!context.texture_map(&context, r, 1, PIPE_MAP_READ, &target, &alias) && !alias &&
          poulsback_resource_domain_error(domain) == -EBUSY);
    memset(write, 0x5a, (size_t)to->stride * 4u);
    context.texture_unmap(&context, from);
    context.texture_unmap(&context, to);
    CHECK(syncs == sync_before); /* no job uses the own image */
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
}
/* Mesa's staging and unsynchronized-map hints keep the canonical allocation and exclusive
 * BEGIN/END owner. They never change a kernel BO flag or permit a second map. */
static void staging_hint_resources(int fd)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_R16G16B16A16_FLOAT,
        PIPE_FORMAT_R32G32B32A32_FLOAT};
    static const unsigned dimensions[][2] = {{32, 32}, {31, 17}, {257, 277}};
    unsigned objects = 0, maps = 0;
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned shape = 0; shape < ARRAY_SIZE(dimensions); shape++)
            for (unsigned texturing = 0; texturing < 2; texturing++) {
                const unsigned width = dimensions[shape][0], height = dimensions[shape][1];
                struct pipe_resource description = {
                    .target = PIPE_TEXTURE_2D,
                    .format = formats[f],
                    .width0 = width,
                    .height0 = height,
                    .depth0 = 1,
                    .array_size = 1,
                    .bind = PIPE_BIND_SAMPLER_VIEW,
                    .usage = PIPE_USAGE_STAGING,
                    .flags = PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED |
                             (texturing ? PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY : 0)};
                struct sgx535_texture_layout layout;
                struct poulsback_ws_layout image;
                const bool laid_out = poulsback_texture_layout(&description, &layout);
                if (laid_out)
                    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
                else {
                    CHECK(poulsback_texture_linear_layout(&description, 0, &image));
                    expected_bytes = ((uint64_t)image.stride * height + 4095u) & ~UINT64_C(4095);
                }
                struct pipe_screen screen = {0};
                struct poulsback_resource_domain *domain;
                CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
                struct pipe_resource *r = screen.resource_create(&screen, &description);
                CHECK(r && r->flags == description.flags && r->usage == PIPE_USAGE_STAGING &&
                      r->format == description.format && live_bytes == expected_bytes);
                const unsigned allocated = creates;
                if (laid_out) {
                    struct pipe_context context = {.screen = &screen};
                    poulsback_resource_context_init(&context);
                    CHECK(context.texture_map && context.texture_unmap);
                    struct pipe_transfer *transfer = NULL, *alias = NULL;
                    const struct pipe_box box = {
                        .width = (int)width, .height = (int16_t)height, .depth = 1};
                    const unsigned sync_before = syncs, export_before = exports;
                    void *pixels = context.texture_map(
                        &context, r, 0, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, &box, &transfer);
                    const unsigned cpp = f == 2 ? 8u : 16u;
                    /* no job samples the own image: nothing to ask the kernel */
                    CHECK(pixels && transfer && transfer->resource == r &&
                          transfer->stride == width * cpp && syncs == sync_before &&
                          exports == export_before);
                    memset(pixels, 0x37, (size_t)transfer->stride * height);
                    CHECK(!context.texture_map(&context, r, 0,
                                               PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED, &box,
                                               &alias) &&
                          !alias && poulsback_resource_domain_error(domain) == -EBUSY);
                    context.texture_unmap(&context, transfer);
                    CHECK(syncs == sync_before && r->reference.count == 1 && creates == allocated &&
                          r->flags == description.flags);
                    maps++;
                }
                screen.resource_destroy(&screen, r);
                CHECK(!live_bytes);
                description.flags |= PIPE_RESOURCE_FLAG_MAP_PERSISTENT;
                CHECK(!screen.resource_create(&screen, &description) && creates == allocated &&
                      !live_bytes);
                CHECK(!poulsback_resource_domain_destroy(domain));
                objects++;
            }
    printf(
        "Staging map hints: %u canonical resources, %u exclusive BEGIN/END pairs; kernel flags unchanged\n",
        objects, maps);
}

static void volume_border_capture(int fd)
{
    static const struct {
        enum pipe_format format;
        uint8_t result;
    } formats[] = {{PIPE_FORMAT_B8G8R8A8_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_B8G8R8X8_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_B5G6R5_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_B4G4R4A4_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_B5G5R5A1_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_B5G5R5X1_UNORM, SGX535_FS_RESULT_U8X4},
                   {PIPE_FORMAT_L8_UNORM, SGX535_FS_RESULT_U8},
                   {PIPE_FORMAT_A8_UNORM, SGX535_FS_RESULT_U8},
                   {PIPE_FORMAT_I8_UNORM, SGX535_FS_RESULT_U8},
                   {PIPE_FORMAT_L8A8_UNORM, SGX535_FS_RESULT_U88},
                   {PIPE_FORMAT_R16G16B16A16_FLOAT, SGX535_FS_RESULT_F16X4},
                   {PIPE_FORMAT_R32G32B32A32_FLOAT, SGX535_FS_RESULT_F32X4}};
    static const unsigned dimensions[][3] = {
        {1, 1, 1}, {8, 8, 1}, {8, 4, 2}, {32, 16, 8}, {128, 64, 2}};
    for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); ++f)
        for (unsigned shape = 0; shape < sizeof(dimensions) / sizeof(dimensions[0]); ++shape) {
            struct pipe_screen screen = {0};
            struct poulsback_resource_domain *domain;
            const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                                      .format = formats[f].format,
                                                      .width0 = dimensions[shape][0],
                                                      .height0 = dimensions[shape][1],
                                                      .depth0 = dimensions[shape][2],
                                                      .array_size = 1,
                                                      .last_level = shape ? 1 : 0,
                                                      .bind = PIPE_BIND_SAMPLER_VIEW};
            struct sgx535_texture_layout layout;
            CHECK(poulsback_texture_layout(&description, &layout));
            expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
            CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
            struct pipe_resource *r = screen.resource_create(&screen, &description);
            CHECK(r && live_bytes == expected_bytes);
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
            for (unsigned level = 0; level <= r->last_level; ++level) {
                const struct pipe_sampler_view descriptor = {
                    .target = PIPE_TEXTURE_3D,
                    .format = r->format,
                    .swizzle_r = PIPE_SWIZZLE_X,
                    .swizzle_g = PIPE_SWIZZLE_Y,
                    .swizzle_b = PIPE_SWIZZLE_Z,
                    .swizzle_a = PIPE_SWIZZLE_W,
                    .u.tex = {.first_level = level, .last_level = level}};
                struct pipe_sampler_view *view = NULL;
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
                /* a mip filter does nothing to a view of one level */
                for (unsigned k = 0; k < 7 * PIPE_TEX_MIPFILTER_NONE + 7; ++k) {
                    const unsigned mask = k % 7 + 1;
                    struct pipe_sampler_state sampler = {
                        .wrap_s = mask & 1u ? PIPE_TEX_WRAP_CLAMP_TO_BORDER : PIPE_TEX_WRAP_REPEAT,
                        .wrap_t = mask & 2u ? PIPE_TEX_WRAP_CLAMP_TO_BORDER : PIPE_TEX_WRAP_REPEAT,
                        .wrap_r = mask & 4u ? PIPE_TEX_WRAP_CLAMP_TO_BORDER : PIPE_TEX_WRAP_REPEAT,
                        .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                        .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                        .min_mip_filter = k / 7,
                        .max_lod = 1000};
                    void *state = NULL;
                    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         &state));
                    struct poulsback_texture_capture capture = {0};
                    struct poulsback_fragment_texture sample = {0};
                    const char *why = NULL;
                    CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                              &sample, &why, &capture));
                    CHECK(capture.count == 1 && capture.resource[0] == r &&
                          sample.handle == HANDLE && sample.form.result == formats[f].result &&
                          (sample.words[1] >> 29) == SGX535_TEXTYPE_3D &&
                          sample.words[2] == GPU_VA + layout.level_offset[level]);
                    for (unsigned k = 0; k < 3; ++k)
                        CHECK(sample.form.wrap[k] ==
                                  (mask >> k & 1u ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW) &&
                              ((sample.words[0] >> (6u - 3u * k)) & 7u) ==
                                  (mask >> k & 1u ? 2u : 0u));
                    CHECK(!poulsback_context_texture_capture_release(&capture));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         NULL));
                    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                }
                /* linear filters: borders under each mip filter, then GL_CLAMP, then one border */
                for (unsigned form = 0; form < 5; ++form) {
                    struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                                         .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                                         .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                                         .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                         .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                                         .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                                         .max_lod = 1000};
                    if (form < 3) {
                        sampler.min_mip_filter = form;
                    } else {
                        sampler.wrap_s = sampler.wrap_t = PIPE_TEX_WRAP_REPEAT;
                        if (form == 3)
                            sampler.wrap_r = PIPE_TEX_WRAP_CLAMP;
                    }
                    void *state = NULL;
                    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         &state));
                    struct poulsback_texture_capture capture = {0};
                    struct poulsback_fragment_texture sample = {0};
                    const char *why = NULL;
                    const int captured = poulsback_context_textures_capture(
                        &c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why, &capture);
                    if (layout.planes == 1 && (!level || form != 3)) {
                        CHECK(!captured && capture.count == 1 && sample.form.linear &&
                              sample.depth == MAX2(dimensions[shape][2] >> level, 1u) &&
                              ((sample.words[0] >> 10) & 15u) == 0);
                        if (form >= 3)
                            CHECK(sample.form.wrap[0] == SGX535_FS_WRAP_HW &&
                                  sample.form.wrap[1] == SGX535_FS_WRAP_HW &&
                                  sample.form.wrap[2] ==
                                      (form == 3 ? SGX535_FS_WRAP_CLAMP : SGX535_FS_WRAP_BORDER));
                        CHECK(!poulsback_context_texture_capture_release(&capture));
                    } else if (form == 3 && layout.planes != 4) {
                        /* filtered GL_CLAMP on a level the unit filters (a level above the
                         * first, or F16 planes): the unit's edge clamp (resources.md "GL_CLAMP
                         * on levels") */
                        CHECK(!captured && capture.count == 1 && !sample.form.linear &&
                              sample.form.wrap[2] == SGX535_FS_WRAP_HW &&
                              (sample.words[0] & 7u) == SGX535_WRAP_CLAMP_TO_EDGE);
                        CHECK(!poulsback_context_texture_capture_release(&capture));
                    } else {
                        CHECK(captured == -EOPNOTSUPP && !capture.count);
                    }
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         NULL));
                    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                }
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
            screen.resource_destroy(&screen, r);
            CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
        }
    puts(
        "POT volume border capture: canonical views, S/T/R masks and all stored result classes passed; no GPU claim");
}

/* Logical 9x7x3 occupies the corresponding corner of a 16x8x4 volume. */
static void padded_volume_capture(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 9,
                                              .height0 = 7,
                                              .depth0 = 3,
                                              .array_size = 1,
                                              .last_level = 2,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    CHECK(poulsback_texture_layout(&description, &layout));
    CHECK(layout.width == 16 && layout.height == 8 && layout.depth == 4 &&
          layout.logical_width == 9 && layout.logical_height == 7 && layout.logical_depth == 3);
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r && live_bytes == expected_bytes);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    const struct pipe_sampler_view descriptor = {.target = PIPE_TEXTURE_3D,
                                                 .format = r->format,
                                                 .swizzle_r = PIPE_SWIZZLE_X,
                                                 .swizzle_g = PIPE_SWIZZLE_Y,
                                                 .swizzle_b = PIPE_SWIZZLE_Z,
                                                 .swizzle_a = PIPE_SWIZZLE_W,
                                                 .u.tex = {.first_level = 0, .last_level = 2}};
    struct pipe_sampler_view *view = NULL;
    CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP,
                                     PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    static const unsigned forms[] = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED,
                                     SGX535_FS_WRAP_HW, SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER};
    for (unsigned mode = 0; mode < 14; mode++) {
        const bool linear = mode >= 5 && mode <= 10;
        const unsigned axis[3] = {mode == 10 ? 2u : mode % 5, mode == 10 ? 2u : (mode + 1u) % 5,
                                  mode == 10 ? 2u : (mode + 2u) % 5};
        struct pipe_sampler_state sampler = {
            .wrap_s = wraps[axis[0]],
            .wrap_t = wraps[axis[1]],
            .wrap_r = wraps[axis[2]],
            .min_img_filter = linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .max_lod = 1000};
        if (mode == 11 || mode == 13)
            sampler.min_mip_filter =
                mode == 11 ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_LINEAR;
        if (mode == 12)
            sampler.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
        void *state = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        int err = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                     &capture);
        if (mode < 11) {
            CHECK(!err && capture.count == 1 && sample.form.padded_volume &&
                  sample.form.linear == linear && sample.width == 9 && sample.height == 7 &&
                  sample.depth == 3 && sample.stored_size[0] == 16 && sample.stored_size[1] == 8 &&
                  sample.stored_size[2] == 4 && (sample.words[1] >> 29) == SGX535_TEXTYPE_3D &&
                  ((sample.words[0] >> 10) & 15u) == 0);
            for (unsigned k = 0; k < 3; k++)
                CHECK(sample.form.wrap[k] ==
                          (linear && axis[k] == 3 ? SGX535_FS_WRAP_CLAMP : forms[axis[k]]) &&
                      ((sample.words[0] >> (6u - 3u * k)) & 7u) == 2u);
            CHECK(!poulsback_context_texture_capture_release(&capture));
            if (!mode) {
                struct pipe_context writer = {.screen = &screen};
                CHECK(!poulsback_resource_slice_begin(r, &writer));
                CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample,
                                                         &why, &capture) == -EBUSY);
                CHECK(!capture.count);
                poulsback_context_texture_units_release(&c);
                CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample,
                                                         &why, &capture) == -EBUSY);
                CHECK(!capture.count);
                CHECK(!poulsback_resource_slice_end(r, &writer));
                CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample,
                                                          &why, &capture));
                CHECK(capture.count == 1);
                CHECK(!poulsback_context_texture_capture_release(&capture));
            }
        } else
            CHECK(err == -EOPNOTSUPP && !capture.count);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    }
    struct pipe_sampler_view upper = descriptor;
    upper.u.tex.first_level = upper.u.tex.last_level = 1;
    struct pipe_sampler_view *upper_view = NULL;
    CHECK(!poulsback_sampler_view_create(c.samplers, r, &upper, &upper_view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &upper_view));
    struct pipe_sampler_state upper_sampler = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_r = PIPE_TEX_WRAP_REPEAT,
                                               .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                               .max_lod = 1000};
    void *upper_state = NULL;
    CHECK(!poulsback_sampler_state_create(c.samplers, &upper_sampler, &upper_state));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &upper_state));
    struct poulsback_texture_capture upper_capture = {0};
    struct poulsback_fragment_texture upper_sample = {0};
    const char *upper_why = NULL;
    CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &upper_sample,
                                              &upper_why, &upper_capture));
    CHECK(upper_capture.count == 1 && upper_sample.form.padded_volume && upper_sample.form.linear &&
          upper_sample.width == 4 && upper_sample.height == 3 && upper_sample.depth == 1 &&
          upper_sample.stored_size[0] == 8 && upper_sample.stored_size[1] == 4 &&
          upper_sample.stored_size[2] == 2 &&
          upper_sample.words[2] == GPU_VA + layout.level_offset[1]);
    CHECK(!poulsback_context_texture_capture_release(&upper_capture));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c.samplers, upper_state));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&upper_view, NULL);
    pipe_sampler_view_reference(&view, NULL);
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
}

/* Mixed min/mag filters on a padded 9x7x3 volume without a mip filter capture as the bilinear
 * form in USE that picks its filter per pixel: the same native words as equal LINEAR filters
 * under the same wraps (no other hardware word), the form's choice recorded. A LOD clamp that
 * leaves one filter captures as that filter for both. GL_CLAMP, a LOD bias and every mip filter
 * stay refused by name. */
static void padded_volume_mixed_capture(int fd)
{
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 31.0f / 8.0f}};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 9,
                                              .height0 = 7,
                                              .depth0 = 3,
                                              .array_size = 1,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    CHECK(poulsback_texture_layout(&description, &layout));
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r);
    struct poulsback_context c = {
        .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    const struct pipe_sampler_view descriptor = {.target = PIPE_TEXTURE_3D,
                                                 .format = r->format,
                                                 .swizzle_r = PIPE_SWIZZLE_X,
                                                 .swizzle_g = PIPE_SWIZZLE_Y,
                                                 .swizzle_b = PIPE_SWIZZLE_Z,
                                                 .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = NULL;
    CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                     PIPE_TEX_WRAP_CLAMP};
    static const unsigned forms[] = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED,
                                     SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER};
    unsigned captures = 0, refusals = 0;
    /* case: 0..3 the wraps from W on S, T, R in turn; 4..6 GL_CLAMP on S, T or R; 7 a LOD
     * bias; 8 a minimum LOD above 0; 9 a maximum LOD of 0; 10 NEAREST_MIPMAP_NEAREST; 11
     * LINEAR_MIPMAP_LINEAR */
    for (unsigned min_linear = 0; min_linear < 2; min_linear++)
        for (unsigned kase = 0; kase < 12; kase++) {
            unsigned axis[3] = {kase % 4u, (kase + 1u) % 4u, (kase + 2u) % 4u};
            if (kase >= 4 && kase <= 6)
                axis[kase - 4u] = 4;
            struct pipe_sampler_state sampler = {
                .wrap_s = wraps[axis[0]],
                .wrap_t = wraps[axis[1]],
                .wrap_r = wraps[axis[2]],
                .min_img_filter = min_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
                .mag_img_filter = min_linear ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
                .min_mip_filter = kase == 10   ? PIPE_TEX_MIPFILTER_NEAREST
                                  : kase == 11 ? PIPE_TEX_MIPFILTER_LINEAR
                                               : PIPE_TEX_MIPFILTER_NONE,
                .lod_bias = kase == 7 ? 1.0f : 0.0f,
                .min_lod = kase == 8 ? 0.5f : -1000.0f,
                .max_lod = kase == 9 ? 0.0f : 1000.0f};
            struct pipe_sampler_state alike = sampler;
            alike.min_img_filter = alike.mag_img_filter = kase == 8   ? sampler.min_img_filter
                                                          : kase == 9 ? sampler.mag_img_filter
                                                                      : PIPE_TEX_FILTER_LINEAR;
            struct poulsback_fragment_texture sample[2] = {{0}, {0}};
            int err[2];
            const char *why = NULL;
            for (unsigned k = 0; k < 2; k++) {
                void *state = NULL;
                struct poulsback_texture_capture capture = {0};
                CHECK(!poulsback_sampler_state_create(c.samplers, k ? &alike : &sampler, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                err[k] = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                            &sample[k], &why, &capture);
                CHECK(err[k] || capture.count == 1);
                if (!err[k])
                    CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                if (!k && err[0])
                    break;
            }
            if (kase == 8 || kase == 9) {
                CHECK(!err[0] && !err[1] && sample[1].form.padded_volume == SGX535_FS_VOLUME_ALIKE);
                CHECK(!memcmp(&sample[0].form, &sample[1].form, sizeof(sample[0].form)) &&
                      !memcmp(sample[0].words, sample[1].words, sizeof(sample[0].words)));
                continue;
            }
            if (kase >= 4) {
                CHECK(err[0] == -EOPNOTSUPP && why && strstr(why, "a padded volume"));
                refusals++;
                continue;
            }
            CHECK(!err[0] && !err[1]);
            CHECK(sample[0].form.padded_volume ==
                      (min_linear ? SGX535_FS_VOLUME_MIN_LINEAR : SGX535_FS_VOLUME_MAG_LINEAR) &&
                  sample[0].form.linear == 1 &&
                  sample[1].form.padded_volume == SGX535_FS_VOLUME_ALIKE &&
                  sample[1].form.linear == 1);
            CHECK(sample[0].width == 9 && sample[0].height == 7 && sample[0].depth == 3 &&
                  sample[0].stored_size[0] == 16 && sample[0].stored_size[1] == 8 &&
                  sample[0].stored_size[2] == 4);
            CHECK(!memcmp(sample[0].words, sample[1].words, sizeof(sample[0].words)));
            for (unsigned k = 0; k < 3; k++)
                CHECK(sample[0].form.wrap[k] == forms[axis[k]] &&
                      sample[1].form.wrap[k] == forms[axis[k]]);
            captures++;
        }
    CHECK(captures == 8 && refusals == 12);
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    printf("padded volume mixed filters: %u captures with the equal-LINEAR words, %u refusals\n",
           captures, refusals);
}

/* Mip filters on padded volumes capture as SGX535_FS_VOLUME_MIP: GL's filters in volume_filter,
 * the view's levels in volume_levels (MAX_LOD's whole part bounds them), the bias and LOD
 * clamp for USE, and each level k's own words. Those are the equal-LINEAR base-level read's
 * under the same wraps with only the level changed: DOUTT0 nearest, no mip filter, clamp or
 * bias; DOUTT1 log2(max(P >> k, 1)) per axis; DOUTT2 the BO's address plus level k's offset.
 * 63x57x67 (7 levels in 64x64x128) and 128x3x3 (8 in 128x4x4) are checked; adjacent levels'
 * words all differ, so a level off by one fails. GL_CLAMP, a border and a U8 chain whose last
 * level reads as B8G8R8A8 (1x3x8's 1x1x1) stay refused by name. */
static void padded_volume_mip_capture(int fd)
{
    static const unsigned shapes[][5] = {{63, 57, 67, 7, PIPE_FORMAT_B8G8R8A8_UNORM},
                                         {128, 3, 3, 8, PIPE_FORMAT_B8G8R8A8_UNORM},
                                         {1, 3, 8, 4, PIPE_FORMAT_L8_UNORM},
                                         {32, 32, 5, 6, PIPE_FORMAT_B8G8R8A8_UNORM}};
    static const unsigned mins[] = {PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR};
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP,
                                     PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    static const unsigned forms[] = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED,
                                     SGX535_FS_WRAP_HW};
    unsigned captures = 0, refusals = 0, levels_checked = 0;
    for (unsigned shape = 0; shape < ARRAY_SIZE(shapes); shape++) {
        const bool u8 = shapes[shape][4] == PIPE_FORMAT_L8_UNORM;
        const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                                  .format = (enum pipe_format)shapes[shape][4],
                                                  .width0 = shapes[shape][0],
                                                  .height0 = shapes[shape][1],
                                                  .depth0 = shapes[shape][2],
                                                  .array_size = 1,
                                                  .last_level = shapes[shape][3] - 1u,
                                                  .bind = PIPE_BIND_SAMPLER_VIEW};
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&description, &layout));
        /* the U8 chain's last level sits two bytes past a word: its words name B8G8R8A8 */
        CHECK(!u8 || (layout.levels == 4 && (layout.level_offset[3] & 3u) == 2u));
        expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
        struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 31.0f / 8.0f}};
        struct poulsback_resource_domain *domain;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create(&screen, &description);
        CHECK(r);
        struct poulsback_context c = {
            .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        const struct pipe_sampler_view descriptor = {
            .target = PIPE_TEXTURE_3D,
            .format = r->format,
            .swizzle_r = PIPE_SWIZZLE_X,
            .swizzle_g = PIPE_SWIZZLE_Y,
            .swizzle_b = PIPE_SWIZZLE_Z,
            .swizzle_a = PIPE_SWIZZLE_W,
            .u.tex = {.first_level = 0, .last_level = r->last_level}};
        struct pipe_sampler_view *view = NULL;
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        /* case: the 8 filter pairs over the wrap rotations; 8 a bias, LOD clamp and MAX_LOD
         * 2.5; 9..11 GL_CLAMP on S, T or R; 12 a border on R; 13 a MAX_LOD of 0, which leaves
         * the NEAREST of two filters: the form that takes a shader's bias */
        for (unsigned kase = 0; kase < 14; kase++) {
            const unsigned filter = kase < 8 ? kase : kase == 13 ? 1u : 7u;
            const bool refused = kase >= 9 && kase <= 12;
            unsigned axis[3] = {kase % 3u, (kase + 1u) % 3u, (kase + 2u) % 3u};
            if (refused)
                axis[kase == 12 ? 2u : kase - 9u] = kase == 12 ? 4u : 3u;
            struct pipe_sampler_state sampler = {.wrap_s = wraps[axis[0]],
                                                 .wrap_t = wraps[axis[1]],
                                                 .wrap_r = wraps[axis[2]],
                                                 .min_img_filter = mins[filter & 1u],
                                                 .mag_img_filter = mins[filter >> 1 & 1u],
                                                 .min_mip_filter = filter & 4u
                                                                       ? PIPE_TEX_MIPFILTER_LINEAR
                                                                       : PIPE_TEX_MIPFILTER_NEAREST,
                                                 .lod_bias = kase == 8 ? 1.25f : 0.0f,
                                                 .min_lod = kase == 8 ? 1.5f : -1000.0f,
                                                 .max_lod = kase == 8    ? 2.5f
                                                            : kase == 13 ? 0.0f
                                                                         : 1000.0f};
            struct pipe_sampler_state alike = sampler;
            alike.min_img_filter = alike.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
            alike.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
            alike.lod_bias = 0.0f, alike.min_lod = -1000.0f, alike.max_lod = 1000.0f;
            struct poulsback_fragment_texture sample[2] = {{0}, {0}};
            int err[2] = {0, 0};
            const char *why = NULL;
            for (unsigned k = 0; k < 2; k++) {
                void *state = NULL;
                struct poulsback_texture_capture capture = {0};
                CHECK(!poulsback_sampler_state_create(c.samplers, k ? &alike : &sampler, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                err[k] = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                            &sample[k], &why, &capture);
                CHECK(err[k] || capture.count == 1);
                if (!err[k])
                    CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                if (!k && err[0])
                    break;
            }
            /* a fractional MAX_LOD still reads the level above it: the whole chain, so the U8
             * chain's last level refuses case 8 too */
            if (u8 || refused) {
                CHECK(err[0] == -EOPNOTSUPP && why &&
                      strstr(why, !refused ? "a mip-filtered padded volume level whose words "
                                             "name another read format"
                                           : "a mip-filtered read without GL_CLAMP"));
                refusals++;
                continue;
            }
            const unsigned levels = shapes[shape][3];
            CHECK(!err[0] && !err[1]);
            CHECK(sample[0].form.padded_volume == SGX535_FS_VOLUME_MIP &&
                  sample[0].form.linear == 1 && sample[0].form.volume_levels == levels &&
                  sample[0].form.volume_filter == filter && !sample[0].form.stride_levels &&
                  sample[1].form.padded_volume == SGX535_FS_VOLUME_ALIKE);
            const float lod[4] = {sampler.lod_bias, sampler.min_lod, sampler.max_lod, 31.0f / 8.0f};
            CHECK(!memcmp(sample[0].lod, lod, sizeof(lod)));
            for (unsigned k = 0; k < 3; k++)
                CHECK(sample[0].form.wrap[k] == forms[axis[k]]);
            /* level 0: the equal-LINEAR read's words, which the sampler's own words repeat */
            CHECK(!memcmp(sample[0].level_words[0][0], sample[1].words, sizeof(sample[1].words)) &&
                  !memcmp(sample[0].words, sample[1].words, sizeof(sample[1].words)));
            CHECK((sample[1].words[0] >> 9 & 0xfffu) == 0 &&
                  (sample[1].words[0] >> 21 & 63u) == 31);
            uint32_t want[SGX535_FS_MAX_VOLUME_LEVELS][3];
            for (unsigned k = 0; k < levels; k++) {
                const uint32_t w = MAX2(layout.width >> k, 1u), h = MAX2(layout.height >> k, 1u),
                               d = MAX2(layout.depth >> k, 1u);
                want[k][0] = sample[1].words[0];
                want[k][1] = (uint32_t)SGX535_TEXTYPE_3D << 29 | (sample[1].words[1] & 31u << 24) |
                             (uint32_t)util_logbase2(w) << 16 | (uint32_t)util_logbase2(d) << 12 |
                             (uint32_t)util_logbase2(h);
                want[k][2] = GPU_VA + layout.level_offset[k];
                CHECK(!memcmp(sample[0].level_words[k][0], want[k], sizeof(want[k])));
                CHECK(!k || (want[k][1] != want[k - 1u][1] || want[k][2] != want[k - 1u][2]));
                levels_checked++;
            }
            if (!kase && shape == 0)
                CHECK(want[1][1] ==
                          (want[0][1] & ~UINT32_C(0xfffff)) + (5u << 16 | 6u << 12 | 5u) &&
                      want[1][2] == GPU_VA + 0x200000u && (want[6][1] & 0xfffffu) == 1u << 12);
            captures++;
        }
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        poulsback_context_texture_units_release(&c);
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
    CHECK(captures == 30 && refusals == 26 && levels_checked == 10 * 7 + 10 * 8 + 10 * 6);
    printf("padded volume mip filters: %u captures (%u levels' words), %u refusals\n", captures,
           levels_checked, refusals);
}

/* Native mip addresses retain the parent's physical axes: repadding logical
 * 9x7x6 at base1 would produce4x4x4, but its stored view is8x4x4. The sampler's
 * logical extents and emitted address must describe that same selected level. */
static void padded_volume_baselevels(int fd)
{
    static const unsigned dimensions[][4] = {{9, 7, 6, 3}, {32, 32, 6, 5}, {127, 65, 33, 6},
                                             {1, 3, 7, 2}, {17, 1, 3, 4},  {32, 1, 3, 5}};
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B5G6R5_UNORM,
        PIPE_FORMAT_B4G4R4A4_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_L8_UNORM,
        PIPE_FORMAT_A8_UNORM,       PIPE_FORMAT_I8_UNORM,       PIPE_FORMAT_L8A8_UNORM};
    static const unsigned wrapping[] = {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_REPEAT,
                                        PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    unsigned captures = 0;
    for (unsigned format = 0; format < ARRAY_SIZE(formats); format++)
        for (unsigned shape = 0; shape < ARRAY_SIZE(dimensions); shape++) {
            const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                                      .format = formats[format],
                                                      .width0 = dimensions[shape][0],
                                                      .height0 = dimensions[shape][1],
                                                      .depth0 = dimensions[shape][2],
                                                      .array_size = 1,
                                                      .last_level = dimensions[shape][3],
                                                      .bind = PIPE_BIND_SAMPLER_VIEW};
            struct sgx535_texture_layout layout;
            CHECK(poulsback_texture_layout(&description, &layout));
            expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
            struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 31.0f / 8.0f}};
            struct poulsback_resource_domain *domain;
            CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
            struct pipe_resource *r = screen.resource_create(&screen, &description);
            CHECK(r);
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
            for (unsigned base = 1; base <= r->last_level; base++) {
                const struct pipe_sampler_view descriptor = {
                    .target = PIPE_TEXTURE_3D,
                    .format = r->format,
                    .swizzle_r = PIPE_SWIZZLE_X,
                    .swizzle_g = PIPE_SWIZZLE_Y,
                    .swizzle_b = PIPE_SWIZZLE_Z,
                    .swizzle_a = PIPE_SWIZZLE_W,
                    .u.tex = {.first_level = base, .last_level = r->last_level}};
                struct pipe_sampler_view *view = NULL;
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
                for (unsigned filter = 0; filter < 2; filter++)
                    for (unsigned w = 0; w < ARRAY_SIZE(wrapping); w++)
                        for (unsigned lod = 0; lod < 2; lod++) {
                            const struct pipe_sampler_state sampler = {
                                .wrap_s = wrapping[w],
                                .wrap_t = wrapping[w],
                                .wrap_r = wrapping[w],
                                .min_img_filter =
                                    filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
                                .mag_img_filter =
                                    filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
                                .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                .min_lod = lod ? 1000 : -1000,
                                .max_lod = 1000,
                                .lod_bias = lod ? 4 : -4};
                            void *state = NULL;
                            CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT,
                                                                 0, 1, &state));
                            struct poulsback_fragment_texture fresh = {0};
                            for (unsigned cached = 0; cached < 2; cached++) {
                                struct poulsback_texture_capture capture = {0};
                                struct poulsback_fragment_texture sample = {0};
                                const char *why = NULL;
                                CHECK(!poulsback_context_textures_capture(
                                    &c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why, &capture));
                                CHECK(capture.count == 1 && sample.handle == HANDLE &&
                                      sample.form.padded_volume && sample.form.linear == !!filter);
                                CHECK(sample.width == u_minify(r->width0, base) &&
                                      sample.height == u_minify(r->height0, base) &&
                                      sample.depth == u_minify(r->depth0, base));
                                CHECK(sample.stored_size[0] == u_minify(layout.width, base) &&
                                      sample.stored_size[1] == u_minify(layout.height, base) &&
                                      sample.stored_size[2] == u_minify(layout.depth, base));
                                unsigned address = GPU_VA + layout.level_offset[base];
                                const bool wide_last = address & 3u;
                                CHECK(sample.words[2] == (wide_last ? address - 2u : address));
                                CHECK((sample.words[1] >> 29) == SGX535_TEXTYPE_3D &&
                                      ((sample.words[0] >> 9) & 1u) == 0 &&
                                      ((sample.words[0] >> 10) & 15u) == 0);
                                /* The parent's32x32x6 chain, selected at B1..5:
                                 * original offsets and DOUTT1 physical axes. */
                                if (!format && shape == 1) {
                                    static const uint32_t offset[] = {32768, 36864, 37376, 37440,
                                                                      37456};
                                    static const uint32_t dimensions[] = {0x2c042004u, 0x2c031003u,
                                                                          0x2c020002u, 0x2c010001u,
                                                                          0x2c000000u};
                                    CHECK(sample.words[2] == GPU_VA + offset[base - 1u] &&
                                          sample.words[1] == dimensions[base - 1u]);
                                    CHECK(sample.words[0] ==
                                          (lod ? UINT32_C(0x07c00092) : UINT32_C(0x00000092)));
                                }
                                if (!format && !shape && base == 1)
                                    CHECK(sample.width == 4 && sample.stored_size[0] == 8 &&
                                          sample.depth == 3 && sample.stored_size[2] == 4);
                                if (cached)
                                    CHECK(!memcmp(&fresh, &sample, sizeof(sample)));
                                else
                                    fresh = sample;
                                CHECK(!poulsback_context_texture_capture_release(&capture));
                                captures++;
                            }
                            if (!filter && !w && !lod) {
                                struct pipe_sampler_view zero = descriptor;
                                zero.u.tex.first_level = 0;
                                struct pipe_sampler_view *zero_view = NULL;
                                CHECK(!poulsback_sampler_view_create(c.samplers, r, &zero,
                                                                     &zero_view));
                                CHECK(!poulsback_sampler_views_bind(
                                    c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &zero_view));
                                struct poulsback_texture_capture capture = {0};
                                struct poulsback_fragment_texture rebound = {0};
                                const char *why = NULL;
                                CHECK(!poulsback_context_textures_capture(
                                    &c, MESA_SHADER_FRAGMENT, 1, 0, &rebound, &why, &capture));
                                CHECK(rebound.width == r->width0 && rebound.depth == r->depth0);
                                CHECK(!poulsback_context_texture_capture_release(&capture));
                                CHECK(!poulsback_sampler_views_bind(
                                    c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
                                CHECK(!poulsback_context_textures_capture(
                                    &c, MESA_SHADER_FRAGMENT, 1, 0, &rebound, &why, &capture));
                                CHECK(!memcmp(&fresh, &rebound, sizeof(rebound)));
                                CHECK(!poulsback_context_texture_capture_release(&capture));
                                pipe_sampler_view_reference(&zero_view, NULL);
                                captures += 2;
                            }
                            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT,
                                                                 0, 1, NULL));
                            CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                        }
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
            screen.resource_destroy(&screen, r);
            CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
        }
    printf(
        "NPOT base-level views: %u fresh/cached captures, original physical axes and mip spans\n",
        captures);
}

/* A float texture's filtered 2D read, from its sampler as the capture reads it. RGBA16F's two
 * planes are filtered by the texture unit under the hardware's wraps (a twiddled texture's
 * REPEAT, MIRRORED_REPEAT and CLAMP_TO_EDGE, a stride surface's CLAMP_TO_EDGE: min and mag
 * LINEAR in DOUTT0, no USE form). Every other filtered read of one level is USE's bilinear
 * read over nearest hardware reads (form.linear, DOUTT0's filters 0): a stride surface's
 * repeats, GL_CLAMP and CLAMP_TO_BORDER, and every wrap of RGBA32F, which the unit does not
 * filter. Where one of the two filters is nearest, that read chooses by the LOD (depth_levels 1).
 * RGBA32F filtered across levels has no form. */
struct float_row {
    unsigned format, shape; /* index into the format and shape tables */
    unsigned wrap_s, wrap_t, min, mag, mip, first_level;
    bool refused;
    float max_lod; /* 0: none */
};
enum { F16, F32 };
/* One axis's form wrap and DOUTT0 address mode for WRAP: USE wraps what the unit cannot (a
 * stride surface's repeats, a border, GL_CLAMP once filtered), the unit the rest. */
static void float_axis(bool stride, bool linear, unsigned wrap, uint8_t *form, unsigned *mode)
{
    *form = SGX535_FS_WRAP_HW;
    *mode = SGX535_WRAP_CLAMP_TO_EDGE;
    if (wrap == PIPE_TEX_WRAP_REPEAT || wrap == PIPE_TEX_WRAP_MIRROR_REPEAT) {
        const bool repeat = wrap == PIPE_TEX_WRAP_REPEAT;
        if (stride)
            *form = repeat ? SGX535_FS_WRAP_REPEAT : SGX535_FS_WRAP_MIRRORED;
        else
            *mode = repeat ? SGX535_WRAP_REPEAT : SGX535_WRAP_MIRRORED_REPEAT;
    } else if (wrap == PIPE_TEX_WRAP_CLAMP && linear)
        *form = SGX535_FS_WRAP_CLAMP;
    else if (wrap == PIPE_TEX_WRAP_CLAMP_TO_BORDER)
        *form = SGX535_FS_WRAP_BORDER;
}

static void float_row_check(struct poulsback_context *c, struct pipe_resource *r,
                            const struct sgx535_texture_layout *layout, const struct float_row *k)
{
    enum { UNIT = 3 };
    static const unsigned results[] = {SGX535_FS_RESULT_F16X4, SGX535_FS_RESULT_F32X4};
    const bool stride = layout->type == SGX535_TEXTYPE_STRIDE,
               one = k->mip == PIPE_TEX_MIPFILTER_NONE || k->first_level == r->last_level ||
                     (k->mip == PIPE_TEX_MIPFILTER_NEAREST && k->max_lod == 0.5f),
               filtered =
                   k->min == PIPE_TEX_FILTER_LINEAR && k->mag == PIPE_TEX_FILTER_LINEAR && one,
               two = k->min != k->mag && one,
               clamped = filtered || (two && (stride || k->format == F32));
    const unsigned mip = k->mip == PIPE_TEX_MIPFILTER_NONE ? 0u : k->mip + 1u; /* the form's */
    bool levels_read = k->refused; /* in a vertex program */
    const struct pipe_sampler_state sampler = {.wrap_s = k->wrap_s,
                                               .wrap_t = k->wrap_t,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = k->min,
                                               .mag_img_filter = k->mag,
                                               .min_mip_filter = k->mip,
                                               .max_lod = k->max_lod > 0 ? k->max_lod : 1000};
    const struct pipe_sampler_view d = {
        .target = r->target,
        .format = r->format,
        .swizzle_r = PIPE_SWIZZLE_X,
        .swizzle_g = PIPE_SWIZZLE_Y,
        .swizzle_b = PIPE_SWIZZLE_Z,
        .swizzle_a = PIPE_SWIZZLE_W,
        .u.tex = {.first_level = k->first_level, .last_level = r->last_level}};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_texture_capture capture = {0};
    struct poulsback_fragment_texture sample[SGX535_FS_MAX_SAMPLERS] = {{{0}}};
    const char *why = NULL;
    void *state = NULL;
    CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, &state));
    CHECK(!poulsback_sampler_view_create(c->samplers, r, &d, &view));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    const int e =
        poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1u, 0, sample, &why, &capture);
    if (k->refused) {
        CHECK(e == -EOPNOTSUPP && !capture.count && why &&
              strstr(why, "a filtered RGBA32F texture"));
    } else {
        uint8_t form[2];
        unsigned mode[2];
        float_axis(stride, clamped, k->wrap_s, &form[0], &mode[0]);
        float_axis(stride, clamped, k->wrap_t, &form[1], &mode[1]);
        /* the unit filters RGBA16F's planes when no wrap is USE's; USE reads every other
         * filtered read, nearest in the unit */
        const bool use = (filtered || two) && (k->format == F32 || form[0] || form[1]);
        levels_read = two && use;
        CHECK(sample[0].form.depth_levels == levels_read &&
              (!levels_read ||
               (sample[0].form.depth_min_linear == (k->min == PIPE_TEX_FILTER_LINEAR) &&
                sample[0].form.depth_mag_linear == (k->mag == PIPE_TEX_FILTER_LINEAR) &&
                sample[0].form.depth_mip == mip)));
        CHECK(!e && capture.count == 1 && capture.resource[0] == r);
        CHECK(sample[0].handle == HANDLE && sample[0].form.result == results[k->format] &&
              sample[0].plane_bytes == layout->plane_bytes &&
              layout->planes == 2u + 2u * k->format);
        CHECK(sample[0].form.linear == use && sample[0].form.wrap[0] == form[0] &&
              sample[0].form.wrap[1] == form[1] && !sample[0].form.wrap[2]);
        CHECK(((sample[0].words[0] >> 10) & 15u) == (use ? 0u : k->min | k->mag << 2) &&
              ((sample[0].words[0] >> 6) & 7u) == mode[0] &&
              ((sample[0].words[0] >> 3) & 7u) == mode[1]);
        CHECK((sample[0].words[1] >> 29) == (stride ? SGX535_TEXTYPE_STRIDE : SGX535_TEXTYPE_2D) &&
              sample[0].words[2] == GPU_VA + layout->level_offset[k->first_level]);
        if (stride && k->mip == PIPE_TEX_MIPFILTER_NEAREST) {
            uint32_t storage = 0;
            CHECK(poulsback_texture_storage_bytes(layout, &storage));
            CHECK(sample[0].form.stride_levels == r->last_level + 1u);
            for (unsigned level = 0; level <= r->last_level; level++)
                for (unsigned plane = 0; plane < layout->planes; plane++) {
                    const uint32_t *words = sample[0].level_words[level][plane];
                    const uint32_t offset =
                        plane * layout->plane_bytes + layout->level_offset[level];
                    CHECK(words[2] == GPU_VA + offset);
                    CHECK((uint64_t)words[2] - GPU_VA + layout->level_bytes[level] <= storage);
                    CHECK((words[1] >> 29) == SGX535_TEXTYPE_STRIDE);
                    const unsigned side = 257u >> level ? 257u >> level : 1u;
                    CHECK((words[1] & 0xffffffu) == ((side - 1u) << 12 | (side - 1u)));
                    CHECK(!(words[0] & (15u << 10 | 1u << 9)));
                }
        }
    }
    CHECK(!poulsback_context_texture_capture_release(&capture));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    /* USE clamps a vertex read's LOD to a fractional MAX_LOD, so its words name the whole view and
     * a filtered RGBA32F read takes each level by itself */
    levels_read |= k->format == F32 && k->max_lod > 0 && (filtered || two);
    /* the vertex unit reads the same view the same way: the float planes, a USE wrap or filter
     * made in USE (an expanded form); a chain of stride levels through each level's words, GL's
     * level made in USE */
    if (!levels_read) {
        struct poulsback_texture_capture vertex_capture = {0};
        struct poulsback_fragment_texture vertex[SGX535_VERTEX_SAMPLERS] = {{{0}}};
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, &state));
        CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, 0, &view));
        const int ve = poulsback_context_textures_capture(c, MESA_SHADER_VERTEX, 1u << UNIT, 0,
                                                          vertex, &why, &vertex_capture);
        poulsback_vertex_forms(1u << UNIT, vertex, forms);
        if (sample[0].form.stride_levels) {
            CHECK(!ve && vertex[UNIT].form.stride_levels == sample[0].form.stride_levels &&
                  forms[UNIT].expand && forms[UNIT].levels == sample[0].form.stride_levels &&
                  forms[UNIT].texel == results[k->format]);
        } else {
            CHECK(!ve && vertex[UNIT].form.linear == sample[0].form.linear &&
                  !memcmp(vertex[UNIT].form.wrap, sample[0].form.wrap, 3) &&
                  (vertex[UNIT].lod_use ||
                   /* two filters over rows take their distance off a fragment read's bias alone */
                   (vertex[UNIT].words[0] ==
                        sample[0].words[0] + ((uint32_t)sample[0].rows_bias << 21) &&
                    !memcmp(vertex[UNIT].words + 1, sample[0].words + 1,
                            sizeof(sample[0].words) - sizeof(sample[0].words[0])))));
            CHECK(forms[UNIT].expand && forms[UNIT].texel == results[k->format] &&
                  forms[UNIT].linear == sample[0].form.linear);
        }
        CHECK(!poulsback_context_texture_capture_release(&vertex_capture));
        CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 0, 1, NULL));
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, NULL));
    } else {
        /* a vertex read of a filtered RGBA32F 2D texture, or under two filters: its levels from the
         * view's first, each through its own nearest words, GL's filters and mip filter made in
         * USE */
        struct poulsback_texture_capture vertex_capture = {0};
        struct poulsback_fragment_texture vertex[SGX535_VERTEX_SAMPLERS] = {{{0}}};
        struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
        const bool chain = k->mip != PIPE_TEX_MIPFILTER_NONE && r->last_level > k->first_level;
        const unsigned levels = chain ? r->last_level - k->first_level + 1u : 1u;
        /* a MAX_LOD at the cutoff: every read is magnified, by the one filter of that */
        const bool magnified = k->min == PIPE_TEX_FILTER_NEAREST &&
                               k->mag == PIPE_TEX_FILTER_LINEAR &&
                               k->mip == PIPE_TEX_MIPFILTER_NEAREST && k->max_lod == 0.5f;
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, &state));
        CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, 0, &view));
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_VERTEX, 1u << UNIT, 0, vertex,
                                                  &why, &vertex_capture));
        poulsback_vertex_forms(1u << UNIT, vertex, forms);
        if (magnified)
            CHECK(!vertex[UNIT].vertex_levels && forms[UNIT].linear && !forms[UNIT].levels &&
                  forms[UNIT].texel == results[k->format] &&
                  vertex[UNIT].words[2] == GPU_VA + layout->level_offset[k->first_level]);
        else
            CHECK(vertex[UNIT].vertex_levels && vertex[UNIT].form.stride_levels == levels &&
                  forms[UNIT].expand && forms[UNIT].texel == results[k->format] &&
                  forms[UNIT].levels == levels && forms[UNIT].mip == (chain ? mip : 0u) &&
                  forms[UNIT].min_linear == (k->min == PIPE_TEX_FILTER_LINEAR) &&
                  forms[UNIT].mag_linear == (k->mag == PIPE_TEX_FILTER_LINEAR) &&
                  !forms[UNIT].linear);
        for (unsigned level = 0; level < levels && !magnified; level++)
            for (unsigned p = 0; p < layout->planes; p++)
                CHECK(vertex[UNIT].level_words[level][p][2] ==
                          GPU_VA + layout->level_offset[k->first_level + level] +
                              p * layout->plane_bytes &&
                      !((vertex[UNIT].level_words[level][p][0] >> 10) & 15u));
        CHECK(!poulsback_context_texture_capture_release(&vertex_capture));
        CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 0, 1, NULL));
        CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_VERTEX, UNIT, 1, NULL));
    }
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_state_delete(c->samplers, state));
}

static void float_filter_capture(int fd)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_R16G16B16A16_FLOAT,
                                               PIPE_FORMAT_R32G32B32A32_FLOAT};
    /* a POT texture of one level and a chain (twiddled), an odd-sized one (a stride surface) */
    static const struct {
        unsigned width, height, last_level;
    } shapes[] = {{32, 32, 0}, {32, 32, 5}, {33, 17, 0}, {257, 257, 8}};
    static const unsigned wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                     PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_CLAMP,
                                     PIPE_TEX_WRAP_CLAMP_TO_BORDER};
#define N PIPE_TEX_FILTER_NEAREST
#define L PIPE_TEX_FILTER_LINEAR
#define NONE PIPE_TEX_MIPFILTER_NONE
#define NEAR PIPE_TEX_MIPFILTER_NEAREST
#define LIN PIPE_TEX_MIPFILTER_LINEAR
#define EDGE PIPE_TEX_WRAP_CLAMP_TO_EDGE
#define BORDER PIPE_TEX_WRAP_CLAMP_TO_BORDER
    /* what has no form (RGBA32F: a filter across levels) and the reads next to it that do: a mip
     * filter does nothing to a view of one level, which may be a chain's last */
    static const struct float_row rows[] = {
        {F32, 0, EDGE, EDGE, L, L, LIN, 0, false},
        {F32, 0, EDGE, EDGE, N, L, NEAR, 0, false},
        {F32, 1, EDGE, EDGE, L, N, LIN, 5, false},
        {F32, 1, EDGE, EDGE, L, L, LIN, 0, true},
        {F32, 1, EDGE, EDGE, N, N, LIN, 0, true},
        {F32, 0, EDGE, EDGE, N, N, LIN, 0, false},
        {F32, 1, EDGE, EDGE, L, L, NEAR, 0, true},
        {F32, 1, EDGE, EDGE, N, L, NONE, 1, false},
        {F32, 1, EDGE, EDGE, L, L, NONE, 1, false},
        {F32, 1, EDGE, EDGE, L, L, LIN, 0, true, 0.5f},
        {F32, 1, EDGE, EDGE, L, L, NEAR, 0, false, 0.5f},
        {F32, 1, EDGE, EDGE, L, N, NEAR, 0, false, 0.5f},
        {F32, 1, EDGE, EDGE, N, N, NEAR, 0, false},
        {F32, 1, PIPE_TEX_WRAP_REPEAT, EDGE, N, N, NONE, 1, false},
        {F32, 1, EDGE, EDGE, L, L, NONE, 0, false},
        {F16, 1, EDGE, EDGE, L, L, LIN, 0, false},
        {F16, 1, EDGE, EDGE, L, N, NEAR, 0, false},
        {F16, 2, EDGE, EDGE, L, L, NONE, 0, false},
        {F16, 0, BORDER, EDGE, L, L, LIN, 0, false},
        {F16, 1, EDGE, BORDER, L, L, NONE, 1, false},
        {F16, 1, BORDER, BORDER, L, L, NEAR, 5, false},
    };
#undef N
#undef L
#undef NONE
#undef NEAR
#undef LIN
#undef EDGE
#undef BORDER
    unsigned captures = 0;
    for (unsigned f = 0; f < 2; f++)
        for (unsigned shape = 0; shape < ARRAY_SIZE(shapes); shape++) {
            struct pipe_screen screen = {0};
            struct poulsback_resource_domain *domain;
            const struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                                      .format = formats[f],
                                                      .width0 = shapes[shape].width,
                                                      .height0 = shapes[shape].height,
                                                      .depth0 = 1,
                                                      .array_size = 1,
                                                      .last_level = shapes[shape].last_level,
                                                      .bind = PIPE_BIND_SAMPLER_VIEW};
            struct sgx535_texture_layout layout;
            uint32_t bytes;
            CHECK(poulsback_texture_layout(&description, &layout) &&
                  poulsback_texture_storage_bytes(&layout, &bytes));
            expected_bytes = ((uint64_t)bytes + 4095u) & ~UINT64_C(4095);
            CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
            struct pipe_resource *r = screen.resource_create(&screen, &description);
            CHECK(r && live_bytes == expected_bytes);
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
            /* every wrap pair, under every pair of filters, one level */
            for (unsigned s = 0; shape != 3 && s < ARRAY_SIZE(wraps); s++)
                for (unsigned t = 0; t < ARRAY_SIZE(wraps); t++)
                    for (unsigned linear = 0; linear < 4; linear++) {
                        const unsigned min = linear & 1u ? PIPE_TEX_FILTER_LINEAR
                                                         : PIPE_TEX_FILTER_NEAREST,
                                       mag = linear >> 1 ? PIPE_TEX_FILTER_LINEAR
                                                         : PIPE_TEX_FILTER_NEAREST;
                        const struct float_row row = {
                            f, shape, wraps[s], wraps[t], min, mag, PIPE_TEX_MIPFILTER_NONE,
                            0, false, 0};
                        float_row_check(&c, r, &layout, &row);
                        captures++;
                    }
            if (shape == 3) {
                const struct float_row row = {f,
                                              shape,
                                              PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                              PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                              PIPE_TEX_FILTER_NEAREST,
                                              PIPE_TEX_FILTER_NEAREST,
                                              PIPE_TEX_MIPFILTER_NEAREST,
                                              0,
                                              false,
                                              0};
                float_row_check(&c, r, &layout, &row);
                captures++;
            }
            for (unsigned n = 0; n < ARRAY_SIZE(rows); n++)
                if (rows[n].format == f && rows[n].shape == shape) {
                    float_row_check(&c, r, &layout, &rows[n]);
                    captures++;
                }
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
            screen.resource_destroy(&screen, r);
            CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
        }
    printf("Float filtering: %u captures (RGBA16F by the unit under its wraps, the rest in USE); "
           "no GPU claim\n",
           captures);
}

/* The last level of a U8 chain (L8, A8, I8) whose largest side is its own lies two bytes past a
 * boundary: a view of it is read as the R channel of a 1x1 B8G8R8A8 texel at the boundary below
 * (result U8X4, no channel replication), by BASE_LEVEL or by the MIN_LOD rebase, with the same
 * swizzle as the level before it, which is read as U8 at its own address. */
static void u8_last_level_capture(int fd)
{
    static const struct {
        enum pipe_format format;
        uint8_t swizzle[4];
    } formats[] = {
#define SW(r, g, b, a)                                                                             \
    {                                                                                              \
        SGX535_FS_SWIZZLE_##r, SGX535_FS_SWIZZLE_##g, SGX535_FS_SWIZZLE_##b, SGX535_FS_SWIZZLE_##a \
    }
        {PIPE_FORMAT_L8_UNORM, SW(R, R, R, ONE)},
        {PIPE_FORMAT_A8_UNORM, SW(ZERO, ZERO, ZERO, R)},
        {PIPE_FORMAT_I8_UNORM, SW(R, R, R, R)}
#undef SW
    };
    static const struct {
        enum pipe_texture_target target;
        unsigned size[3], last_level;
    } shapes[] = {{PIPE_TEXTURE_2D, {64, 16, 1}, 6},
                  {PIPE_TEXTURE_2D, {1, 2, 1}, 1},
                  {PIPE_TEXTURE_3D, {8, 2, 2}, 3}};
    unsigned captures = 0;
    for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); ++f)
        for (unsigned shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); ++shape) {
            struct pipe_screen screen = {0};
            struct poulsback_resource_domain *domain;
            const unsigned last = shapes[shape].last_level;
            const struct pipe_resource description = {.target = shapes[shape].target,
                                                      .format = formats[f].format,
                                                      .width0 = shapes[shape].size[0],
                                                      .height0 = shapes[shape].size[1],
                                                      .depth0 = shapes[shape].size[2],
                                                      .array_size = 1,
                                                      .last_level = last,
                                                      .bind = PIPE_BIND_SAMPLER_VIEW};
            struct sgx535_texture_layout layout;
            CHECK(poulsback_texture_layout(&description, &layout));
            CHECK(layout.level_offset[last] % 4u == 2u);
            expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
            CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
            struct pipe_resource *r = screen.resource_create(&screen, &description);
            CHECK(r && live_bytes == expected_bytes);
            struct poulsback_context c = {
                .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
            CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
            /* level 0, the level before the last, the last; the last again under linear filters
             * and a linear mip filter, and from level 0 with MIN_LOD rebasing to it */
            for (unsigned probe = 0; probe < 5; ++probe) {
                const unsigned level = probe == 0 ? 0 : probe == 1 ? last - 1 : last;
                const bool wide = level == last, rebase = probe == 4, filtered = probe == 3;
                const struct pipe_sampler_view descriptor = {
                    .target = r->target,
                    .format = r->format,
                    .swizzle_r = PIPE_SWIZZLE_X,
                    .swizzle_g = PIPE_SWIZZLE_Y,
                    .swizzle_b = PIPE_SWIZZLE_Z,
                    .swizzle_a = PIPE_SWIZZLE_W,
                    .u.tex = {.first_level = rebase ? 0 : level, .last_level = level}};
                const struct pipe_sampler_state sampler = {
                    .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                    .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                    .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                    .min_img_filter = filtered ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
                    .mag_img_filter = filtered ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
                    .min_mip_filter = filtered ? PIPE_TEX_MIPFILTER_LINEAR
                                      : rebase ? PIPE_TEX_MIPFILTER_NEAREST
                                               : PIPE_TEX_MIPFILTER_NONE,
                    .min_lod = rebase ? (float)last : 0.0f,
                    .max_lod = 1000};
                struct pipe_sampler_view *view = NULL;
                void *state = NULL;
                struct poulsback_texture_capture capture = {0};
                struct poulsback_fragment_texture sample = {0};
                const char *why = NULL;
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
                CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                CHECK(
                    !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
                CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample,
                                                          &why, &capture));
                CHECK(capture.count == 1 && capture.resource[0] == r && sample.handle == HANDLE);
                CHECK(sample.words[2] == GPU_VA + layout.level_offset[level] - (wide ? 2u : 0u));
                CHECK((sample.words[1] >> 29) ==
                      (r->target == PIPE_TEXTURE_3D ? SGX535_TEXTYPE_3D : SGX535_TEXTYPE_2D));
                CHECK((sample.words[1] >> 24 & 31u) ==
                      (wide ? SGX535_TEXFORMAT_B8G8R8A8 : SGX535_TEXFORMAT_U8));
                CHECK(sample.form.result == (wide ? SGX535_FS_RESULT_U8X4 : SGX535_FS_RESULT_U8));
                /* U8's CHANREPLICATE; the 1x1 B8G8R8A8 texel is one level without a mip filter */
                CHECK((sample.words[0] >> 30 & 1u) == !wide);
                if (wide)
                    CHECK((sample.words[0] >> 17 & 15u) == 15u && !(sample.words[0] >> 9 & 1u));
                CHECK(!memcmp(sample.form.swizzle, formats[f].swizzle, 4));
                if (!rebase)
                    CHECK(sample.width == MAX2(shapes[shape].size[0] >> level, 1u) &&
                          sample.height == MAX2(shapes[shape].size[1] >> level, 1u));
                captures++;
                CHECK(!poulsback_context_texture_capture_release(&capture));
                CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
                CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
            poulsback_context_texture_units_release(&c);
            CHECK(!poulsback_sampler_bank_close(c.samplers) &&
                  !poulsback_sampler_bank_destroy(c.samplers));
            screen.resource_destroy(&screen, r);
            CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
        }
    printf("U8 last level capture: %u views of L8, A8 and I8 chains read the last level as a "
           "B8G8R8A8 texel two bytes below, the others as U8; no GPU claim\n",
           captures);
}

/* GL_POLYGON_STIPPLE's pattern (poulsback_context_stipple_capture): the context's
 * 32x32 A8 texture is read on the program's own unit as the 2D image util_pstipple
 * asks for, nearest and repeating, in the words a wrapped twiddled texture has. */
static void stipple_capture(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                              .format = PIPE_FORMAT_A8_UNORM,
                                              .width0 = 32,
                                              .height0 = 32,
                                              .depth0 = 1,
                                              .array_size = 1,
                                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct sgx535_texture_layout layout;
    const struct sgx535_texture_sampler repeat = {
        .wrap = {SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    uint32_t words[3];
    CHECK(poulsback_texture_layout(&description, &layout));
    CHECK(sgx535_texture_words(&layout, &repeat, &view, GPU_VA + layout.level_offset[0], words) ==
          SGX535_TEXTURE_OK);
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r && live_bytes == expected_bytes);
    struct poulsback_context c = {.base = {.screen = &screen}, .stipple = {.texture = r}};
    struct poulsback_texture_capture capture = {0};
    struct poulsback_fragment_texture sample = {0};
    const char *why = NULL;
    CHECK(!poulsback_context_stipple_capture(&c, &sample, &why, &capture));
    CHECK(capture.count == 1 && capture.resource[0] == r && sample.handle == HANDLE &&
          sample.width == 32 && sample.height == 32 && !memcmp(sample.words, words, sizeof(words)));
    CHECK(sample.form.result == SGX535_FS_RESULT_U8 && !sample.form.stride_levels);
    for (unsigned k = 0; k < 3; ++k)
        CHECK(sample.form.wrap[k] == SGX535_FS_WRAP_HW);
    /* the texel is the alpha channel alone: the other components read zero */
    for (unsigned k = 0; k < 3; ++k)
        CHECK(sample.form.swizzle[k] == SGX535_FS_SWIZZLE_ZERO);
    CHECK(sample.form.swizzle[3] == SGX535_FS_SWIZZLE_R);
    CHECK(!poulsback_context_texture_capture_release(&capture));
    /* no texture made yet: refused, nothing held */
    c.stipple.texture = NULL;
    memset(&sample, 0, sizeof(sample));
    CHECK(poulsback_context_stipple_capture(&c, &sample, &why, &capture) == -EOPNOTSUPP &&
          !capture.count);
    screen.resource_destroy(&screen, r);
    CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    puts("POT stipple capture: the 32x32 A8 pattern as a nearest, repeating twiddled texture "
         "passed; no GPU claim");
}

/* The RGB5 alias has A1's storage and native descriptors, but not its alpha semantics. */
static void rgb5_alias(int fd)
{
    const enum pipe_format formats[] = {PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_B5G5R5X1_UNORM};
    uint32_t words[3] = {0};
    struct poulsback_ws_target first = {0};
    struct sgx535_texture_layout first_layout = {0};
    CHECK(!poulsback_scene_color_opaque(formats[0]) && poulsback_scene_color_opaque(formats[1]));
    CHECK(poulsback_scene_color_format(formats[0]) == PIPE_FORMAT_B8G8R8A8_UNORM &&
          poulsback_scene_color_format(formats[1]) == PIPE_FORMAT_B8G8R8A8_UNORM);
    for (unsigned i = 0; i < 2; ++i) {
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        const struct pipe_resource description = {.target = PIPE_TEXTURE_2D,
                                                  .format = formats[i],
                                                  .width0 = 32,
                                                  .height0 = 32,
                                                  .depth0 = 1,
                                                  .array_size = 1,
                                                  .last_level = 1,
                                                  .bind = PIPE_BIND_SAMPLER_VIEW |
                                                          PIPE_BIND_RENDER_TARGET};
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&description, &layout));
        expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create(&screen, &description);
        CHECK(r && live_bytes == expected_bytes);
        struct poulsback_context c = {
            .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        const struct pipe_sampler_view descriptor = {.target = r->target,
                                                     .format = formats[i],
                                                     .swizzle_r = PIPE_SWIZZLE_X,
                                                     .swizzle_g = PIPE_SWIZZLE_Y,
                                                     .swizzle_b = PIPE_SWIZZLE_Z,
                                                     .swizzle_a = PIPE_SWIZZLE_W,
                                                     .u.tex = {.first_level = 0, .last_level = 1}};
        const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                                   .max_lod = 8};
        void *state = NULL;
        struct pipe_sampler_view *view = NULL;
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture sample = {0};
        const char *why = NULL;
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &sample, &why,
                                                  &capture));
        CHECK(sample.form.swizzle[0] == SGX535_FS_SWIZZLE_R &&
              sample.form.swizzle[1] == SGX535_FS_SWIZZLE_G &&
              sample.form.swizzle[2] == SGX535_FS_SWIZZLE_B &&
              sample.form.swizzle[3] == (i ? SGX535_FS_SWIZZLE_ONE : SGX535_FS_SWIZZLE_A));
        c.fb.width = c.fb.height = 32;
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] = (struct pipe_surface){.texture = r, .format = formats[i]};
        struct poulsback_ws_target target = {0};
        CHECK(!poulsback_context_target_place(&c, &target));
        if (!i) {
            memcpy(words, sample.words, sizeof(words));
            first = target;
            first_layout = layout;
        } else {
            CHECK(!memcmp(words, sample.words, sizeof(words)) &&
                  !memcmp(&first, &target, sizeof(first)) &&
                  !memcmp(&first_layout, &layout, sizeof(layout)));
            printf("RGB5 alias native words %08x %08x %08x target-format %u layout-size %u\n",
                   words[0], words[1], words[2], target.format, layout.size);
            printf("RGB5 alias layout bytes ");
            for (unsigned n = 0; n < sizeof(layout); ++n)
                printf("%02x", (unsigned)((const uint8_t *)&layout)[n]);
            putchar('\n');
        }
        CHECK(!poulsback_context_texture_capture_release(&capture));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
        CHECK(!poulsback_sampler_state_delete(c.samplers, state));
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
}

/* Actual canonical resources reach target placement at every level. The
 * rectangular chains exercise axis drop at a nonzero offset; the other
 * formats and depth-bearing views retain their existing refusals. The 8-bit
 * targets (A8, R8: MONO8; R8G8: MONO16) have no twiddled target words at any
 * level: every level of their chains is drawn through the stride colour copy
 * (a level of an R8 or R8G8 texture is rendered, not skipped). */
static void contiguous_targets(int fd)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_A8_UNORM,
        PIPE_FORMAT_B5G6R5_UNORM,   PIPE_FORMAT_R8_UNORM,       PIPE_FORMAT_R8G8_UNORM};
    for (unsigned width = 2; width <= SGX535_TEXTURE_MAX_SIZE; width *= 2)
        for (unsigned height = 1; height <= 4; height *= 4)
            for (unsigned form = 0; form < sizeof(formats) / sizeof(formats[0]); form++) {
                /* R8 and R8G8 are 2D only (is_format_supported): st stores a 1D one as BGRA8 */
                if (height == 1 && (formats[form] == PIPE_FORMAT_R8_UNORM ||
                                    formats[form] == PIPE_FORMAT_R8G8_UNORM))
                    continue;
                struct pipe_screen screen = {0};
                struct poulsback_resource_domain *domain;
                const struct pipe_resource t = {
                    .target = height == 1 ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D,
                    .format = formats[form],
                    .width0 = width,
                    .height0 = height,
                    .depth0 = 1,
                    .array_size = 1,
                    .last_level = 1,
                    .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
                struct sgx535_texture_layout layout, after;
                unsigned refused_width[SGX535_TEXTURE_MAX_LEVELS],
                    refused_height[SGX535_TEXTURE_MAX_LEVELS], refused = 0;
                CHECK(poulsback_texture_layout(&t, &layout));
                expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
                CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
                struct pipe_resource *r = screen.resource_create(&screen, &t);
                CHECK(r && live_bytes == expected_bytes);
                for (unsigned level = 0; level < layout.levels; level++) {
                    struct poulsback_resource_view view;
                    struct poulsback_context c = {0};
                    struct poulsback_ws_target place, before;
                    CHECK(!poulsback_resource_view_get(r, level, 0, &view));
                    c.fb.width = view.width;
                    c.fb.height = view.height;
                    c.fb.nr_cbufs = 1;
                    c.fb.cbufs[0] =
                        (struct pipe_surface){.texture = r, .format = r->format, .level = level};
                    memset(&place, 0xa5, sizeof(place));
                    before = place;
                    const bool eight = formats[form] == PIPE_FORMAT_A8_UNORM ||
                                       formats[form] == PIPE_FORMAT_R8_UNORM ||
                                       formats[form] == PIPE_FORMAT_R8G8_UNORM;
                    const bool supported =
                        (!eight && view.width == view.height) || (!form && view.height == 1);
                    const int ret = poulsback_context_target_place(&c, &place);
                    /* the blit route asks the same question of a level it has not bound */
                    CHECK(poulsback_context_level_target(&c, r, level, 0) == ret);
                    if (supported) {
                        CHECK(!ret && place.offset == layout.level_offset[level] &&
                              place.span == layout.level_bytes[level] &&
                              place.twiddled == (view.width == view.height));
                        CHECK(place.stride ==
                              (place.twiddled ? 0u : (view.width * 4u + 127u) & ~127u));
                    } else
                        CHECK(ret == -EOPNOTSUPP && !memcmp(&place, &before, sizeof(place)));
                    /* a level without target words is drawn through a one-level stride image of
                     * its format and size, which has them */
                    CHECK(poulsback_context_copied_target(&c, &c.fb) == (ret != 0));
                    if (ret) {
                        refused_width[refused] = view.width;
                        refused_height[refused++] = view.height;
                    }
                    if (view.height == 1) {
                        c.fb.zsbuf.texture = r;
                        place = before;
                        CHECK(poulsback_context_target_place(&c, &place) == -EOPNOTSUPP &&
                              !memcmp(&place, &before, sizeof(place)));
                        c.fb.zsbuf.texture = NULL;
                    }
                    c.fb.width++;
                    place = before;
                    CHECK(poulsback_context_target_place(&c, &place) == -EOPNOTSUPP &&
                          !memcmp(&place, &before, sizeof(place)) &&
                          !poulsback_context_copied_target(&c, &c.fb));
                }
                CHECK(!poulsback_resource_texture(r, &after) &&
                      !memcmp(&after, &layout, sizeof(layout)));
                screen.resource_destroy(&screen, r);
                CHECK(!live_bytes);
                /* a level without target words is drawn through a one-level stride image of
                 * its format and size (poulsback_context_copied_target), which has them */
                for (unsigned i = 0; i < refused; i++) {
                    const struct pipe_resource one = {.target = PIPE_TEXTURE_2D,
                                                      .format = formats[form],
                                                      .width0 = refused_width[i],
                                                      .height0 = refused_height[i],
                                                      .depth0 = 1,
                                                      .array_size = 1,
                                                      .bind = PIPE_BIND_SAMPLER_VIEW |
                                                              PIPE_BIND_RENDER_TARGET};
                    struct sgx535_texture_layout image_layout;
                    struct poulsback_ws_layout linear;
                    if (poulsback_texture_layout(&one, &image_layout))
                        expected_bytes = ((uint64_t)image_layout.size + 4095u) & ~UINT64_C(4095);
                    else {
                        CHECK(poulsback_texture_linear_layout(&one, 0, &linear));
                        expected_bytes =
                            ((uint64_t)linear.stride * one.height0 + 4095u) & ~UINT64_C(4095);
                    }
                    struct pipe_resource *image = screen.resource_create(&screen, &one);
                    struct poulsback_context c = {0};
                    struct poulsback_ws_target place;
                    CHECK(image);
                    c.fb.width = refused_width[i];
                    c.fb.height = refused_height[i];
                    c.fb.nr_cbufs = 1;
                    c.fb.cbufs[0] =
                        (struct pipe_surface){.texture = image, .format = image->format};
                    CHECK(!poulsback_context_target_place(&c, &place) && !place.twiddled &&
                          !poulsback_context_copied_target(&c, &c.fb));
                    screen.resource_destroy(&screen, image);
                    CHECK(!live_bytes);
                }
                CHECK(!poulsback_resource_domain_destroy(domain));
            }
}

/* A padded NPOT cube's faces: a 50 x 50 BGRA8 chain is stored as the 64 x 64 cube, the
 * logical level in the stored level's top-left corner (HW-TEX-005). A face's frame of the logical
 * size takes the stored level's twiddled words with the clip at the frame (level_width and
 * level_height, the mixed framebuffer's form) while the stored level is at least 16 x 16; a packed
 * small stored level (one tile, its frame the whole level) is drawn through the colour copy. */
static void padded_cube_targets(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    const struct pipe_resource t = {.target = PIPE_TEXTURE_CUBE,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 50,
                                    .height0 = 50,
                                    .depth0 = 1,
                                    .array_size = 6,
                                    .last_level = 5,
                                    .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct sgx535_texture_layout layout;
    CHECK(poulsback_texture_layout(&t, &layout) && layout.width == 64u &&
          layout.logical_width == 50u);
    expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *r = screen.resource_create(&screen, &t);
    CHECK(r && live_bytes == expected_bytes);
    for (unsigned level = 0; level <= 5; level++)
        for (unsigned face = 0; face < 6; face++) {
            struct poulsback_resource_view view;
            struct poulsback_context c = {0};
            struct poulsback_ws_target place;
            const uint32_t stored = 64u >> level;
            CHECK(!poulsback_resource_view_get(r, level, face, &view) &&
                  view.width == 50u >> level && view.level_width == stored);
            c.fb.width = view.width;
            c.fb.height = view.height;
            c.fb.nr_cbufs = 1;
            c.fb.cbufs[0] = (struct pipe_surface){.texture = r,
                                                  .format = r->format,
                                                  .level = level,
                                                  .first_layer = (uint16_t)face,
                                                  .last_layer = (uint16_t)face};
            memset(&place, 0, sizeof(place));
            const int ret = poulsback_context_target_place(&c, &place);
            CHECK(poulsback_context_level_target(&c, r, level, face) == ret);
            if (stored >= 16u)
                CHECK(!ret && place.twiddled && place.level_width == stored &&
                      place.level_height == stored &&
                      place.offset == sgx535_texture_offset(&layout, 0, face, level) &&
                      place.span == layout.level_bytes[level]);
            else
                CHECK(ret == -EOPNOTSUPP);
            CHECK(poulsback_context_copied_target(&c, &c.fb) == (ret != 0));
        }
    screen.resource_destroy(&screen, r);
    CHECK(!poulsback_resource_domain_destroy(domain));
}

/* A colour frame of 2047 and of 2048 pixels per axis, the stride images (pitch 8192) at the top
 * of the texture limit, has a target; a frame of 2049 on either axis has none. */
static void frame_extents(int fd)
{
    static const unsigned sides[] = {2047, 2048};
    const uint64_t linear = POULSBACK_IMAGE_MOD_LINEAR;
    for (unsigned i = 0; i < sizeof(sides) / sizeof(sides[0]); i++) {
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = sides[i],
                                        .height0 = sides[i],
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct poulsback_context c = {0};
        expected_bytes = UINT64_C(8192) * sides[i];
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create_with_modifiers(&screen, &t, &linear, 1);
        CHECK(r && live_bytes == expected_bytes);
        c.fb.width = c.fb.height = sides[i];
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] = (struct pipe_surface){.texture = r, .format = r->format};
        CHECK(poulsback_context_target_supported(&c));
        c.fb.width = 2049;
        CHECK(!poulsback_context_target_supported(&c));
        c.fb.width = sides[i];
        c.fb.height = 2049;
        CHECK(!poulsback_context_target_supported(&c));
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
}

/* Sway's scanout buffer (B8G8R8X8, RENDER_TARGET | SAMPLER_VIEW | SCANOUT |
 * SHARED) comes with LINEAR beside INVALID, which wlroots keeps for a plane without IN_FORMATS.
 * LINEAR anywhere in the list, or INVALID alone (the implicit layout), makes the LINEAR image;
 * a list without either is refused (EINVAL) with no BO made. */
static void modifier_lists(int fd)
{
    static const uint64_t vendor = UINT64_C(0x0100000000000001); /* I915_FORMAT_MOD_X_TILED */
    static const uint64_t accepted[][2] = {{POULSBACK_IMAGE_MOD_LINEAR, DRM_FORMAT_MOD_INVALID},
                                           {DRM_FORMAT_MOD_INVALID, POULSBACK_IMAGE_MOD_LINEAR},
                                           {vendor, POULSBACK_IMAGE_MOD_LINEAR},
                                           {DRM_FORMAT_MOD_INVALID, 0}};
    static const int accepted_counts[] = {2, 2, 2, 1};
    static const uint64_t refused[][2] = {{vendor, 0}, {DRM_FORMAT_MOD_INVALID, vendor}};
    static const int refused_counts[] = {1, 2};
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                    .width0 = 1280,
                                    .height0 = 800,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                                            PIPE_BIND_SCANOUT | PIPE_BIND_SHARED};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    uint64_t param = 0;
    expected_bytes = UINT64_C(5120) * 800;
    for (unsigned i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r =
            screen.resource_create_with_modifiers(&screen, &t, accepted[i], accepted_counts[i]);
        CHECK(r && live_bytes == expected_bytes && !poulsback_resource_domain_error(domain));
        CHECK(screen.resource_get_param(&screen, NULL, r, 0, 0, 0, PIPE_RESOURCE_PARAM_STRIDE, 0,
                                        &param) &&
              param == 5120);
        /* gbm_bo_get_modifier's answer: LINEAR, never INVALID. */
        CHECK(screen.resource_get_param(&screen, NULL, r, 0, 0, 0, PIPE_RESOURCE_PARAM_MODIFIER, 0,
                                        &param) &&
              param == DRM_FORMAT_MOD_LINEAR);
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
    /* A template with no LINEAR image layout (a mip chain: the private texture layout) has no
     * modifier to report, whatever the list. */
    {
        struct pipe_resource mips = t;
        const unsigned made = creates;
        mips.bind = PIPE_BIND_SAMPLER_VIEW;
        mips.width0 = mips.height0 = 256;
        mips.last_level = 8;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        CHECK(!screen.resource_create_with_modifiers(&screen, &mips, accepted[0], 2));
        CHECK(poulsback_resource_domain_error(domain) == -EINVAL && creates == made && !live_bytes);
        CHECK(!poulsback_resource_domain_destroy(domain));
    }
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        const unsigned made = creates;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        CHECK(!screen.resource_create_with_modifiers(&screen, &t, refused[i], refused_counts[i]));
        CHECK(poulsback_resource_domain_error(domain) == -EINVAL && creates == made && !live_bytes);
        CHECK(!poulsback_resource_domain_destroy(domain));
    }
}

/* The load draw reads a target through its format's channels: a partial draw
 * into a single-level A8 texture (a blit into a part of it) keeps the
 * alpha of the pixels it does not cover; B8G8R8X8 loads alpha one. */
static void target_channels(int fd)
{
    static const struct {
        enum pipe_format format;
        uint8_t swizzle[4];
    } cases[] = {
        {PIPE_FORMAT_A8_UNORM,
         {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
          SGX535_FS_SWIZZLE_R}},
        {PIPE_FORMAT_B8G8R8A8_UNORM,
         {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B, SGX535_FS_SWIZZLE_A}},
        {PIPE_FORMAT_B8G8R8X8_UNORM,
         {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B, SGX535_FS_SWIZZLE_ONE}},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        /* a BGRA8 texture needs two levels to be laid out */
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = cases[i].format,
                                        .width0 = 32,
                                        .height0 = i ? 32 : 16,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .last_level = i ? 1 : 0,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct sgx535_texture_layout layout;
        CHECK(poulsback_texture_layout(&t, &layout));
        expected_bytes = ((uint64_t)layout.size + 4095u) & ~UINT64_C(4095);
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        struct pipe_resource *r = screen.resource_create(&screen, &t);
        CHECK(r && !poulsback_resource_texture(r, NULL));
        struct poulsback_context c = {0};
        struct poulsback_fragment_texture texture;
        struct poulsback_texture_capture cap = {0};
        const char *why = NULL;
        c.fb.width = t.width0;
        c.fb.height = t.height0;
        c.fb.nr_cbufs = 1;
        c.fb.cbufs[0] = (struct pipe_surface){.texture = r, .format = r->format};
        CHECK(!poulsback_context_target_texture_capture(&c, &texture, &why, &cap));
        CHECK(!memcmp(texture.form.swizzle, cases[i].swizzle, 4));
        CHECK(!poulsback_context_texture_capture_release(&cap));
        screen.resource_destroy(&screen, r);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
}

/* The window the copies read: BGRA8 or BGRX8 (alpha stored zero), WINDOW_W x
 * WINDOW_H, a pattern of its own in every channel. */
enum { WINDOW_W = 160, WINDOW_H = 80, WINDOW_X = 5, WINDOW_Y = 77 };
static uint8_t window_b(unsigned x)
{
    return (uint8_t)(x * 3u + 1u);
}
static uint8_t window_g(unsigned y)
{
    return (uint8_t)(y * 5u + 2u);
}
static uint8_t window_r(unsigned x, unsigned y)
{
    return (uint8_t)(x + y * 7u);
}
static uint8_t window_a(unsigned x, unsigned y)
{
    return (uint8_t)(0x40u + ((x ^ y) & 0x3fu));
}

static struct pipe_resource *cpu_make_target(struct pipe_screen *screen,
                                             enum pipe_texture_target target,
                                             enum pipe_format format, unsigned width,
                                             unsigned height, unsigned last_level, unsigned bind)
{
    const struct pipe_resource t = {.target = target,
                                    .format = format,
                                    .width0 = width,
                                    .height0 = height,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .last_level = last_level,
                                    .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY,
                                    .bind = bind};
    struct pipe_resource *r = screen->resource_create(screen, &t);
    CHECK(r);
    return r;
}

static struct pipe_resource *cpu_make(struct pipe_screen *screen, enum pipe_format format,
                                      unsigned width, unsigned height, unsigned last_level,
                                      unsigned bind)
{
    return cpu_make_target(screen, PIPE_TEXTURE_2D, format, width, height, last_level, bind);
}

static void cpu_write(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                      const struct pipe_box *box, const void *data)
{
    const unsigned row = util_format_get_stride(r->format, (unsigned)box->width);
    p->texture_subdata(p, r, level, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, box, data, row,
                       (size_t)row * util_format_get_nblocksy(r->format, (unsigned)box->height));
}

/* BOX of LEVEL of R, rows packed as the format's stride says. */
static uint8_t *cpu_read(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                         const struct pipe_box *box)
{
    struct pipe_transfer *t = NULL;
    const unsigned row = util_format_get_stride(r->format, (unsigned)box->width);
    const unsigned rows = util_format_get_nblocksy(r->format, (unsigned)box->height);
    uint8_t *out = malloc((size_t)row * rows);
    const uint8_t *map = p->texture_map(p, r, level, PIPE_MAP_READ, box, &t);
    CHECK(out && map);
    for (unsigned y = 0; y < rows; y++)
        memcpy(out + (size_t)y * row, map + (size_t)y * t->stride, row);
    p->texture_unmap(p, t);
    return out;
}

static void cpu_window(struct pipe_context *p, struct pipe_resource *w, bool alpha)
{
    uint32_t *texel = malloc(sizeof(uint32_t) * WINDOW_W * WINDOW_H);
    CHECK(texel);
    for (unsigned y = 0; y < WINDOW_H; y++)
        for (unsigned x = 0; x < WINDOW_W; x++)
            texel[y * WINDOW_W + x] = window_b(x) | window_g(y) << 8 | window_r(x, y) << 16 |
                                      (alpha ? (uint32_t)window_a(x, y) << 24 : 0u);
    cpu_write(p, w, 0, &(struct pipe_box){.width = WINDOW_W, .height = WINDOW_H, .depth = 1},
              texel);
    free(texel);
}

/* The bytes of the window's texel (X, Y) as VIEW stores them; the number of
 * bytes that count (an X channel's does not). */
static unsigned cpu_expect(enum pipe_format view, bool alpha, unsigned x, unsigned y, uint8_t e[4])
{
    const uint8_t a = alpha ? window_a(x, y) : 0xff;
    switch (view) {
    case PIPE_FORMAT_A8_UNORM:
        e[0] = a;
        return 1;
    case PIPE_FORMAT_R8_UNORM:
        e[0] = window_r(x, y);
        return 1;
    case PIPE_FORMAT_R8A8_UNORM: /* st's view of an L8A8 texture: red, and the source alpha */
        e[0] = window_r(x, y);
        e[1] = a;
        return 2;
    default:
        e[0] = window_b(x);
        e[1] = window_g(y);
        e[2] = window_r(x, y);
        e[3] = a;
        return view == PIPE_FORMAT_B8G8R8X8_UNORM ? 3 : 4;
    }
}

static struct pipe_blit_info cpu_blit_info(struct pipe_resource *dst, enum pipe_format view,
                                           unsigned level, const struct pipe_box *to,
                                           struct pipe_resource *src, const struct pipe_box *from)
{
    return (struct pipe_blit_info){
        .dst = {.resource = dst, .level = level, .box = *to, .format = view},
        .src = {.resource = src, .box = *from, .format = src->format},
        .mask = PIPE_MASK_RGBA,
        .filter = PIPE_TEX_FILTER_NEAREST};
}

/* A blit no CPU copy does: skipped and named, the destination as it was. */
static void cpu_refused(struct poulsback_context *c, const struct pipe_blit_info *info,
                        unsigned bytes)
{
    const struct pipe_box all = {
        .width = info->dst.box.width, .height = info->dst.box.height, .depth = 1};
    struct pipe_context *p = &c->base;
    uint8_t *before = cpu_read(p, info->dst.resource, info->dst.level, &all), *after;
    c->blit_refusal = NULL;
    p->blit(p, info);
    after = cpu_read(p, info->dst.resource, info->dst.level, &all);
    CHECK(c->blit_refusal && !memcmp(before, after, bytes));
    free(before);
    free(after);
}

/* A converting copy into a texture is done on the CPU, not silently skipped:
 * a window's pixels (a stride image, flipped as st's glCopyTexImage reads the
 * bottom-up framebuffer) into every level of a 128x64 mipmapped texture, the
 * levels the PBE has no target words for, in the formats st picks for ALPHA,
 * LUMINANCE, LUMINANCE_ALPHA, RGB and RGBA; the Z24S8 planes of a window's
 * depth into a depth texture; copy_region between levels; and the pairs
 * the CPU does not do, skipped and named with the destination kept. */
/* A Z16 depth texture maps 16-bit rows over its D24S8 planes (the depth BO of the multi
 * namespace, whose pages are read here): a read rounds each plane's depth to 16 bits, a
 * write rounds back into the low 24 bits and keeps the stencil byte, and a read-write map
 * reads before it writes. The expectations are in floating point. */
static void z16_map(struct pipe_screen *screen, struct pipe_context *p)
{
    enum { W = 80, H = 48, STRIDE_WORDS = 96, BX = 3, BY = 5, BW = 40, BH = 20 };
    const struct pipe_box box = {.x = BX, .y = BY, .width = BW, .height = BH, .depth = 1};
    const struct pipe_box part = {.x = BX + 2, .y = BY + 1, .width = 4, .height = 3, .depth = 1};
    struct pipe_resource *r = cpu_make(screen, PIPE_FORMAT_Z16_UNORM, W, H, 0,
                                       PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
    uint16_t values[BW * BH], *got;
    uint32_t before[STRIDE_WORDS * H];
    free(cpu_read(p, r, 0, &box)); /* the first map makes the planes */
    const unsigned bo = multi_next - 1;
    CHECK(multi_class[bo] == POULSBACK_BO_CLASS_DEPTH && multi_size[bo] >= STRIDE_WORDS * 4u * H);
    uint32_t *planes = mmap(NULL, multi_size[bo], PROT_READ | PROT_WRITE, MAP_SHARED, multi_memory,
                            (off_t)multi_offset[bo]);
    CHECK(planes != MAP_FAILED);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < STRIDE_WORDS; x++)
            planes[y * STRIDE_WORDS + x] =
                (((x * 7u + y * 3u) & 0xffu) << 24) | ((x * 0x2a6e1u + y * 0x1b3d7u) & 0xffffffu);
    memcpy(before, planes, sizeof(before));
    got = (uint16_t *)cpu_read(p, r, 0, &box);
    /* a read-only map writes nothing back: the 24-bit depths are not rounded to 16 bits */
    CHECK(!memcmp(planes, before, sizeof(before)));
    for (unsigned y = 0; y < BH; y++)
        for (unsigned x = 0; x < BW; x++) {
            const uint32_t z24 = planes[(BY + y) * STRIDE_WORDS + BX + x] & 0xffffffu;
            CHECK(got[y * BW + x] == (uint16_t)llround(z24 * 65535.0 / 16777215.0));
        }
    free(got);
    /* a spread of values, the ends and the middle among them, is written and read back */
    for (unsigned i = 0; i < BW * BH; i++)
        values[i] = (uint16_t)(i * 82u);
    values[0] = 0;
    values[1] = 0xffff;
    values[2] = 0x8000;
    values[3] = 0x7fff;
    cpu_write(p, r, 0, &box, values);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < STRIDE_WORDS; x++) {
            const bool in = x >= BX && x < BX + BW && y >= BY && y < BY + BH;
            const uint32_t stencil = ((x * 7u + y * 3u) & 0xffu) << 24;
            const uint32_t old = stencil | ((x * 0x2a6e1u + y * 0x1b3d7u) & 0xffffffu);
            const uint32_t z24 =
                in ? (uint32_t)llround(values[(y - BY) * BW + x - BX] * 16777215.0 / 65535.0) : 0;
            CHECK(planes[y * STRIDE_WORDS + x] == (in ? stencil | z24 : old));
        }
    got = (uint16_t *)cpu_read(p, r, 0, &box);
    CHECK(!memcmp(got, values, sizeof(values)));
    free(got);
    /* a read-write map starts from what is there and writes the box back */
    struct pipe_transfer *t = NULL;
    uint16_t *map = p->texture_map(p, r, 0, PIPE_MAP_READ | PIPE_MAP_WRITE, &part, &t);
    CHECK(map && t->stride == 4u * 2u);
    for (unsigned i = 0; i < 12; i++)
        CHECK(map[i] == values[(1 + i / 4) * BW + 2 + i % 4]);
    map[5] = 0x1234;
    p->texture_unmap(p, t);
    got = (uint16_t *)cpu_read(p, r, 0, &box);
    values[(1 + 1) * BW + 2 + 1] = 0x1234;
    CHECK(!memcmp(got, values, sizeof(values)));
    CHECK((planes[(BY + 2) * STRIDE_WORDS + BX + 3] >> 24) ==
          (((BX + 3) * 7u + (BY + 2) * 3u) & 0xffu));
    free(got);
    CHECK(!munmap(planes, multi_size[bo]));
    p->screen->resource_destroy(p->screen, r);
}

static unsigned server_waits;
static bool server_unknown;
static struct pipe_fence_handle *server_fence;
static bool server_finish(struct pipe_screen *s, struct pipe_context *p,
                          struct pipe_fence_handle *f, uint64_t timeout)
{
    CHECK(s && !p && f == server_fence && timeout == OS_TIMEOUT_INFINITE);
    server_waits++;
    return !server_unknown;
}

/* Exercise the Gallium entry points, rather than calling the sampler bank or
 * resource helpers directly: ownership and error propagation belong here. */
static void context_callbacks(struct poulsback_context *c)
{
    struct pipe_context *p = &c->base;
    struct pipe_screen *screen = p->screen;
    const struct pipe_scissor_state sc = {.minx = 3, .miny = 5, .maxx = 19, .maxy = 23};
    p->set_scissor_states(p, 0, 1, &sc);
    CHECK(!memcmp(&c->scissor, &sc, sizeof(sc)) && !c->error);
    p->set_scissor_states(p, 1, 1, &sc);
    CHECK(c->error == -EOPNOTSUPP && !memcmp(&c->scissor, &sc, sizeof(sc)));
    c->error = 0;
    const struct pipe_clip_state planes = {0};
    p->set_clip_state(p, &planes);
    CHECK(!c->error);
    p->set_clip_state(p, NULL);
    CHECK(c->error == -EINVAL);
    c->error = 0;
    const uint64_t serial = c->state_serial;
    p->memory_barrier(p, PIPE_BARRIER_ALL);
    p->texture_barrier(p, 0);
    CHECK(!c->error && c->state_serial == serial && !memcmp(&c->scissor, &sc, sizeof(sc)));
    screen->fence_finish = server_finish;
    server_fence = (struct pipe_fence_handle *)&server_waits;
    p->fence_server_sync(p, server_fence, 99);
    CHECK(server_waits == 1 && !c->error);
    /* a wait whose outcome is unknown stops the context with the fence's error */
    server_fence = poulsback_fence_create_failed(-EPROTO);
    server_unknown = true;
    p->fence_server_sync(p, server_fence, 0);
    CHECK(server_waits == 2 && c->error == -EPROTO);
    server_unknown = false;
    poulsback_fence_reference(&server_fence, NULL);
    c->error = 0;

    list_inithead(&c->states);
    const struct pipe_blend_state blend = {0};
    void *state = p->create_blend_state(p, &blend);
    CHECK(state);
    p->bind_blend_state(p, state);
    CHECK(c->bound[BLEND] == state && !c->error);
    p->bind_rasterizer_state(p, state);
    CHECK(c->error == -EINVAL && !c->bound[RASTER] && c->bound[BLEND] == state);
    c->error = 0;
    p->delete_blend_state(p, state);
    CHECK(c->bound[BLEND] == state);
    p->bind_blend_state(p, NULL);
    CHECK(!c->bound[BLEND] && list_is_empty(&c->states));

    CHECK(!poulsback_sampler_bank_create(p, &c->samplers));
    const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                               .max_lod = 4};
    void *sample = p->create_sampler_state(p, &sampler);
    CHECK(sample && !c->error);
    p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &sample);
    struct pipe_resource *r =
        cpu_make(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 16, 16, 0, PIPE_BIND_SAMPLER_VIEW);
    struct pipe_sampler_view desc = {.target = PIPE_TEXTURE_2D,
                                     .format = r->format,
                                     .swizzle_r = PIPE_SWIZZLE_X,
                                     .swizzle_g = PIPE_SWIZZLE_Y,
                                     .swizzle_b = PIPE_SWIZZLE_Z,
                                     .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = p->create_sampler_view(p, r, &desc);
    CHECK(view && view->texture == r && view->context == p && !c->error);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    struct poulsback_sampler_binding binding;
    CHECK(!poulsback_sampler_binding(c->samplers, MESA_SHADER_FRAGMENT, 0, &binding) &&
          binding.resource == r && binding.sampler.max_lod == sampler.max_lod);
    pipe_resource_reference(&binding.resource, NULL);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
    pipe_sampler_view_reference(&view, NULL);
    CHECK(r->reference.count == 1);
    screen->resource_destroy(screen, r);
    /* A blit from a float volume samples all of it.
     * util_blitter describes its full depth in last_layer, unlike st's 0. */
    const struct pipe_resource volume = {.target = PIPE_TEXTURE_3D,
                                         .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                         .width0 = 2,
                                         .height0 = 2,
                                         .depth0 = 2,
                                         .array_size = 1,
                                         .bind = PIPE_BIND_SAMPLER_VIEW,
                                         .flags = PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED};
    r = screen->resource_create(screen, &volume);
    CHECK(r);
    struct blitter_context *blitter = util_blitter_create(p);
    CHECK(blitter);
    util_blitter_default_src_texture(blitter, &desc, r, 0);
    CHECK(desc.target == PIPE_TEXTURE_3D && desc.u.tex.last_layer == 1);
    view = p->create_sampler_view(p, r, &desc);
    CHECK(view);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    CHECK(!poulsback_sampler_binding(c->samplers, MESA_SHADER_FRAGMENT, 0, &binding));
    CHECK(binding.format == r->format);
    pipe_resource_reference(&binding.resource, NULL);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
    pipe_sampler_view_reference(&view, NULL);
    struct poulsback_fragment_texture legacy = {0}, full = {0};
    struct poulsback_texture_capture capture = {0};
    const char *why = NULL;
    for (unsigned spelling = 0; spelling < 2; spelling++) {
        desc.u.tex.last_layer = spelling;
        view = p->create_sampler_view(p, r, &desc);
        CHECK(view);
        p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0,
                                                  spelling ? &full : &legacy, &why, &capture));
        CHECK(!poulsback_context_texture_capture_release(&capture));
        p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
        pipe_sampler_view_reference(&view, NULL);
    }
    CHECK(!memcmp(&legacy, &full, sizeof(legacy)));
    poulsback_context_texture_units_release(c);
    screen->resource_destroy(screen, r);
    const struct pipe_resource volumes[] = {{.target = PIPE_TEXTURE_3D,
                                             .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                             .width0 = 8,
                                             .height0 = 8,
                                             .depth0 = 8,
                                             .array_size = 1,
                                             .last_level = 3,
                                             .bind = PIPE_BIND_SAMPLER_VIEW},
                                            {.target = PIPE_TEXTURE_3D,
                                             .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                             .width0 = 9,
                                             .height0 = 7,
                                             .depth0 = 6,
                                             .array_size = 1,
                                             .last_level = 3,
                                             .bind = PIPE_BIND_SAMPLER_VIEW}};
    unsigned volume_views = 2;
    for (unsigned v = 0; v < ARRAY_SIZE(volumes); v++) {
        r = screen->resource_create(screen, &volumes[v]);
        CHECK(r);
        for (unsigned level = 0; level <= r->last_level; level++) {
            util_blitter_default_src_texture(blitter, &desc, r, level);
            const unsigned last = desc.u.tex.last_layer;
            memset(&legacy, 0, sizeof(legacy));
            for (unsigned spelling = 0; spelling < 2; spelling++) {
                desc.u.tex.last_layer = spelling ? last : 0;
                view = p->create_sampler_view(p, r, &desc);
                CHECK(view);
                p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
                memset(&full, 0, sizeof(full));
                const int captured = poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1,
                                                                        0, &full, &why, &capture);
                if (captured)
                    fprintf(stderr, "volume view %u level %u spelling %u: %d %s\n", v, level,
                            spelling, captured, why ? why : "no refusal");
                CHECK(!captured);
                CHECK(!poulsback_context_texture_capture_release(&capture));
                if (!spelling)
                    legacy = full;
                else
                    CHECK(!memcmp(&legacy, &full, sizeof(full)));
                p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
                pipe_sampler_view_reference(&view, NULL);
                volume_views++;
            }
            for (unsigned bad = 0; bad < 6; bad++) {
                util_blitter_default_src_texture(blitter, &desc, r, level);
                if (bad == 0)
                    desc.u.tex.first_layer = 1;
                else if (bad == 1)
                    desc.u.tex.last_layer = last + 1;
                else if (bad == 2) {
                    if (last < 2)
                        continue;
                    desc.u.tex.last_layer = last - 1;
                } else if (bad == 3) {
                    if (!last || level == r->last_level)
                        continue;
                    desc.u.tex.last_level = level + 1;
                } else if (bad == 4)
                    desc.u.tex.first_level = desc.u.tex.last_level = 31;
                else
                    desc.target = PIPE_TEXTURE_2D;
                view = p->create_sampler_view(p, r, &desc);
                CHECK(view);
                p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
                /* two levels spelled over the first's whole depth (u_sampler_view_default_template
                 * spells a chain over level 0's): the whole volume, as st's 0..0 */
                CHECK(!poulsback_sampler_binding(c->samplers, MESA_SHADER_FRAGMENT, 0, &binding) &&
                      binding.format == (bad == 3 ? r->format : PIPE_FORMAT_NONE));
                pipe_resource_reference(&binding.resource, NULL);
                p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
                pipe_sampler_view_reference(&view, NULL);
            }
        }
        poulsback_context_texture_units_release(c);
        screen->resource_destroy(screen, r);
    }
    printf("Whole-volume views: %u actual util_blitter/legacy captures with identical words; "
           "a level range spelled over its first level's depth taken; subset, level and layer "
           "refusals preserved\n",
           volume_views);
    util_blitter_destroy(blitter);
    p->delete_sampler_state(p, sample);
    CHECK(!c->error);
    p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &sample);
    CHECK(c->error == -EINVAL);
    c->error = 0;
    p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &(void *){NULL});
    CHECK(!c->error && !poulsback_sampler_bank_close(c->samplers) &&
          !poulsback_sampler_bank_destroy(c->samplers));
    c->samplers = NULL;

    /* A valid public image copy reaches acquisition, where this thread's open CPU map
     * refuses it before any GPU work: util_blitter's then (the context goes on). An
     * out-of-bounds box must stop earlier. */
    const struct pipe_resource image_desc = {.target = PIPE_TEXTURE_2D,
                                             .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                             .width0 = 16,
                                             .height0 = 16,
                                             .depth0 = 1,
                                             .array_size = 1,
                                             .bind = PIPE_BIND_SHARED};
    struct pipe_resource *image = screen->resource_create(screen, &image_desc);
    const struct pipe_box rect = {.x = 2, .y = 3, .width = 4, .height = 5, .depth = 1};
    struct pipe_transfer *mapped = NULL;
    CHECK(image && poulsback_resource_texture(image, NULL));
    CHECK(p->texture_map(p, image, 0, PIPE_MAP_READ, &rect, &mapped));
    struct pipe_blit_info blit = cpu_blit_info(image, image->format, 0, &rect, image, &rect);
    p->blit(p, &blit);
    CHECK(!c->error && c->blit_refusal);
    c->blit_refusal = NULL;
    blit.dst.box.x = 16;
    p->blit(p, &blit);
    CHECK(!c->error && c->blit_refusal);
    c->blit_refusal = NULL;
    p->texture_unmap(p, mapped);
    screen->resource_destroy(screen, image);
}

static void cpu_blits(int fd)
{
    static const struct {
        enum pipe_format resource, view;
        unsigned bind, form_levels; /* the levels util_blitter's draw could reach */
    } dsts[] = {
        {PIPE_FORMAT_A8_UNORM, PIPE_FORMAT_A8_UNORM,
         PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET, 0},
        {PIPE_FORMAT_L8_UNORM, PIPE_FORMAT_R8_UNORM, PIPE_BIND_SAMPLER_VIEW, 0},
        {PIPE_FORMAT_L8A8_UNORM, PIPE_FORMAT_R8A8_UNORM, PIPE_BIND_SAMPLER_VIEW, 0},
        {PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM,
         PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET, 1u << 7},
        {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM,
         PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET, 3u << 6},
        /* the same levels have target words, but the texture is no render
         * target: the framebuffer binder refuses its draws, so the CPU copies */
        {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_BIND_SAMPLER_VIEW, 0},
    };
    static const enum pipe_format windows[] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                               PIPE_FORMAT_B8G8R8X8_UNORM};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen}};
    unsigned copies = 0, kept = 0;
    multi_memory = memfd_create("poulsback-cpu-blits", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    multi_bo = true;
    context_callbacks(&c);
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live);
    multi_next = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    depth_sampling = true;
    engine_alloc = true;
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    struct pipe_context *p = &c.base;
    for (unsigned w = 0; w < ARRAY_SIZE(windows); w++) {
        const bool alpha = windows[w] == PIPE_FORMAT_B8G8R8A8_UNORM;
        struct pipe_resource *window = cpu_make(&screen, windows[w], WINDOW_W, WINDOW_H, 0,
                                                PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET);
        CHECK(poulsback_resource_texture(window, NULL));
        cpu_window(p, window, alpha);
        for (unsigned d = 0; d < ARRAY_SIZE(dsts); d++) {
            struct pipe_resource *dst =
                cpu_make(&screen, dsts[d].resource, 128, 64, 7, dsts[d].bind);
            unsigned forms = 0;
            CHECK(!poulsback_resource_texture(dst, NULL));
            for (unsigned level = 0; level <= 7; level++) {
                const int lw = 128 >> level > 1 ? 128 >> level : 1;
                const int lh = 64 >> level > 1 ? 64 >> level : 1;
                const unsigned bs = util_format_get_blocksize(dsts[d].view);
                const bool mirror = level == 1 + w; /* one level per window mirrored too */
                const struct pipe_box to = {.width = lw, .height = lh, .depth = 1};
                const struct pipe_box from = {.x = mirror ? WINDOW_X + lw : WINDOW_X,
                                              .y = WINDOW_Y,
                                              .width = mirror ? -lw : lw,
                                              .height = -lh,
                                              .depth = 1};
                struct pipe_blit_info info =
                    cpu_blit_info(dst, dsts[d].view, level, &to, window, &from);
                /* a level the draw reaches goes to util_blitter, not to this fixture */
                if (!poulsback_context_level_target(&c, dst, level, 0) &&
                    (dsts[d].bind & PIPE_BIND_RENDER_TARGET)) {
                    forms |= 1u << level;
                    continue;
                }
                uint8_t *sentinel = malloc((size_t)lw * lh * bs);
                CHECK(sentinel);
                memset(sentinel, 0xee, (size_t)lw * lh * bs);
                cpu_write(p, dst, level, &to, sentinel);
                free(sentinel);
                c.blit_refusal = NULL;
                p->blit(p, &info);
                CHECK(!c.blit_refusal && !c.error);
                uint8_t *got = cpu_read(p, dst, level, &to);
                for (int y = 0; y < lh; y++)
                    for (int x = 0; x < lw; x++) {
                        uint8_t e[4];
                        const unsigned n =
                            cpu_expect(dsts[d].view, alpha,
                                       (unsigned)(mirror ? WINDOW_X + lw - 1 - x : WINDOW_X + x),
                                       (unsigned)(WINDOW_Y - 1 - y), e);
                        CHECK(!memcmp(got + ((size_t)y * lw + x) * bs, e, n));
                    }
                free(got);
                copies++;
            }
            CHECK(forms == dsts[d].form_levels);
            kept += !!forms;
            screen.resource_destroy(&screen, dst);
        }
        screen.resource_destroy(&screen, window);
    }
    /* 2 windows x (3 texels with no draw at all x 8 levels + 2 x 8 levels less
     * the 3 the draw reaches + 8 levels of a texture no draw renders) */
    CHECK(copies == 2 * (3 * 8 + 8 - 1 + 8 - 2 + 8) && kept == 2 * 2);

    /* The same owner through resource_copy_region: a box of one A8 texture's
     * level 3 into level 2 of another, equal formats, bytes kept. */
    {
        struct pipe_resource *a =
            cpu_make(&screen, PIPE_FORMAT_A8_UNORM, 128, 64, 7, PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *b =
            cpu_make(&screen, PIPE_FORMAT_A8_UNORM, 128, 64, 7, PIPE_BIND_SAMPLER_VIEW);
        const struct pipe_box from = {.x = 3, .y = 2, .width = 8, .height = 4, .depth = 1};
        const struct pipe_box all3 = {.width = 16, .height = 8, .depth = 1};
        uint8_t bytes[16 * 8], *got;
        for (unsigned i = 0; i < sizeof(bytes); i++)
            bytes[i] = (uint8_t)(i * 7u + 3u);
        cpu_write(p, a, 3, &all3, bytes);
        p->resource_copy_region(p, b, 2, 1, 0, 0, a, 3, &from);
        got = cpu_read(p, b, 2, &(struct pipe_box){.x = 1, .width = 8, .height = 4, .depth = 1});
        for (int y = 0; y < 4; y++)
            CHECK(!memcmp(got + y * 8, bytes + (2 + y) * 16 + 3, 8));
        free(got);
        screen.resource_destroy(&screen, a);
        screen.resource_destroy(&screen, b);
    }
    /* X1 copy preserves the stored bytes, including arbitrary unused high bits. */
    {
        struct pipe_resource *a =
            cpu_make(&screen, PIPE_FORMAT_B5G5R5X1_UNORM, 32, 32, 1, PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *b =
            cpu_make(&screen, PIPE_FORMAT_B5G5R5X1_UNORM, 32, 32, 1, PIPE_BIND_SAMPLER_VIEW);
        const struct pipe_box box = {.width = 16, .height = 16, .depth = 1};
        uint8_t bytes[16 * 16 * 2];
        for (unsigned i = 0; i < sizeof(bytes); ++i)
            bytes[i] = (uint8_t)(i * 17u + 5u);
        cpu_write(p, a, 1, &box, bytes);
        p->resource_copy_region(p, b, 1, 0, 0, 0, a, 1, &box);
        uint8_t *got = cpu_read(p, b, 1, &box);
        CHECK(!memcmp(got, bytes, sizeof(bytes)));
        free(got);
        screen.resource_destroy(&screen, a);
        screen.resource_destroy(&screen, b);
    }
    CHECK(!c.blit_refusal);

    /* Pairs the CPU does not do: a DXT destination, a part of the channels, a
     * scaled box, a view that is not the resource's (a BGRA8 texture as RGBA8
     * would be written in the view's channel order), a destination box its
     * level does not have, a texture copy between two formats (a raw copy). */
    {
        struct pipe_resource *window = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW_W,
                                                WINDOW_H, 0, PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *dxt =
            cpu_make(&screen, PIPE_FORMAT_DXT1_RGB, 16, 16, 0, PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *rgba = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 128, 64, 7,
                                              PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET);
        const struct pipe_box block = {.width = 16, .height = 16, .depth = 1};
        const struct pipe_box level3 = {.width = 16, .height = 8, .depth = 1};
        const struct pipe_box flipped16 = {.y = WINDOW_Y, .width = 16, .height = -16, .depth = 1};
        const struct pipe_box flipped8 = {.y = WINDOW_Y, .width = 16, .height = -8, .depth = 1};
        const struct pipe_box scaled = {.y = WINDOW_Y, .width = 32, .height = -16, .depth = 1};
        const struct pipe_box beyond = {.x = 8, .width = 16, .height = 8, .depth = 1};
        uint8_t blocks[4 * 4 * 8], pixels[16 * 8 * 4];
        memset(blocks, 0x5a, sizeof(blocks));
        memset(pixels, 0x6b, sizeof(pixels));
        cpu_write(p, dxt, 0, &block, blocks);
        cpu_write(p, rgba, 3, &level3, pixels);
        struct pipe_blit_info info =
            cpu_blit_info(dxt, PIPE_FORMAT_DXT1_RGB, 0, &block, window, &flipped16);
        cpu_refused(&c, &info, sizeof(blocks));
        info = cpu_blit_info(rgba, PIPE_FORMAT_B8G8R8A8_UNORM, 3, &level3, window, &flipped8);
        info.mask = PIPE_MASK_R;
        cpu_refused(&c, &info, sizeof(pixels));
        info = cpu_blit_info(rgba, PIPE_FORMAT_B8G8R8A8_UNORM, 3, &level3, window, &scaled);
        cpu_refused(&c, &info, sizeof(pixels));
        info = cpu_blit_info(rgba, PIPE_FORMAT_R8G8B8A8_UNORM, 3, &level3, window, &flipped8);
        cpu_refused(&c, &info, sizeof(pixels));
        info = cpu_blit_info(rgba, PIPE_FORMAT_B8G8R8A8_UNORM, 3, &beyond, window, &flipped8);
        cpu_refused(&c, &info, sizeof(pixels));
        {
            struct pipe_resource *rgbx =
                cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, 16, 8, 0, PIPE_BIND_SAMPLER_VIEW);
            uint8_t *before = cpu_read(p, rgbx, 0, &level3), *after;
            c.blit_refusal = NULL;
            p->resource_copy_region(p, rgbx, 0, 0, 0, 0, window, 0, &level3);
            after = cpu_read(p, rgbx, 0, &level3);
            CHECK(c.blit_refusal && !memcmp(before, after, 16 * 8 * 4));
            free(before);
            free(after);
            screen.resource_destroy(&screen, rgbx);
        }
        screen.resource_destroy(&screen, window);
        screen.resource_destroy(&screen, dxt);
        screen.resource_destroy(&screen, rgba);
    }

    /* A rectangle in EMGD's layouts has target words for its level (a square
     * power of two) but no render form: the framebuffer binder refuses it, so
     * util_blitter's draw would be skipped and the CPU converts instead. */
    {
        enum { SIDE = 16 };
        const struct pipe_resource t = {.target = PIPE_TEXTURE_RECT,
                                        .format = PIPE_FORMAT_B5G6R5_UNORM,
                                        .width0 = SIDE,
                                        .height0 = SIDE,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct pipe_resource *rect = screen.resource_create(&screen, &t);
        struct pipe_resource *window =
            cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW_W, WINDOW_H, 0,
                     PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET);
        const struct pipe_box to = {.width = SIDE, .height = SIDE, .depth = 1};
        const struct pipe_box from = {
            .x = WINDOW_X, .y = WINDOW_Y, .width = SIDE, .height = -SIDE, .depth = 1};
        struct pipe_surface surface = {.texture = rect, .format = rect->format};
        CHECK(rect && !poulsback_resource_texture(rect, NULL));
        /* the target words are there: only the render form is not */
        CHECK(!poulsback_context_level_target(&c, rect, 0, 0) && !poulsback_surface_form(&surface));
        cpu_window(p, window, true);
        struct pipe_blit_info info = cpu_blit_info(rect, rect->format, 0, &to, window, &from);
        c.blit_refusal = NULL;
        p->blit(p, &info);
        CHECK(!c.blit_refusal && !c.error);
        uint16_t *got = (uint16_t *)cpu_read(p, rect, 0, &to);
        for (unsigned y = 0; y < SIDE; y++)
            for (unsigned x = 0; x < SIDE; x++) {
                const unsigned sx = WINDOW_X + x, sy = WINDOW_Y - 1 - y;
                const uint8_t pixel[4] = {window_b(sx), window_g(sy), window_r(sx, sy),
                                          window_a(sx, sy)};
                uint16_t e = 0;
                CHECK(util_format_translate(rect->format, &e, sizeof(e), 0, 0, window->format,
                                            pixel, sizeof(pixel), 0, 0, 1, 1));
                CHECK(got[y * SIDE + x] == e);
            }
        free(got);
        screen.resource_destroy(&screen, window);
        screen.resource_destroy(&screen, rect);
    }

    /* An sRGB rectangle is stored as the 2D texture of its size, and a frame draws into it: st's
     * framebuffer check asks for the linear format on a 2D target alone, so one without a render
     * form would be complete and its draws skipped. */
    for (unsigned k = 0; k < 4; k++) {
        const unsigned width = k & 1u ? 24 : 16, height = k & 1u ? 10 : 16;
        const enum pipe_format format =
            k & 2u ? PIPE_FORMAT_B8G8R8X8_SRGB : PIPE_FORMAT_B8G8R8A8_SRGB;
        struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                  .format = format,
                                  .width0 = width,
                                  .height0 = height,
                                  .depth0 = 1,
                                  .array_size = 1,
                                  .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct pipe_resource *flat = screen.resource_create(&screen, &t);
        t.target = PIPE_TEXTURE_RECT;
        struct pipe_resource *rect = screen.resource_create(&screen, &t);
        const struct pipe_box box = {.width = (int)width, .height = (int16_t)height, .depth = 1};
        struct sgx535_texture_layout layout[2] = {0};
        uint32_t texels[24 * 16];
        CHECK(flat && rect && !poulsback_resource_texture(flat, &layout[0]) &&
              !poulsback_resource_texture(rect, &layout[1]) &&
              !memcmp(&layout[0], &layout[1], sizeof(layout[0])));
        for (unsigned i = 0; i < ARRAY_SIZE(texels); i++)
            texels[i] = 0x01030507u * (i + 1u);
        cpu_write(p, flat, 0, &box, texels);
        cpu_write(p, rect, 0, &box, texels);
        uint8_t *a = cpu_read(p, flat, 0, &box), *b = cpu_read(p, rect, 0, &box);
        CHECK(!memcmp(a, b, width * height * 4u));
        for (unsigned i = 0; i < width * height; i++) {
            uint32_t got;
            memcpy(&got, b + i * 4u, sizeof(got));
            /* X8 is not data */
            CHECK(!((got ^ texels[i]) & (k & 2u ? 0x00ffffffu : 0xffffffffu)));
        }
        free(a);
        free(b);
        for (unsigned linear = 0; linear < 2; linear++) {
            struct pipe_framebuffer_state fb = {0}, input = {.nr_cbufs = 1,
                                                             .width = (uint16_t)width,
                                                             .height = (uint16_t)height};
            input.cbufs[0] = (struct pipe_surface){
                .texture = rect, .format = linear ? util_format_linear(format) : format};
            CHECK(!poulsback_context_level_target(&c, rect, 0, 0) &&
                  poulsback_surface_form(&input.cbufs[0]));
            CHECK(!poulsback_surface_framebuffer_set(&screen, &fb, &input) &&
                  fb.cbufs[0].texture == rect);
            pipe_resource_reference(&fb.cbufs[0].texture, NULL);
        }
        screen.resource_destroy(&screen, flat);
        screen.resource_destroy(&screen, rect);
    }

    /* The Z24S8 planes of a window's depth into a depth texture, flipped; a
     * stencil-only blit of the pair is skipped (no stencil writer, and the CPU
     * copy keeps depth only with both planes). */
    {
        enum { SW = 80, SH = 48, DW = 64, DH = 32, SX = 4, SY = 45 };
        struct pipe_resource *zs =
            cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, SW, SH, 0, PIPE_BIND_DEPTH_STENCIL);
        struct pipe_resource *tex = cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, DW, DH, 0,
                                             PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
        uint32_t *words = malloc(sizeof(uint32_t) * SW * SH),
                 *sentinel = malloc(sizeof(uint32_t) * DW * DH);
        const struct pipe_box src_all = {.width = SW, .height = SH, .depth = 1};
        const struct pipe_box to = {.width = DW, .height = DH, .depth = 1};
        const struct pipe_box from = {.x = SX, .y = SY, .width = DW, .height = -DH, .depth = 1};
        CHECK(words && sentinel && poulsback_resource_texture(zs, NULL) &&
              poulsback_resource_texture(tex, NULL));
        for (unsigned y = 0; y < SH; y++)
            for (unsigned x = 0; x < SW; x++)
                words[y * SW + x] =
                    ((x * 0x10101u + y * 0x3131u) & 0xffffffu) | ((x * 7u + y * 3u) & 0xffu) << 24;
        for (unsigned i = 0; i < DW * DH; i++)
            sentinel[i] = 0xa5a5a5a5u;
        cpu_write(p, zs, 0, &src_all, words);
        cpu_write(p, tex, 0, &to, sentinel);
        struct pipe_blit_info info = {.dst = {.resource = tex, .box = to, .format = tex->format},
                                      .src = {.resource = zs, .box = from, .format = zs->format},
                                      .mask = PIPE_MASK_ZS,
                                      .filter = PIPE_TEX_FILTER_NEAREST};
        c.blit_refusal = NULL;
        p->blit(p, &info);
        CHECK(!c.blit_refusal && !c.error);
        uint32_t *got = (uint32_t *)cpu_read(p, tex, 0, &to);
        for (unsigned y = 0; y < DH; y++)
            for (unsigned x = 0; x < DW; x++)
                CHECK(got[y * DW + x] == words[(SY - 1 - y) * SW + SX + x]);
        free(got);
        cpu_write(p, tex, 0, &to, sentinel);
        info.mask = PIPE_MASK_S;
        cpu_refused(&c, &info, sizeof(uint32_t) * DW * DH);
        free(words);
        free(sentinel);
        screen.resource_destroy(&screen, zs);
        screen.resource_destroy(&screen, tex);
    }
    /* Packed levels and native depth map the same logical values in both
     * directions; copying one level must not change a neighbouring level. */
    for (unsigned fmt = 0; fmt < 2; fmt++) {
        enum pipe_format f = fmt ? PIPE_FORMAT_Z16_UNORM : PIPE_FORMAT_Z24X8_UNORM;
        struct pipe_resource *chain =
            cpu_make(&screen, f, 32, 32, 3, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *stage =
            cpu_make(&screen, f, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
        const struct pipe_box all = {.width = 8, .height = 8, .depth = 1};
        const struct pipe_box neighbour = {.width = 4, .height = 4, .depth = 1};
        uint32_t z24[64], neighbour24[16];
        uint16_t z16[64], neighbour16[16];
        for (unsigned i = 0; i < 64; i++) {
            z24[i] = (i * 0x30157u) & 0xffffffu;
            z16[i] = (uint16_t)(i * 1039u);
        }
        for (unsigned i = 0; i < 16; i++) {
            neighbour24[i] = 0x500000u + i;
            neighbour16[i] = (uint16_t)(0x5000u + i);
        }
        cpu_write(p, chain, 2, &all, fmt ? (void *)z16 : (void *)z24);
        cpu_write(p, chain, 3, &neighbour, fmt ? (void *)neighbour16 : (void *)neighbour24);
        p->resource_copy_region(p, stage, 0, 0, 0, 0, chain, 2, &all);
        uint8_t *got = cpu_read(p, stage, 0, &all);
        CHECK(!memcmp(got, fmt ? (void *)z16 : (void *)z24, fmt ? sizeof(z16) : sizeof(z24)));
        free(got);
        p->resource_copy_region(p, chain, 2, 0, 0, 0, stage, 0, &all);
        got = cpu_read(p, chain, 2, &all);
        CHECK(!memcmp(got, fmt ? (void *)z16 : (void *)z24, fmt ? sizeof(z16) : sizeof(z24)));
        free(got);
        got = cpu_read(p, chain, 3, &neighbour);
        CHECK(!memcmp(got, fmt ? (void *)neighbour16 : (void *)neighbour24,
                      fmt ? sizeof(neighbour16) : sizeof(neighbour24)));
        free(got);
        struct pipe_context other = {.screen = &screen};
        CHECK(!poulsback_resource_stage_begin(chain, p));
        CHECK(poulsback_resource_slice_access(chain, &other) == -EBUSY);
        CHECK(!poulsback_resource_stage_copy(p, chain, 2, 0, stage, false, NULL));
        got = cpu_read(p, stage, 0, &all);
        CHECK(!memcmp(got, fmt ? (void *)z16 : (void *)z24, fmt ? sizeof(z16) : sizeof(z24)));
        free(got);
        CHECK(!poulsback_resource_stage_copy(p, chain, 2, 0, stage, true, NULL));
        CHECK(!poulsback_resource_stage_end(chain, p, false));
        CHECK(!poulsback_resource_slice_access(chain, &other));
        screen.resource_destroy(&screen, stage);
        screen.resource_destroy(&screen, chain);
    }
    z16_map(&screen, p);
    CHECK(!poulsback_ws_render_destroy(c.render) && !indices_live && !context_live &&
          !engine_live && !multi_live);
    depth_sampling = multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !close(multi_memory));
    multi_memory = -1;
    printf("CPU blits: %u converting copies into levels the draw cannot reach (%u destinations "
           "leave their last levels to util_blitter), a rectangle, Z24S8 planes, a texture copy, 7 "
           "refusals; a Z16 texture's map over its D24S8 planes\n",
           copies, kept);
}

/* The rename outcomes the resource layer counts (wrapped: the counters are private to
 * poulsback_metrics.c). */
static unsigned rename_counted[POULSBACK_METRICS_RENAMES];
void __real_poulsback_metrics_rename(enum poulsback_metrics_rename, uint64_t);
void __wrap_poulsback_metrics_rename(enum poulsback_metrics_rename, uint64_t);
void __wrap_poulsback_metrics_rename(enum poulsback_metrics_rename outcome, uint64_t bytes)
{
    rename_counted[outcome]++;
    __real_poulsback_metrics_rename(outcome, bytes);
}
/* Shadow copies forward, counted the same way. */
static unsigned shadow_copied;
static uint64_t shadow_copied_bytes;
void __real_poulsback_metrics_shadow_copy(uint64_t);
void __wrap_poulsback_metrics_shadow_copy(uint64_t);
void __wrap_poulsback_metrics_shadow_copy(uint64_t bytes)
{
    shadow_copied++;
    shadow_copied_bytes += bytes;
    __real_poulsback_metrics_shadow_copy(bytes);
}
static unsigned rename_flushes;
static void rename_flush(struct pipe_context *p, struct pipe_fence_handle **f, unsigned flags)
{
    (void)p;
    (void)f;
    (void)flags;
    rename_flushes++;
}
/* A copy of IMAGE's first BYTES. */
static uint8_t *image_bytes(struct poulsback_ws_image *image, size_t bytes)
{
    void *map = NULL;
    uint64_t size = 0;
    uint8_t *out = malloc(bytes);
    CHECK(out && !poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_READ, &map, &size) &&
          size >= bytes);
    memcpy(out, map, bytes);
    poulsback_ws_image_cpu_end(image);
    return out;
}
/* One draw's texture capture of unit 0, adopted by the open frame as a draw's commit does. */
static void rename_draw(struct poulsback_context *c, struct poulsback_fragment_texture *out)
{
    struct poulsback_texture_capture cap = {0};
    const char *why = NULL;
    CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, out, &why, &cap));
    CHECK(!poulsback_context_texture_capture_adopt(c, &cap));
}
/* R on unit 0 of C, sampled with nearest levels, or trilinear (an NPOT chain's POT shadow);
 * the caller drops *VIEW and *STATE. */
static void rename_bind(struct poulsback_context *c, struct pipe_resource *r, bool trilinear,
                        struct pipe_sampler_view **view, void **state)
{
    const unsigned filter = trilinear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = filter,
                                               .mag_img_filter = filter,
                                               .min_mip_filter =
                                                   trilinear       ? PIPE_TEX_MIPFILTER_LINEAR
                                                   : r->last_level ? PIPE_TEX_MIPFILTER_NEAREST
                                                                   : PIPE_TEX_MIPFILTER_NONE,
                                               .max_lod = 8};
    const struct pipe_sampler_view d = {.target = PIPE_TEXTURE_2D,
                                        .format = r->format,
                                        .u.tex = {.last_level = r->last_level},
                                        .swizzle_r = PIPE_SWIZZLE_X,
                                        .swizzle_g = PIPE_SWIZZLE_Y,
                                        .swizzle_b = PIPE_SWIZZLE_Z,
                                        .swizzle_a = PIPE_SWIZZLE_W};
    CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, state));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, state));
    CHECK(!poulsback_sampler_view_create(c->samplers, r, &d, view));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, view));
}
static void rename_unbind(struct poulsback_context *c, struct pipe_sampler_view **view, void *state)
{
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(view, NULL);
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c->samplers, state));
    poulsback_context_texture_units_release(c);
}
/* The open frame is submitted (by the fixture's flush, which only counts) and the next
 * one begins. */
static void rename_next_frame(struct poulsback_context *c)
{
    CHECK(!poulsback_context_textures_release(c));
    poulsback_context_frame_closed(c);
    CHECK(!c->frame_renamed_bytes);
    c->frame = true;
}
static bool rename_level_is(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                            uint32_t value)
{
    const struct pipe_box box = {.width = (int)MAX2(r->width0 >> level, 1u),
                                 .height = (int)MAX2(r->height0 >> level, 1u),
                                 .depth = 1};
    uint32_t *got = (uint32_t *)cpu_read(p, r, level, &box);
    bool same = true;
    for (int i = 0; i < box.width * box.height; i++)
        same &= got[i] == value;
    free(got);
    return same;
}
/* A submitted job's hold on IMAGE (ON) or its retirement: a reference and the BO's
 * reservation. The export makes the image one whose jobs only the kernel knows: no job of this
 * winsys is behind the reservation. */
static void job_hold(struct poulsback_ws_image *image, bool on)
{
    uint32_t handle = 0;
    uint64_t va = 0;
    int fd = -1;
    CHECK(!poulsback_ws_image_gpu(image, &handle, &va));
    CHECK(!on || (!poulsback_ws_image_export(image, &fd) && !close(fd)));
    reserve(handle, on);
    CHECK(on ? !poulsback_ws_image_ref(image) : !poulsback_ws_image_unref(image));
}
/* A CPU write into a texture whose current storage the open frame samples renames it, a
 * stride image (one level), a mip chain in EMGD's layouts and a sampled POT shadow alike:
 * the frame keeps the old bytes, draws after the write take the new storage, and a write
 * before the next draw goes into the new storage without a second copy. A read, the frame's
 * target, an open transfer, a slice owner, shared or exported storage, more than 1 MiB and a
 * spent frame budget are refused, so the frame is flushed as before. */
static void sampled_write_rename(int fd)
{
    enum { SIDE = 64, PW = 16, PH = 4 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen,
                                           .flush = rename_flush,
                                           .sampler_view_destroy = destroy_sampler_view}};
    struct pipe_context *p = &c.base;
    const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
    const struct pipe_box part = {.x = 8, .y = 16, .width = PW, .height = PH, .depth = 1};
    static uint32_t texels[128 * 128], patch[PW * PH];
    uint64_t charged = 0;
    multi_memory = memfd_create("poulsback-rename", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        texels[i] = 0x01000000u * (i & 0xffu) + i;
    for (unsigned i = 0; i < PW * PH; i++)
        patch[i] = 0xc0de0000u + i;
    for (unsigned last = 0; last <= 6; last += 6) {
        struct poulsback_ws_image *held, *now, *again;
        struct poulsback_ws_storage_info storage;
        struct poulsback_fragment_texture first = {0}, second = {0}, next = {0};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, last,
                                           PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET);
        CHECK(!poulsback_resource_texture(r, NULL) == (last != 0));
        cpu_write(p, r, 0, &all, texels);
        for (unsigned level = 1; level <= last; level++) {
            const struct pipe_box box = {
                .width = SIDE >> level, .height = SIDE >> level, .depth = 1};
            uint32_t fill[32 * 32];
            for (unsigned i = 0; i < ARRAY_SIZE(fill); i++)
                fill[i] = 0x10101010u * level;
            cpu_write(p, r, level, &box, fill);
        }
        rename_bind(&c, r, false, &view, &state);
        c.frame = true;
        rename_flushes = 0;
        rename_draw(&c, &first);
        CHECK(c.frame_texture_count == 1 && (held = c.frame_image[0]) &&
              poulsback_resource_current_image(r, held) &&
              !poulsback_ws_image_storage_info(held, &storage));
        uint8_t *old = image_bytes(held, storage.bytes);

        /* the write renames; a second one before a draw writes into the new storage */
        cpu_write(p, r, 0, &part, patch);
        CHECK(!rename_flushes && !c.error && !poulsback_resource_domain_error(domain));
        CHECK(!poulsback_resource_current_image(r, held) && c.frame_renamed_bytes == storage.bytes);
        CHECK(!poulsback_resource_image_acquire(r, &now) && now != held);
        cpu_write(p, r, 0, &part, patch);
        CHECK(!rename_flushes && c.frame_renamed_bytes == storage.bytes);
        CHECK(!poulsback_resource_image_acquire(r, &again) && again == now);
        CHECK(!poulsback_ws_image_unref(again));
        uint8_t *kept = image_bytes(held, storage.bytes);
        CHECK(!memcmp(old, kept, storage.bytes));
        /* a draw after the write takes the new storage's words; the frame holds both */
        rename_draw(&c, &second);
        CHECK(c.frame_texture_count == 2 && c.frame_image[1] == now &&
              memcmp(first.words, second.words, sizeof(first.words)));
        /* drawn again, it renames again: a level of the chain, or the one level */
        const unsigned level = last ? 2u : 0u;
        const struct pipe_box small = {.width = PW, .height = PH, .depth = 1};
        cpu_write(p, r, level, &small, patch);
        CHECK(!rename_flushes && c.frame_renamed_bytes == 2u * storage.bytes);
        CHECK(!poulsback_resource_current_image(r, now));
        CHECK(!poulsback_ws_image_unref(now));
        /* a read sees the frame: it flushes, and finds the writes over the old bytes */
        uint32_t *got = (uint32_t *)cpu_read(p, r, 0, &all);
        CHECK(rename_flushes == 1);
        for (unsigned y = 0; y < SIDE; y++)
            for (unsigned x = 0; x < SIDE; x++) {
                const bool in =
                    (x >= 8 && x < 8 + PW && y >= 16 && y < 16 + PH) || (!last && x < PW && y < PH);
                const uint32_t want = !last && x < PW && y < PH ? patch[y * PW + x]
                                      : in                      ? patch[(y - 16) * PW + x - 8]
                                                                : texels[y * SIDE + x];
                CHECK(got[y * SIDE + x] == want);
            }
        free(got);
        if (last)
            CHECK(rename_level_is(p, r, 1, 0x10101010u) && rename_level_is(p, r, 3, 0x30303030u));
        /* the next frame's draw takes the current storage */
        rename_next_frame(&c);
        rename_draw(&c, &next);
        CHECK(c.frame_texture_count == 1 && poulsback_resource_current_image(r, c.frame_image[0]) &&
              memcmp(first.words, next.words, sizeof(next.words)) &&
              memcmp(second.words, next.words, sizeof(next.words)));
        /* the frame's target and an open transfer keep their storage */
        CHECK(!poulsback_resource_image_acquire(r, &now));
        rename_flushes = 0;
        c.scene_target = r;
        cpu_write(p, r, 0, &part, patch);
        CHECK(rename_flushes == 1 && !poulsback_resource_image_acquire(r, &again) && again == now);
        CHECK(!poulsback_ws_image_unref(again));
        c.scene_target = NULL;
        struct pipe_transfer *t = NULL;
        CHECK(c.resource_map(p, r, 0, PIPE_MAP_READ, &all, &t));
        CHECK(poulsback_resource_texture_rename(r, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
        p->texture_unmap(p, t);
        /* a slice owner, and a budget below the storage */
        CHECK(!poulsback_resource_slice_begin(r, p));
        CHECK(poulsback_resource_texture_rename(r, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
        CHECK(!poulsback_resource_slice_end(r, p));
        CHECK(poulsback_resource_texture_rename(r, storage.bytes - 1u, false, &charged) ==
              -EOPNOTSUPP);
        /* depth planes have no image to rename: refused, and counted as the other storage
         * that is never renamed */
        struct pipe_resource *planes = cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 16, 16, 0,
                                                PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
        const unsigned other = rename_counted[POULSBACK_METRICS_RENAME_OTHER];
        CHECK(poulsback_resource_texture_rename(planes, UINT64_MAX, false, &charged) == -EINVAL);
        CHECK(rename_counted[POULSBACK_METRICS_RENAME_OTHER] == other + 1u);
        screen.resource_destroy(&screen, planes);
        CHECK(!poulsback_resource_image_acquire(r, &again) && again == now);
        CHECK(!poulsback_ws_image_unref(again) && !poulsback_ws_image_unref(now));
        /* no open frame samples it, a submitted job still does: a whole-image write renames
         * instead of waiting for that job (the job keeps the old storage) */
        if (!last) {
            struct poulsback_ws_storage_info busy;
            rename_next_frame(&c);
            CHECK(!poulsback_resource_image_acquire(r, &now) &&
                  !poulsback_ws_image_storage_info(now, &busy));
            job_hold(now, true);
            rename_flushes = 0;
            cpu_write(p, r, 0, &all, texels);
            CHECK(!rename_flushes && !c.error && !poulsback_resource_current_image(r, now) &&
                  c.frame_renamed_bytes == busy.bytes);
            job_hold(now, false);
            /* idle storage takes the write in place */
            CHECK(!poulsback_resource_image_acquire(r, &again));
            cpu_write(p, r, 0, &all, texels);
            CHECK(poulsback_resource_current_image(r, again) &&
                  c.frame_renamed_bytes == busy.bytes);
            CHECK(!poulsback_ws_image_unref(again) && !poulsback_ws_image_unref(now));
            poulsback_context_frame_closed(&c);
        }
        free(old);
        free(kept);
        c.frame = false;
        CHECK(!poulsback_context_textures_release(&c));
        rename_unbind(&c, &view, state);
        screen.resource_destroy(&screen, r);
    }

    /* a sampled POT shadow of an NPOT chain: the frame keeps it, the next draw rebuilds one */
    {
        enum { W = 128, H = 112 };
        const struct pipe_box npot = {.width = W, .height = H, .depth = 1};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        struct poulsback_fragment_texture first = {0}, second = {0};
        struct poulsback_ws_image *canonical;
        struct pipe_resource *r =
            cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 6, PIPE_BIND_SAMPLER_VIEW);
        for (unsigned i = 0; i < W * H; i++)
            texels[i] = 0xff000000u | i;
        cpu_write(p, r, 0, &npot, texels);
        rename_bind(&c, r, true, &view, &state);
        c.frame = true;
        rename_flushes = 0;
        rename_draw(&c, &first);
        CHECK(!poulsback_resource_image_acquire(r, &canonical));
        struct poulsback_ws_image *shadow = c.frame_image[0];
        CHECK(c.frame_texture_count == 1 && shadow != canonical &&
              poulsback_resource_current_image(r, shadow));
        CHECK(!poulsback_ws_image_unref(canonical));
        cpu_write(p, r, 0, &part, patch);
        CHECK(!rename_flushes && !poulsback_resource_current_image(r, shadow));
        rename_draw(&c, &second);
        CHECK(c.frame_texture_count == 2 && c.frame_image[1] != shadow &&
              memcmp(first.words, second.words, sizeof(first.words)));
        c.frame = false;
        CHECK(!poulsback_context_textures_release(&c));
        rename_unbind(&c, &view, state);
        screen.resource_destroy(&screen, r);
    }

    /* more than 1 MiB, unless nothing is copied; shared and exported storage */
    struct pipe_resource *big =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 1024, 512, 0, PIPE_BIND_SAMPLER_VIEW);
    CHECK(poulsback_resource_texture_rename(big, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
    CHECK(!poulsback_resource_texture_rename(big, UINT64_MAX, true, &charged));
    screen.resource_destroy(&screen, big);
    struct pipe_resource *shared = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0,
                                            PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED);
    CHECK(poulsback_resource_texture_rename(shared, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
    screen.resource_destroy(&screen, shared);
    struct pipe_resource *exported =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0, PIPE_BIND_SAMPLER_VIEW);
    CHECK(!poulsback_resource_texture_rename(exported, UINT64_MAX, true, &charged) &&
          charged >= SIDE * SIDE * 4u);
    struct winsys_handle h = {.type = WINSYS_HANDLE_TYPE_FD};
    CHECK(screen.resource_get_handle(&screen, NULL, exported, &h, 0));
    close((int)h.handle);
    CHECK(poulsback_resource_texture_rename(exported, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
    screen.resource_destroy(&screen, exported);

    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
    puts("sampled write: renamed once per drawn storage, the frame keeps its bytes and the next "
         "draw takes the new storage; refusals flush");
}

/* R on unit 0 of C under a REPEAT bilinear sampler (a POT stride image's POT shadow); the
 * caller drops *VIEW and *STATE as rename_unbind does. */
static void shadow_bind(struct poulsback_context *c, struct pipe_resource *r,
                        struct pipe_sampler_view **view, void **state)
{
    const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    const struct pipe_sampler_view d = {.target = PIPE_TEXTURE_2D,
                                        .format = r->format,
                                        .swizzle_r = PIPE_SWIZZLE_X,
                                        .swizzle_g = PIPE_SWIZZLE_Y,
                                        .swizzle_b = PIPE_SWIZZLE_Z,
                                        .swizzle_a = PIPE_SWIZZLE_W};
    CHECK(!poulsback_sampler_state_create(c->samplers, &sampler, state));
    CHECK(!poulsback_sampler_states_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, state));
    CHECK(!poulsback_sampler_view_create(c->samplers, r, &d, view));
    CHECK(!poulsback_sampler_views_bind(c->samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, view));
}
/* R's POT shadow as a draw takes it (APRON: its apron copy), with a copy of its bytes in
 * *BYTES (*SIZE of them). */
static struct poulsback_ws_image *shadow_now(struct pipe_resource *r, bool apron, uint8_t **bytes,
                                             uint64_t *size)
{
    struct poulsback_ws_image *image = NULL;
    struct poulsback_ws_storage_info storage;
    int dbg = apron ? poulsback_resource_apron_acquire(r, NULL, NULL, &image)
                    : poulsback_resource_pot_acquire(r, NULL, NULL, &image);
    if (dbg)
        fprintf(stderr, "DBG %ux%u apron %d ret %d\n", r->width0, r->height0, apron, dbg);
    CHECK(!dbg && !poulsback_ws_image_storage_info(image, &storage));
    *size = storage.bytes;
    *bytes = image_bytes(image, storage.bytes);
    CHECK(!poulsback_ws_image_unref(image));
    return image;
}
/* The power-of-two copies of a DXT chain, resampled and unscaled, hold what those of a BGRA8 chain
 * with the decoded texels do, also after a write of one block; a read of the texture returns its
 * blocks. A copy takes storage when it is first asked for, and gives it back with the texture. */
static void dxt_chain_shadow(int fd)
{
    enum { W = 100, H = 60, LAST = 6 };
    /* a view of the first, without alpha, makes it one: its texels are the second's */
    static const enum pipe_format formats[] = {PIPE_FORMAT_DXT1_RGB, PIPE_FORMAT_DXT1_RGBA,
                                               PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT5_RGBA};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen}};
    struct pipe_context *p = &c.base;
    multi_memory = memfd_create("poulsback-dxt-shadow", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(formats); i++) {
        const enum pipe_format format = formats[i / 2], decoded = formats[MAX2(i / 2, 1)];
        const bool container = i & 1;
        const unsigned none = multi_live;
        struct pipe_resource *twins[2] = {
            cpu_make(&screen, format, W, H, LAST, PIPE_BIND_SAMPLER_VIEW),
            cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, LAST, PIPE_BIND_SAMPLER_VIEW)};
        uint8_t *before = NULL;
        /* step LAST + 1 writes the block at (4, 4) of level 2 */
        for (unsigned step = 0; step <= LAST + 1; step++) {
            const bool part = step > LAST;
            const unsigned level = part ? 2 : step;
            const struct pipe_box box = {.x = part ? 4 : 0,
                                         .y = part ? 4 : 0,
                                         .width = part ? 4 : MAX2(W >> level, 1),
                                         .height = part ? 4 : MAX2(H >> level, 1),
                                         .depth = 1};
            const unsigned w = (unsigned)box.width, h = (unsigned)box.height,
                           stride = util_format_get_stride(format, w),
                           bytes = stride * util_format_get_nblocksy(format, h);
            uint8_t *blocks = malloc(bytes), *texels = malloc((size_t)w * h * 4u), *copies[2];
            uint32_t size = 0;
            CHECK(blocks && texels);
            for (unsigned b = 0; b < bytes; b++)
                blocks[b] = (uint8_t)((b * 2654435761u + step * 40503u) >> 11);
            util_format_unpack_rgba_8unorm_rect(decoded, texels, w * 4u, blocks, stride, w, h);
            for (unsigned t = 0; t < w * h; t++) {
                const uint8_t red = texels[4 * t];
                texels[4 * t] = texels[4 * t + 2], texels[4 * t + 2] = red;
            }
            cpu_write(p, twins[0], level, &box, blocks);
            cpu_write(p, twins[1], level, &box, texels);
            uint8_t *got = cpu_read(p, twins[0], level, &box);
            CHECK(!memcmp(got, blocks, bytes));
            free(got);
            free(texels);
            free(blocks);
            CHECK(multi_live == none + (part ? 4 : 2));
            if (step < LAST)
                continue;
            for (unsigned k = 0; k < 2; k++) {
                struct poulsback_ws_image *image = NULL;
                struct sgx535_texture_layout l;
                CHECK(!(container ? poulsback_resource_container_acquire(twins[k], &l, NULL, &image)
                                  : poulsback_resource_pot_acquire(twins[k], &l, NULL, &image)));
                CHECK(l.width == 128 && l.height == 64 && l.encoded == SGX535_TEXEL_NONE &&
                      (!k || l.size == size));
                size = l.size;
                copies[k] = image_bytes(image, size);
                CHECK(!poulsback_ws_image_unref(image));
            }
            CHECK(!memcmp(copies[0], copies[1], size));
            CHECK(!part || memcmp(before, copies[0], size));
            free(before);
            free(copies[1]);
            before = copies[0];
        }
        free(before);
        screen.resource_destroy(&screen, twins[0]);
        CHECK(multi_live == none + 2);
        screen.resource_destroy(&screen, twins[1]);
    }
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
}
/* An NPOT chain the program renders to or blits to has no shadow, whatever is loaded later. */
static void rendered_chain_no_shadow(int fd, bool oned)
{
    enum { W = 100, LAST = 6 };
    static const enum pipe_format formats[] = {PIPE_FORMAT_B5G5R5X1_UNORM,
                                               PIPE_FORMAT_B8G8R8X8_UNORM};
    static const uint32_t zeros[W * 60];
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen}};
    struct pipe_context *p = &c.base;
    multi_memory = memfd_create("poulsback-rendered-chain", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    const int H = oned ? 1 : 60;
    const struct pipe_box all = {.width = W, .height = H, .depth = 1};
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(formats); i++) {
        const enum pipe_format format = formats[i / 2];
        const unsigned bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
        const enum pipe_texture_target target = oned ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D;
        struct pipe_resource *r = cpu_make_target(&screen, target, format, W, H, LAST, bind),
                             *other = cpu_make_target(&screen, target, format, W, H, LAST, bind);
        struct poulsback_ws_image *image = NULL;
        struct sgx535_texture_layout l;
        cpu_write(p, r, 0, &all, zeros);
        cpu_write(p, other, 0, &all, zeros);
        CHECK(!poulsback_resource_pot_acquire(r, &l, NULL, &image) &&
              !poulsback_ws_image_unref(image));
        if (i & 1) {
            const struct pipe_framebuffer_state fb = {.width = W,
                                                      .height = H,
                                                      .nr_cbufs = 1,
                                                      .cbufs = {{.texture = r, .format = format}}},
                                                none = {0};
            p->set_framebuffer_state(p, &fb);
            p->set_framebuffer_state(p, &none);
        } else {
            const struct pipe_blit_info copy = cpu_blit_info(r, format, 0, &all, other, &all);
            p->blit(p, &copy);
        }
        cpu_write(p, r, 0, &all, zeros);
        CHECK(poulsback_resource_pot_acquire(r, &l, NULL, &image) == -EOPNOTSUPP &&
              poulsback_resource_container_acquire(r, &l, NULL, &image) == -EOPNOTSUPP);
        screen.resource_destroy(&screen, r);
        screen.resource_destroy(&screen, other);
    }
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
}
/* A POT shadow a submitted job samples holds the BO's reservation, not gpu_refs. A CPU write
 * of its texture and the next draw take fresh shadow storage with no SYNC_START that writes
 * a reserved BO (the kernel's wait), the job's shadow keeps the bytes its draws read, and the
 * fresh shadow holds the bytes an idle shadow's in-place rebuild writes. With FLIGHT frames
 * in flight, UPDATES writes leave at most FLIGHT + 1 shadows live. */
static void sampled_shadow_fresh(int fd)
{
    enum { SIDE = 64, PW = 16, PH = 4, FLIGHT = 2, UPDATES = 8 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen,
                                           .flush = rename_flush,
                                           .sampler_view_destroy = destroy_sampler_view}};
    struct pipe_context *p = &c.base;
    const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
    const struct pipe_box part = {.x = 8, .y = 16, .width = PW, .height = PH, .depth = 1};
    static uint32_t texels[SIDE * SIDE], patch[PW * PH];
    struct poulsback_fragment_texture first = {0}, second = {0}, next = {0};
    struct pipe_sampler_view *view = NULL;
    void *state = NULL;
    multi_memory = memfd_create("poulsback-shadow", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        texels[i] = 0x01000000u * (i & 0xffu) + i;
    for (unsigned i = 0; i < PW * PH; i++)
        patch[i] = 0xc0de0000u + i;
    struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0,
                                       PIPE_BIND_SAMPLER_VIEW),
                         *twin = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0,
                                          PIPE_BIND_SAMPLER_VIEW);
    cpu_write(p, r, 0, &all, texels);
    cpu_write(p, twin, 0, &all, texels);
    shadow_bind(&c, r, &view, &state);
    c.frame = true;
    rename_flushes = 0;
    rename_draw(&c, &first);
    struct poulsback_ws_image *canonical = NULL, *held = c.frame_image[0];
    CHECK(c.frame_texture_count == 1 && !poulsback_resource_image_acquire(r, &canonical) &&
          held != canonical && poulsback_resource_current_image(r, held));
    CHECK(!poulsback_ws_image_unref(canonical));
    uint64_t bytes = 0, twin_bytes = 0, now_bytes = 0;
    uint8_t *old = NULL, *now = NULL, *idle_before = NULL, *idle_after = NULL;
    CHECK(shadow_now(r, false, &old, &bytes) == held);

    /* the frame is submitted: its job samples HELD; a write and the next draw */
    job_hold(held, true);
    rename_next_frame(&c);
    cpu_write(p, r, 0, &part, patch);
    reserved_write_syncs = 0;
    rename_draw(&c, &second);
    struct poulsback_ws_image *fresh = c.frame_image[0];
    CHECK(!rename_flushes && !reserved_write_syncs && !c.error &&
          !poulsback_resource_domain_error(domain));
    CHECK(c.frame_texture_count == 1 && fresh != held &&
          poulsback_resource_current_image(r, fresh) &&
          !poulsback_resource_current_image(r, held) &&
          memcmp(first.words, second.words, sizeof(first.words)));
    uint8_t *kept = image_bytes(held, bytes);
    CHECK(!memcmp(old, kept, bytes));
    CHECK(shadow_now(r, false, &now, &now_bytes) == fresh && now_bytes == bytes);
    /* the twin's shadow, idle: the same write rebuilds it in place, to the same bytes */
    struct poulsback_ws_image *idle = shadow_now(twin, false, &idle_before, &twin_bytes);
    cpu_write(p, twin, 0, &part, patch);
    CHECK(shadow_now(twin, false, &idle_after, &twin_bytes) == idle && twin_bytes == bytes &&
          !memcmp(idle_after, now, bytes) && memcmp(idle_before, idle_after, bytes));
    CHECK(!reserved_write_syncs);

    /* FLIGHT frames in flight: each frame's job holds the shadow it drew */
    const unsigned others = multi_live - 2u; /* HELD and FRESH are the two shadows */
    struct poulsback_ws_image *flight[UPDATES + 1] = {held};
    unsigned queued = 1, retired = 0;
    for (unsigned i = 0; i < UPDATES; i++) {
        struct poulsback_ws_image *drawn = c.frame_image[0];
        job_hold(drawn, true);
        flight[queued++] = drawn;
        rename_next_frame(&c);
        while (queued - retired > FLIGHT)
            job_hold(flight[retired++], false);
        patch[0] = 0xbeef0000u + i;
        cpu_write(p, r, 0, &part, patch);
        rename_draw(&c, &next);
        CHECK(c.frame_texture_count == 1 && c.frame_image[0] != drawn && !reserved_write_syncs);
        CHECK(multi_live - others <= FLIGHT + 1u);
    }
    while (retired < queued)
        job_hold(flight[retired++], false);
    /* the shadow and its spares, none of them sampled now */
    CHECK(!reserved_count && multi_live - others <= FLIGHT + 1u);
    /* An exported texture is written by its holder, which dirties no shadow: the export gives
     * up the shadow with its spares (the open frame keeps the one it drew), and no draw takes
     * one again. */
    {
        struct winsys_handle h = {.type = WINSYS_HANDLE_TYPE_FD};
        struct poulsback_ws_image *none = NULL;
        const unsigned shadows = multi_live - others;
        CHECK(shadows > 1u && poulsback_resource_current_image(r, c.frame_image[0]));
        /* The newest spare's close fails after the shadow's reference was released: the
         * export stands, the shadow is forgotten (never released twice) and the spares wait. */
        multi_close_fail = true;
        CHECK(screen.resource_get_handle(&screen, NULL, r, &h, 0) && !close((int)h.handle));
        CHECK(!multi_close_fail && multi_live - others == shadows &&
              !poulsback_resource_domain_error(domain) &&
              !poulsback_resource_current_image(r, c.frame_image[0]));
        CHECK(poulsback_resource_pot_acquire(r, NULL, NULL, &none) == -EOPNOTSUPP && !none);
        /* the next release lets go of the spares alone */
        poulsback_resource_shadow_disqualify(r);
        CHECK(multi_live - others == 1u && !poulsback_resource_domain_error(domain));
    }
    uint32_t *got = (uint32_t *)cpu_read(p, r, 0, &part);
    CHECK(!memcmp(got, patch, sizeof(patch)));
    free(got);
    free(old);
    free(kept);
    free(now);
    free(idle_before);
    free(idle_after);
    c.frame = false;
    CHECK(!poulsback_context_textures_release(&c));
    rename_unbind(&c, &view, state);
    screen.resource_destroy(&screen, r);
    screen.resource_destroy(&screen, twin);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
    printf("sampled shadow: a write of a texture whose shadow a submitted job samples takes fresh "
           "shadow storage without a wait, the job keeps its bytes; %u updates with %u frames in "
           "flight keep at most %u shadows\n",
           (unsigned)UPDATES, (unsigned)FLIGHT, (unsigned)FLIGHT + 1u);
}

/* A texture whose copy has no memory is read without it for the rest of that frame, with no other
 * request for memory, and the next frame's first draw makes the copy: an apron copy, a POT shadow
 * and an NPOT chain's container, then an apron copy that a job samples when its texture changes.
 * A chain refused its container alone takes no POT shadow, whose resampled texels would stay; one
 * that USE cannot read by levels takes it, for its draw would be lost. */
static void refused_copy_again(int fd)
{
    static const struct {
        uint32_t w, h, last_level;
        unsigned apron, refusals;
        enum pipe_format format;
    } cases[] = {{60, 40, 0, SGX535_FS_APRON_COPY, 100, PIPE_FORMAT_B8G8R8A8_UNORM},
                 {64, 64, 0, SGX535_FS_APRON_NONE, 100, PIPE_FORMAT_B8G8R8A8_UNORM},
                 {128, 112, 7, SGX535_FS_APRON_CONTAINER, 100, PIPE_FORMAT_B8G8R8A8_UNORM},
                 {128, 112, 7, SGX535_FS_APRON_CONTAINER, 1, PIPE_FORMAT_B8G8R8A8_UNORM},
                 {128, 112, 7, SGX535_FS_APRON_CONTAINER, 1, PIPE_FORMAT_B5G6R5_UNORM}};
    static uint32_t texels[128 * 112];
    struct pipe_screen screen = {.caps = {.max_texture_lod_bias = 3.875f}};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen,
                                           .flush = rename_flush,
                                           .sampler_view_destroy = destroy_sampler_view}};
    multi_memory = memfd_create("poulsback-refused-copy", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    c.frame = true;
    for (unsigned i = 0; i < 128 * 112; i++)
        texels[i] = 0xff000000u + i;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const bool chain = cases[k].last_level != 0;
        const struct pipe_box all = {
            .width = (int)cases[k].w, .height = (int)cases[k].h, .depth = 1};
        const unsigned filter = chain ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
        const struct pipe_sampler_state sampler = {
            .wrap_s = PIPE_TEX_WRAP_REPEAT,
            .wrap_t = PIPE_TEX_WRAP_REPEAT,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = filter,
            .mag_img_filter = filter,
            .min_mip_filter = chain ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NONE,
            .max_lod = 8};
        struct pipe_resource *r = cpu_make(&screen, cases[k].format, cases[k].w, cases[k].h,
                                           cases[k].last_level, PIPE_BIND_SAMPLER_VIEW);
        const struct pipe_sampler_view d = {.target = PIPE_TEXTURE_2D,
                                            .format = r->format,
                                            .u.tex = {.last_level = r->last_level},
                                            .swizzle_r = PIPE_SWIZZLE_X,
                                            .swizzle_g = PIPE_SWIZZLE_Y,
                                            .swizzle_b = PIPE_SWIZZLE_Z,
                                            .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        struct poulsback_fragment_texture without = {0}, again = {0}, with = {0};
        cpu_write(&c.base, r, 0, &all, texels);
        CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &d, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));

        for (unsigned round = 0; round < (cases[k].apron == SGX535_FS_APRON_COPY ? 2u : 1u);
             round++) {
            struct poulsback_ws_image *sampled = round ? c.frame_image[0] : NULL;
            if (round) { /* a job samples the copy, so the write asks for storage of its own */
                CHECK(sampled && c.frame_texture_count == 1);
                job_hold(sampled, true);
                rename_next_frame(&c);
                texels[0] ^= 0xffu;
                cpu_write(&c.base, r, 0, &all, texels);
            }
            const unsigned before = multi_next;
            multi_create_refusals = cases[k].refusals;
            rename_draw(&c, &without);
            const unsigned left = multi_create_refusals;
            CHECK(left < cases[k].refusals && without.form.apron == SGX535_FS_APRON_NONE);
            if (r->format != PIPE_FORMAT_B8G8R8A8_UNORM) {
                CHECK(multi_next == before + 1u); /* the POT shadow */
                break;
            }
            CHECK(multi_next == before && c.frame_texture_count == 1 &&
                  poulsback_resource_current_image(r, c.frame_image[0]));
            /* the frame's other draws read it the same way, from a unit's words or, after another
             * binding, from the texture's */
            rename_draw(&c, &again);
            CHECK(!memcmp(&again, &without, sizeof(again)));
            pipe_resource_reference(&c.texture_unit[0].resource, NULL);
            rename_draw(&c, &again);
            CHECK(!memcmp(&again, &without, sizeof(again)));
            CHECK(multi_create_refusals == left && c.frame_texture_count == 1);

            multi_create_refusals = 0;
            rename_next_frame(&c);
            const unsigned made = multi_next;
            rename_draw(&c, &with);
            CHECK(multi_next == made + 1u && with.form.apron == cases[k].apron);
            CHECK(with.handle != without.handle &&
                  memcmp(with.words, without.words, sizeof(with.words)));
            rename_next_frame(&c);
            memset(&again, 0, sizeof(again)); /* a capture writes only the words a texture has */
            rename_draw(&c, &again);
            CHECK(multi_next == made + 1u && !memcmp(&again, &with, sizeof(again)));
            CHECK(!c.error && !poulsback_resource_domain_error(domain));
            if (round)
                job_hold(sampled, false);
        }
        rename_next_frame(&c);
        rename_unbind(&c, &view, state);
        screen.resource_destroy(&screen, r);
    }
    c.frame = false;
    CHECK(!poulsback_context_textures_release(&c));
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
    puts("refused copy: a texture without memory for its copy is read without it until the frame "
         "ends, the next frame makes the copy");
}

static uint32_t box_seed = 0x7e57b0c5u;
static uint32_t box_rand(void)
{
    box_seed ^= box_seed << 13;
    box_seed ^= box_seed >> 17;
    box_seed ^= box_seed << 5;
    return box_seed;
}
/* The bytes of the shadow (APRON: apron copy) that a fresh W x H texture holding TEXELS
 * builds whole; *SIZE of them. (A read map of a texture drops its shadow for good.) */
static uint8_t *shadow_whole(struct pipe_context *p, uint32_t w, uint32_t h, bool apron,
                             const uint32_t *texels, uint64_t *size)
{
    const struct pipe_box all = {.width = (int)w, .height = (int)h, .depth = 1};
    uint8_t *bytes = NULL;
    struct pipe_resource *whole =
        cpu_make(p->screen, PIPE_FORMAT_B8G8R8A8_UNORM, w, h, 0, PIPE_BIND_SAMPLER_VIEW);
    cpu_write(p, whole, 0, &all, texels);
    (void)shadow_now(whole, apron, &bytes, size);
    p->screen->resource_destroy(p->screen, whole);
    return bytes;
}
/* A W x H BGRA image holding TEXELS, its shadow (APRON: apron copy) built after a change of the
 * texture, so write-back and refreshed by parts (shadow_placement); NULL for a texture that takes
 * none (laid out in EMGD's layouts, or a shape the shadow refuses). */
static struct pipe_resource *built_shadow(struct pipe_context *p, uint32_t w, uint32_t h,
                                          const uint32_t *texels, bool apron)
{
    const struct pipe_box all = {.width = (int)w, .height = (int)h, .depth = 1};
    struct pipe_resource *r =
        cpu_make(p->screen, PIPE_FORMAT_B8G8R8A8_UNORM, w, h, 0, PIPE_BIND_SAMPLER_VIEW);
    uint8_t *bytes = NULL;
    uint64_t size = 0;
    struct poulsback_ws_image *image = NULL;
    cpu_write(p, r, 0, &all, texels);
    const int got = apron ? poulsback_resource_apron_acquire(r, NULL, NULL, &image)
                          : poulsback_resource_pot_acquire(r, NULL, NULL, &image);
    CHECK(!got || got == -EOPNOTSUPP);
    if (got) {
        p->screen->resource_destroy(p->screen, r);
        return NULL;
    }
    CHECK(!poulsback_ws_image_unref(image));
    more_completed += 9; /* so that the apron copy is not one rebuilt again and again */
    cpu_write(p, r, 0, &all, texels);
    (void)shadow_now(r, apron, &bytes, &size);
    more_completed += 9;
    free(bytes);
    return r;
}
/* A write into a POT stride image whose POT shadow alone the open frame samples (a REPEAT
 * lightmap updated by glTexSubImage2D after the frame drew it) gives up the shadow instead of
 * renaming: no storage is made and nothing copied, the write goes into the image in place,
 * the frame's draws keep the old shadow's texels and the next draw takes a new shadow of the
 * new texels. The same write renames when a submitted job samples the image, when the frame
 * also samples the image itself (a CLAMP read), and flushes past the frame's budget. */
static void sampled_shadow_retire(int fd)
{
    enum { SIDE = 64, PW = 16, PH = 4, SHADOW = SIDE * SIDE * 4 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen,
                                           .flush = rename_flush,
                                           .sampler_view_destroy = destroy_sampler_view}};
    struct pipe_context *p = &c.base;
    const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
    const struct pipe_box part = {.x = 8, .y = 16, .width = PW, .height = PH, .depth = 1};
    static uint32_t texels[SIDE * SIDE], patch[PW * PH];
    struct poulsback_fragment_texture first = {0}, second = {0}, clamp = {0};
    struct pipe_sampler_view *view = NULL;
    void *state = NULL;
    multi_memory = memfd_create("poulsback-retire", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        texels[i] = 0x01000000u * (i & 0xffu) + i;
    for (unsigned i = 0; i < PW * PH; i++)
        patch[i] = 0xc0de0000u + i;
    struct pipe_resource *r =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0, PIPE_BIND_SAMPLER_VIEW);
    cpu_write(p, r, 0, &all, texels);
    shadow_bind(&c, r, &view, &state);
    c.frame = true;
    rename_flushes = 0;
    reserved_write_syncs = 0;
    rename_draw(&c, &first);
    struct poulsback_ws_image *canonical = NULL, *now = NULL, *held = c.frame_image[0];
    CHECK(c.frame_texture_count == 1 && !poulsback_resource_image_acquire(r, &canonical) &&
          held != canonical && poulsback_resource_current_image(r, held));
    uint64_t bytes = 0, size = 0;
    uint8_t *old = NULL;
    CHECK(shadow_now(r, false, &old, &bytes) == held);

    /* (1) the frame holds only the shadow: given up, the image written in place */
    const unsigned renamed = rename_counted[POULSBACK_METRICS_RENAMED],
                   retired = rename_counted[POULSBACK_METRICS_SHADOW_RETIRED], bo = multi_next;
    cpu_write(p, r, 0, &part, patch);
    CHECK(!rename_flushes && !reserved_write_syncs && !c.error &&
          !poulsback_resource_domain_error(domain));
    CHECK(rename_counted[POULSBACK_METRICS_RENAMED] == renamed &&
          rename_counted[POULSBACK_METRICS_SHADOW_RETIRED] == retired + 1u && multi_next == bo &&
          c.frame_renamed_bytes == SHADOW);
    CHECK(!poulsback_resource_image_acquire(r, &now) && now == canonical &&
          !poulsback_ws_image_unref(now));
    CHECK(!poulsback_resource_current_image(r, held));
    uint8_t *kept = image_bytes(held, bytes);
    CHECK(!memcmp(old, kept, bytes));
    /* the next draw takes a new shadow (a new BO: the frame still holds the old one) with new
     * words, holding the written texels */
    rename_draw(&c, &second);
    struct poulsback_ws_image *fresh = c.frame_image[1];
    CHECK(c.frame_texture_count == 2 && fresh != held &&
          poulsback_resource_current_image(r, fresh) && multi_next == bo + 1u &&
          memcmp(first.words, second.words, sizeof(first.words)));
    uint8_t *got = NULL;
    CHECK(shadow_now(r, false, &got, &size) == fresh && size == bytes);
    for (unsigned y = 0; y < PH; y++)
        memcpy(&texels[(part.y + y) * SIDE + part.x], &patch[y * PW], PW * 4u);
    uint8_t *want = shadow_whole(p, SIDE, SIDE, false, texels, &size);
    CHECK(size == bytes && !memcmp(got, want, bytes) && memcmp(got, old, bytes));
    free(got);
    free(want);

    /* (2) a submitted job samples the image: the in-place write would wait, so it renames */
    rename_next_frame(&c);
    rename_draw(&c, &second);
    job_hold(canonical, true);
    cpu_write(p, r, 0, &part, patch);
    CHECK(!rename_flushes && rename_counted[POULSBACK_METRICS_RENAMED] == renamed + 1u &&
          rename_counted[POULSBACK_METRICS_SHADOW_RETIRED] == retired + 1u);
    CHECK(!poulsback_resource_image_acquire(r, &now) && now != canonical);
    job_hold(canonical, false);
    CHECK(!poulsback_ws_image_unref(canonical));
    canonical = now;

    /* (3) the frame also holds the image itself (a CLAMP stride read): renamed as before */
    rename_next_frame(&c);
    rename_draw(&c, &second);
    rename_unbind(&c, &view, state);
    state = NULL;
    rename_bind(&c, r, false, &view, &state);
    rename_draw(&c, &clamp);
    CHECK(c.frame_texture_count == 2 &&
          (c.frame_image[0] == canonical) != (c.frame_image[1] == canonical));
    cpu_write(p, r, 0, &part, patch);
    CHECK(!rename_flushes && rename_counted[POULSBACK_METRICS_RENAMED] == renamed + 2u &&
          rename_counted[POULSBACK_METRICS_SHADOW_RETIRED] == retired + 1u);
    CHECK(!poulsback_resource_image_acquire(r, &now) && now != canonical &&
          !poulsback_ws_image_unref(now));
    rename_unbind(&c, &view, state);
    state = NULL;

    /* (4) past the frame's budget neither path is taken: the frame is flushed */
    rename_next_frame(&c);
    shadow_bind(&c, r, &view, &state);
    rename_draw(&c, &second);
    c.frame_renamed_bytes = (UINT64_C(4) << 20) - SHADOW + 1u;
    cpu_write(p, r, 0, &part, patch);
    CHECK(rename_flushes == 1 && rename_counted[POULSBACK_METRICS_RENAMED] == renamed + 2u &&
          rename_counted[POULSBACK_METRICS_SHADOW_RETIRED] == retired + 1u);

    /* (5) the image's fence export fails (even with EOPNOTSUPP): the domain's error, counted
     * as another flush, neither renamed nor given up */
    rename_next_frame(&c);
    rename_draw(&c, &second);
    const unsigned other = rename_counted[POULSBACK_METRICS_RENAME_OTHER];
    sync_export_errno = EOPNOTSUPP;
    cpu_write(p, r, 0, &part, patch);
    CHECK(!sync_export_errno && rename_flushes == 2 &&
          rename_counted[POULSBACK_METRICS_RENAME_OTHER] == other + 1u &&
          rename_counted[POULSBACK_METRICS_RENAMED] == renamed + 2u &&
          rename_counted[POULSBACK_METRICS_SHADOW_RETIRED] == retired + 1u &&
          poulsback_resource_domain_error(domain) == -EOPNOTSUPP);

    free(old);
    free(kept);
    CHECK(!poulsback_ws_image_unref(canonical));
    c.frame = false;
    CHECK(!poulsback_context_textures_release(&c));
    rename_unbind(&c, &view, state);
    screen.resource_destroy(&screen, r);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
    puts("sampled shadow retire: a write into an image whose shadow alone the frame samples "
         "gives the shadow up with no new storage or copy, the frame keeps its texels; a job "
         "sampling the image or a frame holding it renames, a spent budget and a failed fence "
         "export flush");
}

/* Texel (X, Y) of R's canonical stride storage set to VALUE without a map, so no shadow
 * learns of it: what a box refresh must not read. */
static void raw_texel(struct pipe_resource *r, uint32_t x, uint32_t y, uint32_t value)
{
    struct poulsback_ws_image *image = NULL;
    uint32_t stride = 0;
    uint64_t bytes = 0, size = 0;
    void *map = NULL;
    CHECK(!poulsback_resource_image_acquire(r, &image) &&
          !poulsback_resource_layout(r, &stride, &bytes) &&
          !poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_WRITE, &map, &size) &&
          size >= (uint64_t)y * stride + x * 4u + 4u);
    memcpy((uint8_t *)map + (size_t)y * stride + x * 4u, &value, 4u);
    poulsback_ws_image_cpu_end(image);
    CHECK(!poulsback_ws_image_unref(image));
}
/* A write of a box of level 0 refreshes only the shadow's texels it maps to (an apron copy:
 * its whole rows), in place when no job samples the shadow and in a copy of it when one does:
 * after each of random writes the shadow's bytes equal a whole build of the texture's texels,
 * a texel changed outside every write stays as the shadow had it, and the job's shadow keeps
 * its bytes. POT stride images from 1x1 to 2048 texels a side, and apron copies. */
static void shadow_box_refresh(int fd)
{
    static const struct {
        uint32_t w, h;
        bool apron;
    } shapes[] = {{1, 1, false},     {2, 1, false},    {1, 2, false},    {4, 4, false},
                  {8, 2, false},     {16, 16, false},  {64, 32, false},  {128, 128, false},
                  {256, 256, false}, {2048, 1, false}, {1, 2048, false}, {2048, 4, false},
                  {3, 5, true},      {5, 3, true},     {33, 17, true},   {100, 7, true},
                  {296, 194, true},  {2046, 3, true}};
    unsigned boxed = 0, copies = 0, forwarded = 0, laid_out = 0;
    const unsigned copied_before = shadow_copied;
    for (unsigned k = 0; k < ARRAY_SIZE(shapes); k++) {
        const uint32_t w = shapes[k].w, h = shapes[k].h;
        const bool apron = shapes[k].apron;
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        struct poulsback_context c = {.base = {.screen = &screen,
                                               .flush = rename_flush,
                                               .sampler_view_destroy = destroy_sampler_view}};
        struct pipe_context *p = &c.base;
        uint32_t *texels = malloc((size_t)w * h * 4u), *patch = malloc((size_t)w * h * 4u);
        CHECK(texels && patch);
        multi_memory = memfd_create("poulsback-shadow-box", MFD_CLOEXEC);
        CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
        multi_bo = true;
        multi_next = multi_live = 0;
        multi_end = 0;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        poulsback_context_state_init(&c);
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        for (uint32_t i = 0; i < w * h; i++)
            texels[i] = box_rand();
        struct pipe_resource *r = built_shadow(p, w, h, texels, apron);
        uint8_t *bytes = NULL, *want = NULL;
        uint64_t size = 0, want_size = 0;
        laid_out += !r;
        for (unsigned i = 0; r && i < 6; i++) {
            /* an apron rebuilt twice within eight jobs is dropped for good: one write each */
            if (apron && i) {
                screen.resource_destroy(&screen, r);
                r = built_shadow(p, w, h, texels, apron);
            }
            /* random boxes; on even writes of an apron, rows that do not wrap when there are */
            uint32_t bx = box_rand() % w, by = box_rand() % h;
            uint32_t bw = 1 + box_rand() % (w - bx), bh = 1 + box_rand() % (h - by);
            if (apron && !(i & 1u) && h >= 3u) {
                by = 1 + box_rand() % (h - 2u);
                bh = 1 + box_rand() % (h - 1u - by);
            }
            const struct pipe_box box = {
                .x = (int)bx, .y = (int)by, .width = (int)bw, .height = (int)bh, .depth = 1};
            for (uint32_t t = 0; t < bw * bh; t++)
                patch[t] = box_rand();
            const bool busy = i & 1u;
            struct poulsback_ws_image *held = NULL, *now;
            uint8_t *held_bytes = NULL;
            const unsigned copied = shadow_copied;
            const uint64_t copied_bytes = shadow_copied_bytes;
            if (busy) {
                held = shadow_now(r, apron, &held_bytes, &size);
                job_hold(held, true);
            }
            reserved_write_syncs = 0;
            cpu_write(p, r, 0, &box, patch);
            for (uint32_t y = 0; y < bh; y++)
                memcpy(texels + (size_t)(by + y) * w + bx, patch + (size_t)y * bw, bw * 4u);
            now = shadow_now(r, apron, &bytes, &size);
            CHECK(!reserved_write_syncs && !poulsback_resource_domain_error(domain));
            want = shadow_whole(p, w, h, apron, texels, &want_size);
            CHECK(want_size == size && !memcmp(bytes, want, size));
            if (busy) {
                uint8_t *kept = image_bytes(held, size);
                CHECK(now != held && !memcmp(kept, held_bytes, size));
                /* a box refresh copies the held shadow forward once, whole; else a rebuild */
                CHECK(shadow_copied - copied <= 1u && shadow_copied_bytes - copied_bytes <= size &&
                      (shadow_copied == copied) == (shadow_copied_bytes == copied_bytes));
                forwarded += shadow_copied - copied;
                job_hold(held, false);
                free(kept);
                free(held_bytes);
                copies++;
            }
            free(bytes);
            free(want);
        }
        /* a texel changed behind the shadow's back, then a write elsewhere: a refresh of the
         * write's part leaves the shadow's copy of the changed texel as it was */
        const bool apron_rows = apron && h >= 3u, single = !apron && w * h > 1u;
        if (r && (apron_rows || single)) {
            if (apron) {
                screen.resource_destroy(&screen, r);
                r = built_shadow(p, w, h, texels, apron);
            }
            const struct pipe_box one = {
                .x = 0, .y = apron ? 1 : 0, .width = 1, .height = 1, .depth = 1};
            patch[0] = 0x5a5a5a5au;
            texels[(uint32_t)one.y * w] = patch[0];
            raw_texel(r, w - 1u, h - 1u, ~texels[(h - 1u) * w + w - 1u]);
            cpu_write(p, r, 0, &one, patch);
            (void)shadow_now(r, apron, &bytes, &size);
            want = shadow_whole(p, w, h, apron, texels, &want_size);
            CHECK(want_size == size && !memcmp(bytes, want, size));
            free(want);
            /* the storage's texels, which a whole rebuild would read */
            texels[(h - 1u) * w + w - 1u] = ~texels[(h - 1u) * w + w - 1u];
            want = shadow_whole(p, w, h, apron, texels, &want_size);
            CHECK(memcmp(bytes, want, size));
            free(want);
            free(bytes);
            boxed++;
        }
        if (r)
            screen.resource_destroy(&screen, r);
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        multi_bo = false;
        CHECK(!reserved_count && !poulsback_resource_domain_destroy(domain) && !multi_live &&
              !close(multi_memory));
        multi_memory = -1;
        free(texels);
        free(patch);
    }
    /* the non-busy writes copy nothing forward */
    CHECK(forwarded && shadow_copied - copied_before == forwarded);
    printf("shadow box refresh: %u shapes (%u take no shadow), random writes equal a whole "
           "build, %u beside a job's shadow (%u copied forward); %u refreshes leave texels "
           "outside the box\n",
           (unsigned)ARRAY_SIZE(shapes), laid_out, copies, forwarded, boxed);
}

/* The texels of R's POT shadow that a refresh writes after its COUNT boxes were written: every texel
 * of the storage is inverted behind the shadow's back, so each one that is tiled again differs. */
static unsigned texels_tiled(struct pipe_context *p, struct pipe_resource *r,
                             const struct pipe_box *boxes, unsigned count)
{
    const uint32_t w = r->width0, h = r->height0;
    const struct pipe_box all = {.width = (int)w, .height = (int)h, .depth = 1};
    uint8_t *before, *after;
    uint64_t size = 0;
    unsigned tiled = 0;
    uint32_t *texels = (uint32_t *)cpu_read(p, r, 0, &all);
    cpu_write(p, r, 0, &all, texels);
    (void)shadow_now(r, false, &before, &size);
    for (uint32_t i = 0; i < w * h; i++)
        raw_texel(r, i % w, i / w, texels[i] = ~texels[i]);
    for (unsigned i = 0; i < count; i++) {
        uint8_t *part = cpu_read(p, r, 0, &boxes[i]);
        cpu_write(p, r, 0, &boxes[i], part);
        free(part);
    }
    (void)shadow_now(r, false, &after, &size);
    for (uint32_t i = 0; i < w * h; i++)
        tiled += memcmp(before + i * 4u, after + i * 4u, 4u) != 0;
    free(before);
    free(after);
    free(texels);
    return tiled;
}
/* Boxes written between two draws are tiled each by itself: scattered ones cost their own texels, one
 * more than are kept joins where it adds the fewest, and rows that close the gaps between others end as
 * one box, which leaves room for scattered texels. A box after a mark of the whole level loses nothing
 * of it, and an apron copy takes the rows of every box. Whatever is written, the shadow equals a whole
 * build. */
static void shadow_boxes_apart(int fd)
{
    enum { SIDE = 128, KEPT = 8, MANY = 12, TURNS = 20 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen,
                                           .flush = rename_flush,
                                           .sampler_view_destroy = destroy_sampler_view}};
    struct pipe_context *p = &c.base;
    static uint32_t texels[SIDE * SIDE], patch[SIDE * SIDE];
    struct pipe_box boxes[SIDE];
    multi_memory = memfd_create("poulsback-shadow-boxes", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        texels[i] = box_rand();
    struct pipe_resource *r = built_shadow(p, SIDE, SIDE, texels, false);
    CHECK(r);
    const struct pipe_box corner = {.width = 1, .height = 1, .depth = 1};
    uint8_t *got = NULL, *whole;
    uint64_t got_size = 0, whole_size = 0;

    /* the whole level marked after a build, then one texel written: both are in the refresh */
    texels[SIDE * SIDE - 1] = ~texels[SIDE * SIDE - 1];
    raw_texel(r, SIDE - 1, SIDE - 1, texels[SIDE * SIDE - 1]);
    poulsback_resource_shadow_dirty(r, 0, 0);
    texels[0] = ~texels[0];
    cpu_write(p, r, 0, &corner, texels);
    (void)shadow_now(r, false, &got, &got_size);
    whole = shadow_whole(p, SIDE, SIDE, false, texels, &whole_size);
    CHECK(got_size == whole_size && !memcmp(got, whole, got_size));
    free(got);
    free(whole);

    /* an apron copy after two boxes on rows apart, neither at an edge */
    {
        enum { W = 33, H = 17 };
        struct pipe_resource *apron = built_shadow(p, W, H, texels, true);
        CHECK(apron);
        memcpy(patch, texels, W * H * 4u);
        for (unsigned y = 3; y <= 11; y += 8) {
            const struct pipe_box one = {.x = 5, .y = (int)y, .width = 1, .height = 1, .depth = 1};
            patch[y * W + 5u] = ~patch[y * W + 5u];
            cpu_write(p, apron, 0, &one, &patch[y * W + 5u]);
        }
        (void)shadow_now(apron, true, &got, &got_size);
        whole = shadow_whole(p, W, H, true, patch, &whole_size);
        CHECK(got_size == whole_size && !memcmp(got, whole, got_size));
        free(got);
        free(whole);
        screen.resource_destroy(&screen, apron);
    }

    /* a diagonal of 8x2; the ninth is one column away from the fourth */
    for (unsigned i = 0; i < KEPT; i++)
        boxes[i] = (struct pipe_box){
            .x = (int)i * 15, .y = (int)i * 16, .width = 8, .height = 2, .depth = 1};
    boxes[KEPT] =
        (struct pipe_box){.x = 3 * 15 + 9, .y = 3 * 16, .width = 3, .height = 2, .depth = 1};
    CHECK(texels_tiled(p, r, boxes, KEPT) == KEPT * 16u);
    CHECK(texels_tiled(p, r, boxes, KEPT + 1u) == KEPT * 16u + 3u * 2u + 2u);
    /* half of the texture by rows, and by squares; with one box far away beside them */
    for (unsigned i = 0; i < SIDE / 2; i++)
        boxes[i] = (struct pipe_box){.y = (int)i, .width = SIDE, .height = 1, .depth = 1};
    CHECK(texels_tiled(p, r, boxes, SIDE / 2) == SIDE * SIDE / 2);
    boxes[SIDE / 2] =
        (struct pipe_box){.x = SIDE - 1, .y = SIDE - 1, .width = 1, .height = 1, .depth = 1};
    CHECK(texels_tiled(p, r, boxes, SIDE / 2 + 1u) == SIDE * SIDE / 2 + 1u);
    for (unsigned i = 0; i < 32; i++)
        boxes[i] = (struct pipe_box){.x = (int)(i % 8u) * 16,
                                     .y = (int)(i / 8u) * 16,
                                     .width = 16,
                                     .height = 16,
                                     .depth = 1};
    CHECK(texels_tiled(p, r, boxes, 32) == SIDE * SIDE / 2);

    /* eight rows with gaps, the rows between them, and seven texels far from each other */
    for (unsigned i = 0; i < 15; i++)
        boxes[i] = (struct pipe_box){
            .y = (int)(i < 8 ? 2 * i : 2 * i - 15), .width = SIDE, .height = 1, .depth = 1};
    for (unsigned i = 0; i < 7; i++)
        boxes[15 + i] = (struct pipe_box){
            .x = (int)i * 18, .y = 40 + (int)i * 12, .width = 1, .height = 1, .depth = 1};
    CHECK(texels_tiled(p, r, boxes, 22) == 15u * SIDE + 7u);

    const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
    cpu_write(p, r, 0, &all, texels);
    for (unsigned turn = 0; turn < TURNS; turn++) {
        const unsigned count = 1u + box_rand() % MANY, most = turn & 1u ? SIDE : 24u;
        uint8_t *bytes = NULL, *want, *held_bytes = NULL;
        uint64_t size = 0, want_size = 0;
        struct poulsback_ws_image *held = NULL;
        if (turn % 3u == 2u) {
            held = shadow_now(r, false, &held_bytes, &size);
            job_hold(held, true);
        }
        for (unsigned i = 0; i < count; i++) {
            const uint32_t x = box_rand() % SIDE, y = box_rand() % SIDE;
            const uint32_t w = 1u + box_rand() % MIN2(most, SIDE - x),
                           h = 1u + box_rand() % MIN2(most, SIDE - y);
            const struct pipe_box box = {
                .x = (int)x, .y = (int)y, .width = (int)w, .height = (int)h, .depth = 1};
            for (uint32_t t = 0; t < w * h; t++)
                texels[(y + t / w) * SIDE + x + t % w] = patch[t] = box_rand();
            cpu_write(p, r, 0, &box, patch);
        }
        (void)shadow_now(r, false, &bytes, &size);
        want = shadow_whole(p, SIDE, SIDE, false, texels, &want_size);
        CHECK(want_size == size && !memcmp(bytes, want, size));
        if (held) {
            uint8_t *kept = image_bytes(held, size);
            CHECK(!memcmp(kept, held_bytes, size));
            job_hold(held, false);
            free(kept);
            free(held_bytes);
        }
        free(bytes);
        free(want);
    }
    screen.resource_destroy(&screen, r);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    multi_bo = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
    multi_memory = -1;
    puts("shadow boxes: eight scattered boxes tile their own texels, a ninth joins its neighbour, "
         "rows that close gaps are one; a whole mark and an apron's rows keep every texel; random "
         "boxes equal a whole build");
}

/* Shadows that jobs no longer sample are reused: with FLIGHT frames in flight (1 to the engine's
 * frame slots), each sampling the shadow its frame drew, a write and the next draw keep at most
 * FLIGHT + 1 shadows live, and once as many write-back ones exist no write makes a BO. Box writes
 * refresh a copy in a spare; every fourth write covers the texture and rebuilds a spare whole. The
 * drawn shadow always holds the texture's texels, and the resource's end frees every spare. */
static void shadow_spares(int fd)
{
    enum { SIDE = 64, UPDATES = 12 };
    unsigned reused = 0;
    for (unsigned flight = 1; flight <= POULSBACK_ENGINE_FRAME_SLOTS; flight++) {
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        struct poulsback_context c = {.base = {.screen = &screen,
                                               .flush = rename_flush,
                                               .sampler_view_destroy = destroy_sampler_view}};
        struct pipe_context *p = &c.base;
        const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
        static uint32_t texels[SIDE * SIDE], patch[SIDE * SIDE];
        struct poulsback_fragment_texture words = {0};
        struct pipe_sampler_view *view = NULL;
        void *state = NULL;
        multi_memory = memfd_create("poulsback-shadow-spares", MFD_CLOEXEC);
        CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
        multi_bo = true;
        multi_next = multi_live = 0;
        multi_end = 0;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        poulsback_context_state_init(&c);
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        for (unsigned i = 0; i < SIDE * SIDE; i++)
            texels[i] = box_rand();
        struct pipe_resource *r =
            cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0, PIPE_BIND_SAMPLER_VIEW);
        cpu_write(p, r, 0, &all, texels);
        shadow_bind(&c, r, &view, &state);
        c.frame = true;
        rename_draw(&c, &words);
        const unsigned others = multi_live - 1u; /* every BO but the one shadow */
        struct poulsback_ws_image *jobs[UPDATES + 1];
        unsigned queued = 0, retired = 0;
        for (unsigned i = 0; i < UPDATES; i++) {
            struct poulsback_ws_image *drawn = c.frame_image[0];
            job_hold(drawn, true);
            jobs[queued++] = drawn;
            rename_next_frame(&c);
            while (queued - retired > flight)
                job_hold(jobs[retired++], false);
            const bool whole = (i & 3u) == 3u;
            uint32_t bx = whole ? 0 : box_rand() % SIDE, by = whole ? 0 : box_rand() % SIDE;
            uint32_t bw = whole ? SIDE : 1 + box_rand() % (SIDE - bx),
                     bh = whole ? SIDE : 1 + box_rand() % (SIDE - by);
            if (!whole && bw == SIDE && bh == SIDE)
                bw--;
            const struct pipe_box box = {
                .x = (int)bx, .y = (int)by, .width = (int)bw, .height = (int)bh, .depth = 1};
            for (uint32_t t = 0; t < bw * bh; t++) {
                patch[t] = box_rand();
                texels[(by + t / bw) * SIDE + bx + t % bw] = patch[t];
            }
            const unsigned made = multi_next;
            reserved_write_syncs = 0;
            cpu_write(p, r, 0, &box, patch);
            rename_draw(&c, &words);
            struct poulsback_ws_image *now = c.frame_image[0];
            CHECK(now != drawn && !reserved_write_syncs && !c.error &&
                  !poulsback_resource_domain_error(domain));
            CHECK(multi_live - others <= flight + 1u);
            /* the first shadow, write-combined, is no spare */
            if (i > flight) {
                CHECK(multi_next == made);
                reused++;
            }
            uint8_t *bytes = NULL, *want = NULL;
            uint64_t size = 0, want_size = 0;
            CHECK(shadow_now(r, false, &bytes, &size) == now);
            want = shadow_whole(p, SIDE, SIDE, false, texels, &want_size);
            CHECK(want && want_size == size && !memcmp(bytes, want, size));
            free(bytes);
            free(want);
        }
        while (retired < queued)
            job_hold(jobs[retired++], false);
        CHECK(!reserved_count && multi_live - others <= flight + 1u);
        c.frame = false;
        CHECK(!poulsback_context_textures_release(&c));
        rename_unbind(&c, &view, state);
        screen.resource_destroy(&screen, r);
        CHECK(multi_live == others - 1u); /* the texture's own storage and every shadow are gone */
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        multi_bo = false;
        CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !close(multi_memory));
        multi_memory = -1;
    }
    printf("shadow spares: %u writes with 1-%u frames in flight keep at most frames + 1 shadows; "
           "%u of them made no BO\n",
           (unsigned)UPDATES * POULSBACK_ENGINE_FRAME_SLOTS, POULSBACK_ENGINE_FRAME_SLOTS, reused);
}

/* Prepares and draws VERTICES, as the contexts do. */
static int engine_draw(struct poulsback_ws_render *render, const poulsback_frame_shape *shape,
                       const struct poulsback_frame_vertices *vertices)
{
    const struct poulsback_frame_prepare item = {.shape = shape,
                                                 .vertex_bytes = vertices->count * 16u};
    const struct poulsback_frame_space space = {.items = &item, .item_count = 1, .objects = 1};
    const int ret = poulsback_ws_render_prepare(render, &space, &item, 1);
    return ret ? ret : poulsback_ws_render_draw(render, shape, vertices);
}
/* All submissions terminate in drmIoctl above; even the unknown-publication case owns only
 * fake BOs. Its child exits retaining them, so the parent never releases a held owner. */
static void engine_callbacks(int fd, bool unknown)
{
    /* static: what the child retains stays in sight of a leak checker */
    static struct poulsback_ws *ws;
    static struct poulsback_ws_render *render;
    struct poulsback_ws_image *image = NULL, *alias = NULL;
    const struct poulsback_ws_layout layout = {64, 64, 256, POULSBACK_IMAGE_FORMAT_ARGB8888, 0, 0};
    const struct poulsback_engine_copy copy = {
        .x = 3, .y = 4, .width = 7, .height = 8, .src_x = 1, .src_y = 2};
    struct pipe_fence_handle *fence = NULL;
    enum poulsback_publication publication;
    expected_bytes = 16384;
    CHECK(!poulsback_ws_create(fd, &ws));
    CHECK(!poulsback_ws_image_create(ws, &layout, POULSBACK_WS_PLACEMENT_WB, &image));
    CHECK(!poulsback_ws_image_import(ws, fd, &layout, &alias) && alias == image);
    CHECK(!poulsback_ws_image_unref(alias) && live_bytes == 16384);
    depth_sampling = engine_alloc = frame_addresses = true;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_ws_render_create(ws, NULL, NULL, &render));
    copy_error = ENOSPC;
    const unsigned before = copy_calls;
    CHECK(poulsback_ws_render_copy(render, image, image, &copy, &fence, &publication) == -ENOSPC);
    CHECK(publication == POULSBACK_PUBLICATION_NOT && !fence && copy_calls == before + 1 &&
          !poulsback_ws_render_error(render) && !poulsback_ws_render_reap(render));
    copy_error = unknown ? EFAULT : 0;
    CHECK(poulsback_ws_render_copy(render, image, image, &copy, &fence, &publication) ==
          (unknown ? -EFAULT : 0));
    CHECK(copy_calls == before + 2);
    if (unknown) {
        CHECK(publication == POULSBACK_PUBLICATION_MAY && !fence);
        CHECK(poulsback_ws_render_error(render) == -EFAULT &&
              poulsback_ws_render_reap(render) == -EFAULT &&
              poulsback_ws_render_destroy(render) == -EFAULT);
        CHECK(poulsback_ws_render_copy(render, image, image, &copy, &fence, &publication) ==
              -EFAULT);
        CHECK(copy_calls == before + 2 && publication == POULSBACK_PUBLICATION_NOT && !fence &&
              poulsback_ws_destroy(ws) == -EBUSY && live_bytes == 16384 && engine_live);
        return;
    }
    CHECK(publication == POULSBACK_PUBLICATION_CONFIRMED && fence);
    int completion;
    CHECK(!poulsback_fence_completion(fence, &completion) && completion == 1);
    poulsback_fence_reference(&fence, NULL);
    CHECK(!poulsback_ws_render_reap(render));
    poulsback_frame_shape shape = {0};
    struct poulsback_frame_vertices vertices = {0};
    CHECK(poulsback_ws_render_draw(render, &shape, &vertices) == -EINVAL &&
          !poulsback_ws_render_draws(render));
    /* Preparation must allocate the no-depth scratch before it discovers the invalid item plan. */
    shape.no_depth = true;
    shape.scene.foreground.width = 64;
    shape.scene.foreground.height = 64;
    const struct poulsback_frame_prepare item = {.shape = &shape};
    const struct poulsback_frame_space space = {0};
    scratch_check = true;
    CHECK(poulsback_ws_render_prepare(render, &space, &item, 1) == -EINVAL && scratch_allocs == 1);
    CHECK(poulsback_ws_render_prepare(render, &space, &item, 1) == -EINVAL && scratch_allocs == 1);
    scratch_check = false;
    CHECK(!poulsback_ws_render_error(render) && !poulsback_ws_render_draws(render));
    static const uint32_t colour[] = {0x3f800000u, 0, 0, 0x3f800000u};
    static const uint32_t triangle[][4] = {{0x41000000u, 0x41000000u, 0, 0x3f800000u},
                                           {0x42000000u, 0x41000000u, 0, 0x3f800000u},
                                           {0x41000000u, 0x42000000u, 0, 0x3f800000u}};
    struct sgx535_window_mesh_request *mesh = &shape.scene.foreground;
    mesh->width = 64;
    mesh->version = SGX535_WINDOW_MESH_CLIP_VERSION;
    mesh->profile = SGX535_WINDOW_MESH_PROFILE;
    mesh->core_id = SGX535_ENGINE121_CORE_ID;
    mesh->revision = SGX535_ENGINE121_REVISION;
    mesh->order = SGX535_WINDOW_MESH_DEINDEXED;
    mesh->interpolation = SGX535_WINDOW_MESH_NO_INPUT;
    mesh->uniforms = colour;
    mesh->uniform_word_count = 4;
    shape.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    shape.format = SGX535_DEPTH_D24S8;
    shape.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    shape.scene.packed_background_argb = 0xff102030u;
    vertices = (struct poulsback_frame_vertices){.count = 3, .clip = triangle[0]};
    CHECK(!engine_draw(render, &shape, &vertices) && poulsback_ws_render_draws(render) == 1);
    vertices.count = 2;
    CHECK(poulsback_ws_render_draw(render, &shape, &vertices) == -EINVAL &&
          poulsback_ws_render_draws(render) == 1);
    poulsback_ws_render_discard(render);
    CHECK(!poulsback_ws_render_draws(render));
    vertices.count = 3;
    const struct poulsback_ws_target place = {0};
    /* jobs that keep running: each frame after the first finds the ring's oldest job running and
     * gets a new frame slot (a syncobj each), without a wait; the next frame, with every slot made,
     * waits for the first job */
    const unsigned syncobjs = sync_objects;
    slot_busy = true;
    for (unsigned i = 0; i < POULSBACK_ENGINE_FRAME_SLOTS; i++) {
        uint64_t job_id;
        bool rejected;
        CHECK(!engine_draw(render, &shape, &vertices));
        CHECK(!poulsback_ws_render_submit_engine(render, image, &place, NULL, false, &fence,
                                                 &job_id, &publication, &rejected));
        CHECK(fence && job_id && !rejected && publication == POULSBACK_PUBLICATION_CONFIRMED);
        poulsback_fence_reference(&fence, NULL);
    }
    CHECK(frame_submits == POULSBACK_ENGINE_FRAME_SLOTS && !slot_waits &&
          sync_objects == syncobjs + POULSBACK_ENGINE_FRAME_SLOTS - 1u);
    slot_busy = false;
    slot_pending = true;
    CHECK(!engine_draw(render, &shape, &vertices) && slot_waits == 1 && !slot_pending &&
          poulsback_ws_render_draws(render) == 1);
    poulsback_ws_render_discard(render);
    CHECK(!poulsback_ws_render_reap(render));
    CHECK(!poulsback_ws_render_destroy(render) && !engine_live && !indices_live && !context_live);
    depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!poulsback_ws_image_unref(image) && !live_bytes && !poulsback_ws_destroy(ws));
}

/* Packed-depth chains use image ownership, map every level in Gallium's native
 * bytes, and supply rebased nearest descriptors without admitting a depth target. */
static unsigned stencil_map_attempts;
static void *(*stencil_original_map)(struct pipe_context *, struct pipe_resource *, unsigned,
                                     unsigned, const struct pipe_box *, struct pipe_transfer **);
static void *stencil_fail_once(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                               unsigned usage, const struct pipe_box *box, struct pipe_transfer **t)
{
    if (!stencil_map_attempts++)
        return NULL;
    return stencil_original_map(p, r, level, usage, box, t);
}

/* Original getteximage-depth allocation and per-level packed map contract. */
static void packed_depth_stencil_gettex(int fd)
{
    multi_memory = memfd_create("poulsback-z24s8-mips", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_end = 0;
    for (unsigned target = 0; target < 2; target++) {
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain;
        struct poulsback_context c = {.base = {.screen = &screen}};
        struct pipe_context *p = &c.base;
        const struct pipe_resource desc = {.target = target ? PIPE_TEXTURE_2D : PIPE_TEXTURE_1D,
                                           .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                           .width0 = 32,
                                           .height0 = target ? 32 : 1,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .last_level = 5,
                                           .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_DEPTH_STENCIL,
                                           .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY};
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        poulsback_resource_context_init(p);
        poulsback_context_state_init(&c);
        struct pipe_resource *r = screen.resource_create(&screen, &desc);
        CHECK(r);
        for (unsigned level = 0; level <= 5; level++) {
            const unsigned width = 32u >> level, height = target ? width : 1u;
            const struct pipe_box box = {.width = (int)width, .height = (int)height, .depth = 1};
            uint32_t values[32u * 32u];
            for (unsigned i = 0; i < width * height; i++)
                values[i] = ((i * 17u + level) << 24) | ((i * 0x10203u + level) & 0xffffffu);
            cpu_write(p, r, level, &box, values);
            uint8_t *got = cpu_read(p, r, level, &box);
            CHECK(!memcmp(got, values, (size_t)width * height * sizeof(*values)));
            free(got);
        }
        const struct pipe_box box = {.width = 1, .height = 1, .depth = 1};
        const uint32_t source = 0xab012345u, destination = 0x11765432u;
        const uint32_t expected = 0xab765432u;
        cpu_write(p, r, 1, &box, &source);
        cpu_write(p, r, 2, &box, &destination);
        const struct pipe_blit_info blit = {
            .src = {.resource = r, .format = r->format, .level = 1, .box = box},
            .dst = {.resource = r, .format = r->format, .level = 2, .box = box},
            .mask = PIPE_MASK_S,
            .filter = PIPE_TEX_FILTER_NEAREST};
        p->blit(p, &blit);
        CHECK(!c.error);
        uint8_t *copied = cpu_read(p, r, 2, &box);
        CHECK(!memcmp(copied, &expected, sizeof(expected)));
        free(copied);
        screen.resource_destroy(&screen, r);
        struct pipe_resource single = desc;
        single.last_level = 0;
        struct pipe_resource *native = screen.resource_create(&screen, &single);
        CHECK(native);
        const struct pipe_blit_info failed = {
            .src = {.resource = native, .format = native->format, .box = box},
            .dst = {.resource = native, .format = native->format, .box = box},
            .mask = PIPE_MASK_S,
            .filter = PIPE_TEX_FILTER_NEAREST};
        stencil_map_attempts = 0;
        stencil_original_map = p->texture_map;
        p->texture_map = stencil_fail_once;
        p->blit(p, &failed);
        p->texture_map = stencil_original_map;
        CHECK(stencil_map_attempts == 1);
        screen.resource_destroy(&screen, native);
        CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live);
    }
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    puts("packed depth-stencil chains: 1D/2D per-level depth and stencil maps");
}

static void packed_depth_chains(int fd, unsigned format, bool oned)
{
    static const unsigned shapes[][3] = {{2, 2, 1}, {33, 17, 5}, {1, 32, 5}, {2048, 2048, 11}};
    multi_memory = memfd_create("poulsback-packed-depth", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = 0;
    multi_end = 0;
    for (unsigned shape = 0; shape < ARRAY_SIZE(shapes); shape++) {
        if (oned && shapes[shape][0] == 1)
            continue;
        struct pipe_screen screen = {.caps.max_texture_lod_bias = 15};
        struct poulsback_resource_domain *domain;
        struct poulsback_context c = {
            .base = {.screen = &screen, .sampler_view_destroy = destroy_sampler_view}};
        const struct pipe_resource description = {
            .target = oned ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D,
            .format = format == 1   ? PIPE_FORMAT_Z16_UNORM
                      : format == 2 ? PIPE_FORMAT_Z24_UNORM_S8_UINT
                                    : PIPE_FORMAT_Z24X8_UNORM,
            .width0 = shapes[shape][0],
            .height0 = oned ? 1 : shapes[shape][1],
            .depth0 = 1,
            .array_size = 1,
            .last_level = shapes[shape][2],
            .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_DEPTH_STENCIL};
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        poulsback_resource_context_init(&c.base);
        struct pipe_resource *r = screen.resource_create(&screen, &description);
        struct sgx535_texture_layout layout;
        struct poulsback_depth_capture_description depth;
        CHECK(r && !poulsback_resource_texture(r, &layout));
        CHECK(poulsback_resource_depth_capture_description(r, &depth) == -EINVAL);
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        for (unsigned level = 0; level <= r->last_level; level++) {
            const struct pipe_box box = {.width = 1, .height = 1, .depth = 1};
            const uint32_t value = 0xa5000000u | (level + 1u) * 0x10203u;
            const uint16_t value16 = (uint16_t)(level * 3001u + 17u);
            cpu_write(&c.base, r, level, &box, format == 1 ? (const void *)&value16 : &value);
            uint8_t *got = cpu_read(&c.base, r, level, &box);
            CHECK(!memcmp(got, format == 1 ? (const void *)&value16 : &value,
                          format == 1 ? sizeof(value16) : sizeof(value)));
            free(got);
        }
        if (format == 1 && shape == 1) {
            const struct pipe_box box = {.x = 7, .y = 5, .width = 3, .height = 2, .depth = 1};
            const uint16_t values[] = {0, 1, 257, 32768, 65534, 65535};
            cpu_write(&c.base, r, 0, &box, values);
            uint8_t *got = cpu_read(&c.base, r, 0, &box);
            CHECK(!memcmp(got, values, sizeof(values)));
            free(got);
        }
        if (format == 1 && !shape) {
            const struct pipe_box all = {.width = 2, .height = 2, .depth = 1};
            const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
            const uint16_t values[] = {0, 1, 65534, 65535};
            const uint16_t expected = 32768;
            cpu_write(&c.base, r, 0, &all, values);
            CHECK(poulsback_resource_generate_mipmap(&c.base, r, r->format, 0, 1, 0, 0));
            uint8_t *got = cpu_read(&c.base, r, 1, &one);
            CHECK(!memcmp(got, &expected, sizeof(expected)));
            free(got);
        }
        if (!shape && !format) {
            const uint32_t source[4] = {0xa50000ffu, 0x5a000101u, 0x4200ffffu, 0x99010001u};
            const struct pipe_box all = {.width = 2, .height = 2, .depth = 1},
                                  one = {.width = 1, .height = 1, .depth = 1};
            cpu_write(&c.base, r, 0, &all, source);
            CHECK(poulsback_resource_generate_mipmap(&c.base, r, r->format, 0, 1, 0, 0));
            uint8_t *got = cpu_read(&c.base, r, 1, &one), *kept = cpu_read(&c.base, r, 0, &all);
            CHECK(got[0] == 0x80 && got[1] == 0x80 && got[2] == 0 && got[3] == 0);
            CHECK(!memcmp(kept, source, sizeof(source)));
            free(got);
            free(kept);
        }
        if (!oned && !shape && format == 2) {
            const uint32_t source[4] = {0x110000ffu, 0x22000101u, 0x3300ffffu, 0x44010001u};
            const uint32_t destination = 0xa5000000u;
            const uint32_t expected = 0xa5008080u;
            const struct pipe_box all = {.width = 2, .height = 2, .depth = 1};
            const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
            cpu_write(&c.base, r, 0, &all, source);
            cpu_write(&c.base, r, 1, &one, &destination);
            CHECK(poulsback_resource_generate_mipmap(&c.base, r, r->format, 0, 1, 0, 0));
            uint8_t *got = cpu_read(&c.base, r, 1, &one);
            CHECK(!memcmp(got, &expected, sizeof(expected)));
            free(got);
        }
        for (unsigned first = 0; first <= r->last_level; first++)
            for (unsigned one = 0; one < 2; one++) {
                const struct pipe_sampler_view desc = {
                    .target = r->target,
                    .format = r->format,
                    .u.tex = {.first_level = first, .last_level = one ? first : r->last_level},
                    .swizzle_r = PIPE_SWIZZLE_X,
                    .swizzle_g = PIPE_SWIZZLE_X,
                    .swizzle_b = PIPE_SWIZZLE_X,
                    .swizzle_a = PIPE_SWIZZLE_1};
                struct pipe_sampler_view *view = NULL;
                CHECK(!poulsback_sampler_view_create(c.samplers, r, &desc, &view));
                CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0,
                                                    &view));
                for (unsigned mip = 0; mip < 3; mip++) {
                    const struct pipe_sampler_state sampler = {
                        .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                        .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                        .min_mip_filter = mip,
                        .lod_bias = first == 0 && one ? 20.0f : .375f,
                        .min_lod = -1.25f, /* leaves both filters */
                        .max_lod = 2.75f};
                    void *state = NULL;
                    const char *why = NULL;
                    struct poulsback_texture_capture cap = {0};
                    struct poulsback_fragment_texture t = {0};
                    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         &state));
                    poulsback_context_texture_units_release(&c);
                    const unsigned refs = r->reference.count;
                    CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &t,
                                                              &why, &cap));
                    /* the capture holds R; no unit keeps a depth read (its refusal follows the
                     * frame's depth target and copy, which no cache key holds) */
                    CHECK(cap.count == 1 && cap.image[0] && !cap.depth[0] &&
                          r->reference.count == refs + 1);
                    CHECK(t.form.depth_levels == (one ? 1u : r->last_level - first + 1u));
                    CHECK(t.form.linear && t.form.depth_min_linear && !t.form.depth_mag_linear);
                    CHECK(t.form.depth_mip == (mip == PIPE_TEX_MIPFILTER_NONE      ? 0u
                                               : mip == PIPE_TEX_MIPFILTER_NEAREST ? 1u
                                                                                   : 2u));
                    const float lod[4] = {sampler.lod_bias, -1.25f, 2.75f, 15.0f};
                    CHECK(!memcmp(t.lod, lod, sizeof(lod)));
                    for (unsigned k = 0; k < t.form.depth_levels; k++) {
                        const unsigned level = k + first;
                        const float size[2] = {(float)MAX2(r->width0 >> level, 1u),
                                               (float)MAX2(r->height0 >> level, 1u)};
                        const struct sgx535_texture_view v = {level, level, 0};
                        const struct sgx535_texture_sampler nearest = {
                            .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE,
                                     SGX535_WRAP_CLAMP_TO_EDGE}};
                        uint32_t words[3];
                        const uint32_t va = GPU_VA + 0x400000u * multi_next;
                        CHECK(sgx535_texture_words(&layout, &nearest, &v, va, words) ==
                              SGX535_TEXTURE_OK);
                        CHECK(!memcmp(t.level_words[k][0], words, sizeof(words)) &&
                              !memcmp(t.level_size[k], size, sizeof(size)));
                    }
                    CHECK(t.width == MAX2(r->width0 >> first, 1u) &&
                          t.height == MAX2(r->height0 >> first, 1u));
                    CHECK(!poulsback_context_texture_capture_release(&cap) &&
                          r->reference.count == refs);
                    /* bound as the frame's depth target after a capture: refused, not reused */
                    struct poulsback_fragment_texture cached = {0};
                    c.fb.zsbuf.texture = r;
                    CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                             &cached, &why, &cap) == -EOPNOTSUPP &&
                          !cap.count);
                    c.fb.zsbuf.texture = NULL;
                    CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                              &cached, &why, &cap));
                    CHECK(!memcmp(&cached, &t, sizeof(t)) && r->reference.count == refs + 1);
                    CHECK(!poulsback_context_texture_capture_release(&cap) &&
                          r->reference.count == refs);
                    if (!shape && !first && !one && !mip) {
                        struct pipe_context writer = {.screen = &screen};
                        struct poulsback_ws_image *blocked = NULL;
                        CHECK(!poulsback_resource_stage_begin(r, &writer));
                        CHECK(poulsback_resource_image_acquire(r, &blocked) == -EBUSY && !blocked);
                        CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                 &cached, &why, &cap) == -EBUSY);
                        CHECK(!cap.count);
                        poulsback_context_texture_units_release(&c);
                        CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                 &cached, &why, &cap) == -EBUSY);
                        CHECK(!cap.count);
                        const pid_t held = fork();
                        CHECK(held >= 0);
                        if (!held) {
                            CHECK(!poulsback_resource_stage_end(r, &writer, true));
                            CHECK(poulsback_resource_image_acquire(r, &blocked) == -EIO);
                            CHECK(poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                     &cached, &why, &cap) == -EIO);
                            _exit(0);
                        }
                        int held_status;
                        CHECK(waitpid(held, &held_status, 0) == held && WIFEXITED(held_status) &&
                              !WEXITSTATUS(held_status));
                        CHECK(!poulsback_resource_stage_end(r, &writer, false));
                        CHECK(!poulsback_resource_stage_begin(r, &c.base));
                        c.depth_mip.canonical = r;
                        c.depth_mip.active = true;
                        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0,
                                                                  &cached, &why, &cap));
                        CHECK(!c.depth_mip.active &&
                              !poulsback_context_texture_capture_release(&cap));
                        c.depth_mip.canonical = NULL;
                    }
                    poulsback_context_texture_units_release(&c);
                    CHECK(r->reference.count == refs);
                    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1,
                                                         NULL));
                    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                }
                /* the wraps with a border, compared per tap or not (fs_emit.c
                 * chain_levels_texture); GL_CLAMP is the edge's under NEAREST filters */
                static const unsigned chain_wraps[] = {PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                       PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                                       PIPE_TEX_WRAP_CLAMP};
                for (unsigned mip = 0; !one && mip < 3; mip++)
                    for (unsigned filtered = 0; filtered < 4; filtered++)
                        for (unsigned w = 0; w < 6; w++) {
                            const unsigned wrap = w % 3u, compared = w < 3u;
                            const struct pipe_sampler_state sampler = {
                                .wrap_s = chain_wraps[wrap],
                                .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                .min_img_filter = filtered & 1u ? PIPE_TEX_FILTER_LINEAR
                                                                : PIPE_TEX_FILTER_NEAREST,
                                .mag_img_filter = filtered & 2u ? PIPE_TEX_FILTER_LINEAR
                                                                : PIPE_TEX_FILTER_NEAREST,
                                .min_mip_filter = mip,
                                .compare_mode = compared ? PIPE_TEX_COMPARE_R_TO_TEXTURE
                                                         : PIPE_TEX_COMPARE_NONE,
                                .compare_func = PIPE_FUNC_LEQUAL,
                                .max_lod = 15.0f};
                            if (!wrap && !compared)
                                continue; /* no compare form to check */
                            void *state = NULL;
                            const char *why = NULL;
                            struct poulsback_texture_capture cap = {0};
                            struct poulsback_fragment_texture t = {0};
                            CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
                            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT,
                                                                 0, 1, &state));
                            poulsback_context_texture_units_release(&c);
                            const unsigned refs = r->reference.count;
                            const int rc = poulsback_context_textures_capture(
                                &c, MESA_SHADER_FRAGMENT, 1, 0, &t, &why, &cap);
                            CHECK(!rc && cap.count == 1 && t.form.linear &&
                                  t.form.compare == (compared ? PIPE_FUNC_LEQUAL + 1u : 0u) &&
                                  t.form.depth_min_linear == (filtered & 1u) &&
                                  t.form.depth_mag_linear == (filtered >> 1) &&
                                  t.form.depth_mip == (mip == PIPE_TEX_MIPFILTER_LINEAR    ? 2u
                                                       : mip == PIPE_TEX_MIPFILTER_NEAREST ? 1u
                                                                                           : 0u) &&
                                  t.form.wrap[0] == (wrap == 1u ? SGX535_FS_WRAP_BORDER
                                                     : wrap == 2u && filtered
                                                         ? SGX535_FS_WRAP_CLAMP
                                                         : SGX535_FS_WRAP_HW) &&
                                  t.form.depth_levels == r->last_level - first + 1u);
                            CHECK(!poulsback_context_texture_capture_release(&cap) &&
                                  r->reference.count == refs);
                            poulsback_context_texture_units_release(&c);
                            CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT,
                                                                 0, 1, NULL));
                            CHECK(!poulsback_sampler_state_delete(c.samplers, state));
                        }
                CHECK(
                    !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
                pipe_sampler_view_reference(&view, NULL);
            }
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        screen.resource_destroy(&screen, r);
        CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live);
    }
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    puts("packed depth chains: maps, D24 mips, rebased descriptors and image ownership passed");
}

/* The private 2D copy keeps byte-storage metadata and the exact mip span. */
static void bounded_copy_views(int fd)
{
    struct poulsback_ws *ws = NULL;
    struct poulsback_ws_render *render = NULL;
    struct poulsback_ws_image *dst = NULL, *src = NULL;
    const struct poulsback_ws_layout layout = {1, 1, 128, POULSBACK_IMAGE_FORMAT_ARGB8888, 0, 0};
    const struct poulsback_ws_copy_view to = {
        .offset = 8, .stride = 128, .width = 1, .height = 1, .span = 4};
    const struct poulsback_ws_copy_view from = {
        .stride = 128, .width = 1, .height = 1, .span = 128};
    struct poulsback_ws_copy_view bad;
    struct poulsback_ws_storage_info dst_storage, src_storage;
    struct pipe_fence_handle *fence = NULL;
    enum poulsback_publication publication;
    multi_memory = memfd_create("poulsback-slice-copy", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_ws_create(fd, &ws));
    CHECK(!poulsback_ws_image_create_storage(ws, 128, POULSBACK_WS_PLACEMENT_WB, &dst));
    CHECK(!poulsback_ws_image_create(ws, &layout, POULSBACK_WS_PLACEMENT_WB, &src));
    CHECK(!poulsback_ws_image_storage_info(dst, &dst_storage));
    CHECK(!poulsback_ws_image_storage_info(src, &src_storage));
    copy_view_dst = dst_storage.handle;
    copy_view_src = src_storage.handle;
    copy_view_check = true;
    depth_sampling = engine_alloc = frame_addresses = true;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_ws_render_create(ws, NULL, NULL, &render));
    const unsigned before = copy_calls;
    bad = to;
    bad.span = 3;
    CHECK(poulsback_ws_render_copy_views(render, dst, &bad, src, &from, &fence, &publication) ==
          -EINVAL);
    bad = to;
    bad.offset = 4;
    CHECK(poulsback_ws_render_copy_views(render, dst, &bad, src, &from, &fence, &publication) ==
          -EINVAL);
    bad = to;
    bad.offset = (uint32_t)dst_storage.bytes;
    CHECK(poulsback_ws_render_copy_views(render, dst, &bad, src, &from, &fence, &publication) ==
          -EINVAL);
    CHECK(copy_calls == before && !fence && publication == POULSBACK_PUBLICATION_NOT);
    copy_error = ENOSPC;
    CHECK(poulsback_ws_render_copy_views(render, dst, &to, src, &from, &fence, &publication) ==
          -ENOSPC);
    CHECK(copy_calls == before + 1 && !fence && publication == POULSBACK_PUBLICATION_NOT);
    CHECK(!poulsback_ws_render_error(render) && !poulsback_ws_render_reap(render));
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        copy_error = EFAULT;
        CHECK(poulsback_ws_render_copy_views(render, dst, &to, src, &from, &fence, &publication) ==
              -EFAULT);
        CHECK(publication == POULSBACK_PUBLICATION_MAY && !fence);
        CHECK(poulsback_ws_render_error(render) == -EFAULT &&
              poulsback_ws_render_destroy(render) == -EFAULT && poulsback_ws_destroy(ws) == -EBUSY);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    copy_error = 0;
    CHECK(!poulsback_ws_render_copy_views(render, dst, &to, src, &from, &fence, &publication));
    CHECK(copy_calls == before + 2 && fence && publication == POULSBACK_PUBLICATION_CONFIRMED);
    poulsback_fence_reference(&fence, NULL);
    CHECK(!poulsback_ws_render_reap(render));
    CHECK(!poulsback_ws_render_destroy(render));
    CHECK(!poulsback_ws_image_unref(src) && !poulsback_ws_image_unref(dst));
    CHECK(!poulsback_ws_destroy(ws) && !multi_live && !engine_live && !indices_live);
    copy_view_check = depth_sampling = engine_alloc = frame_addresses = multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    puts("bounded 2D copy views: exact span, fake confirmed/NOT/MAY publication and retention");
}

static void pipeline_fence_reference(struct pipe_screen *screen, struct pipe_fence_handle **dst,
                                     struct pipe_fence_handle *src)
{
    (void)screen;
    poulsback_fence_reference(dst, src);
}
static unsigned pipeline_finishes;
static bool pipeline_fence_finish(struct pipe_screen *screen, struct pipe_context *context,
                                  struct pipe_fence_handle *fence, uint64_t timeout)
{
    int status = 0;
    pipeline_finishes++;
    (void)screen;
    (void)context;
    CHECK(timeout == OS_TIMEOUT_INFINITE);
    if (pipeline_alloc_retire)
        pipeline_alloc_fail = -1;
    if (jobs_run) /* the wait */
        jobs_finish();
    job_pending_count = 0;
    job_pending_syncobj = 0;
    const bool done = !poulsback_fence_completion(fence, &status) && status == 1;
    query_errno = wait_query_errno;
    wait_query_errno = 0;
    return done;
}
/* The flush of a context with no frame of its own (it only maps) */
static void foreign_flush(struct pipe_context *p, struct pipe_fence_handle **fence, unsigned flags)
{
    (void)p, (void)flags;
    if (fence)
        *fence = NULL;
}
static void pipeline_flush(struct pipe_context *p, struct pipe_fence_handle **fence, unsigned flags)
{
    (void)flags;
    struct poulsback_context *c = ctx(p);
    int e = poulsback_context_flush_frame(c);
    if (e && !poulsback_context_capacity(e))
        c->error = e;
    if (fence)
        poulsback_fence_reference(fence, c->last_fence);
}
static void pipeline_roles(struct poulsback_context *c)
{
    struct poulsback_ws_image *image = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_image_acquire(c->scene_target, &image));
    CHECK(!poulsback_ws_image_gpu(image, &pipeline_staging, &address));
    CHECK(!poulsback_ws_image_unref(image));
    pipeline_scratch = MULTI_HANDLE + multi_next - 1u;
}

/* Mixed framebuffers over laid-out colour (the context's binding, placement, copy and load
 * words): a twiddled level renders the area at its own size, a level without PBE words draws
 * through a stride image of the level's size, a volume slice into the framebuffer's staging; a
 * laid-out level of another size without a depth attachment is no mixed framebuffer. */
static void mixed_laid_out(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen, .flush = pipeline_flush},
                                  .sample_mask = UINT_MAX};
    multi_memory = memfd_create("poulsback-mixed-laid-out", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    poulsback_context_state_init(&c);
    poulsback_context_frame_init(&c);
    const unsigned colour_bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
                   depth_bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *square = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 128, 128, 7,
                                            colour_bind),
                         *wide = cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 200, 77, 0,
                                          depth_bind),
                         *small = cpu_make(&screen, PIPE_FORMAT_Z16_UNORM, 50, 38, 0, depth_bind),
                         *tall = cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 128, 77, 0, depth_bind),
                         *flat =
                             cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 128, 64, 6, colour_bind);
    /* level, depth, area; mixed form; twiddled level size */
    const struct {
        unsigned level;
        struct pipe_resource *depth;
        unsigned width, height;
        enum poulsback_mixed_framebuffer mixed;
    } twiddled[] = {
        {0, wide, 128, 77, POULSBACK_MIXED_AXES},   {0, small, 50, 38, POULSBACK_MIXED_AXES},
        {0, tall, 128, 77, POULSBACK_MIXED_HEIGHT}, {1, small, 50, 38, POULSBACK_MIXED_AXES},
        {1, wide, 64, 64, POULSBACK_MIXED_AXES},
    };
    for (unsigned i = 0; i < sizeof(twiddled) / sizeof(twiddled[0]); i++) {
        const unsigned level = twiddled[i].level, side = 128u >> level;
        const struct pipe_framebuffer_state fb = {
            .width = twiddled[i].width,
            .height = twiddled[i].height,
            .nr_cbufs = 1,
            .cbufs = {{.texture = square, .format = square->format, .level = level}},
            .zsbuf = {.texture = twiddled[i].depth, .format = twiddled[i].depth->format}};
        struct pipe_framebuffer_state bound = {0};
        CHECK(poulsback_surface_mixed(&fb) == twiddled[i].mixed);
        CHECK(!poulsback_surface_framebuffer_set(&screen, &bound, &fb));
        util_unreference_framebuffer_state(&bound);
        c.base.set_framebuffer_state(&c.base, &fb);
        struct poulsback_ws_target place;
        CHECK(!c.error && c.fb.width == fb.width && c.fb.cbufs[0].texture == square &&
              !poulsback_context_copied_target(&c, &c.fb));
        CHECK(!poulsback_context_target_place(&c, &place) && place.twiddled && place.mixed &&
              place.level_width == side && place.level_height == side &&
              place.mixed_pitch == (twiddled[i].mixed == POULSBACK_MIXED_AXES));
        /* the load draw reads the level's twiddled words (log2 sizes) at its size (load_prepare
         * scales fb / level) */
        struct poulsback_texture_capture capture = {0};
        struct poulsback_fragment_texture texture;
        const char *refusal = NULL;
        CHECK(!poulsback_context_target_texture_capture(&c, &texture, &refusal, &capture) &&
              texture.width == side && texture.height == side &&
              (texture.words[1] >> 16 & 15u) == (unsigned)__builtin_ctz(side) &&
              (texture.words[1] & 15u) == (unsigned)__builtin_ctz(side));
        CHECK(!poulsback_context_texture_capture_release(&capture));
        /* and that load draw's plan is the same over a stack that holds zeros or anything else */
        struct poulsback_load_plan plan[2];
        for (unsigned k = 0; k < 2; k++) {
            struct poulsback_load_plan *p = &plan[k];
            memset(p, k ? 0xa5 : 0, sizeof(*p));
            c.frame_cleared = false, c.color_load = true;
            CHECK(!poulsback_context_load_prepare(&c, &capture, false, p));
            CHECK(!poulsback_context_texture_capture_release(&capture));
            CHECK(p->needed && !p->sampled && !p->no_color_load && !p->covered);
            CHECK(p->gpu.program == &c.load_program && p->gpu.fragment && p->gpu.count == 6 &&
                  p->gpu.element_count == 2 && p->gpu.element[0].stride == 24 &&
                  p->gpu.element[1].dwords == 2 && p->gpu.tc_count == 1 && p->gpu.tc[0] == 2 &&
                  !p->gpu.cover && !p->gpu.index32 && !p->gpu.edges && !p->gpu.clip_planes);
            CHECK(p->vertices[2][4] == (float)fb.width / (float)side &&
                  p->vertices[2][5] == (float)fb.height / (float)side);
        }
        CHECK(!memcmp(&plan[0].shape, &plan[1].shape, sizeof(plan[0].shape)) &&
              !memcmp(plan[0].vertices, plan[1].vertices, sizeof(plan[0].vertices)));
        /* a load refused by its program, or by its target, tells the skipped draw why */
        fragment_refusal = "a refused load program";
        c.refusal = NULL;
        CHECK(poulsback_context_load_prepare(&c, &capture, false, &plan[0]) == -EOPNOTSUPP &&
              !fragment_refusal && c.refusal && !strcmp(c.refusal, "a refused load program"));
        CHECK(!poulsback_context_texture_capture_release(&capture));
        const struct pipe_framebuffer_state drawn = c.fb;
        c.fb.zsbuf.texture = NULL, c.fb.width = 3;
        c.refusal = NULL;
        CHECK(poulsback_context_load_prepare(&c, &capture, false, &plan[0]) == -EOPNOTSUPP &&
              c.refusal && !strcmp(c.refusal, "the load draw"));
        CHECK(!poulsback_context_texture_capture_release(&capture));
        c.fb = drawn;
        struct poulsback_fragment_texture words;
        const char *why = NULL;
        struct pipe_resource *padded = c.fb.cbufs[0].texture;
        CHECK(poulsback_context_slice_texture(padded, 0, &words, &capture, &why) == -EOPNOTSUPP &&
              why && !strcmp(why, "a texture's rows apart from the stride layout's"));
        CHECK(!poulsback_context_texture_capture_release(&capture));
        /* the same level without a depth attachment: not mixed, the binder refuses an area
         * smaller than the level */
        struct pipe_framebuffer_state alone = fb;
        alone.zsbuf = (struct pipe_surface){0};
        const bool level_sized = fb.width == side && fb.height == side;
        CHECK(!poulsback_surface_mixed(&alone) &&
              poulsback_surface_framebuffer_set(&screen, &bound, &alone) ==
                  (level_sized ? 0 : -EINVAL));
        util_unreference_framebuffer_state(&bound);
    }
    /* A level past 0 with a depth of the level's own size (GL 2.1 render to a mip
     * level) is not mixed: it binds and draws into the level's twiddled words */
    {
        struct pipe_resource *level_depth =
            cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 64, 64, 0, depth_bind);
        const struct pipe_framebuffer_state fb = {
            .width = 64,
            .height = 64,
            .nr_cbufs = 1,
            .cbufs = {{.texture = square, .format = square->format, .level = 1}},
            .zsbuf = {.texture = level_depth, .format = level_depth->format}};
        struct pipe_framebuffer_state bound = {0};
        CHECK(poulsback_surface_mixed(&fb) == POULSBACK_MIXED_NONE &&
              !poulsback_surface_framebuffer_set(&screen, &bound, &fb));
        util_unreference_framebuffer_state(&bound);
        c.base.set_framebuffer_state(&c.base, &fb);
        struct poulsback_ws_target place;
        CHECK(!c.error && c.fb.cbufs[0].texture == square && c.fb.cbufs[0].level == 1 &&
              !poulsback_context_copied_target(&c, &c.fb));
        CHECK(!poulsback_context_target_place(&c, &place) && place.twiddled && !place.mixed);
        pipe_resource_reference(&level_depth, NULL);
    }
    /* a non-square level has no PBE words: its frames draw into a stride image of the level's
     * size whatever the area, the area's part of it (the smaller area first: the image is kept) */
    for (unsigned k = 0; k < 2; k++) {
        const struct pipe_framebuffer_state fb = {
            .width = k ? 128 : 50,
            .height = k ? 64 : 38,
            .nr_cbufs = 1,
            .cbufs = {{.texture = flat, .format = flat->format}},
            .zsbuf = {.texture = k ? wide : small, .format = k ? wide->format : small->format}};
        CHECK(poulsback_surface_mixed(&fb) == POULSBACK_MIXED_AXES &&
              poulsback_context_copied_target(&c, &fb));
        c.base.set_framebuffer_state(&c.base, &fb);
        struct poulsback_ws_target place;
        CHECK(!c.error && c.colour_copy.image && c.fb.cbufs[0].texture == c.colour_copy.image &&
              c.colour_copy.image->width0 == 128 && c.colour_copy.image->height0 == 64 &&
              c.fb.width == fb.width && c.fb.height == fb.height);
        CHECK(!poulsback_context_target_place(&c, &place) && !place.twiddled && place.mixed &&
              place.mixed_pitch && place.stride == 512u);
    }
    const struct pipe_framebuffer_state empty = {0};
    c.base.set_framebuffer_state(&c.base, &empty);
    CHECK(!c.error);
    /* a volume slice: mixed with a depth attachment (place_of: rows of the framebuffer's
     * staging), and of the level's size alone */
    const struct pipe_resource volume_template = {.target = PIPE_TEXTURE_3D,
                                                  .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                  .width0 = 32,
                                                  .height0 = 32,
                                                  .depth0 = 4,
                                                  .array_size = 1,
                                                  .bind = colour_bind};
    struct pipe_resource *volume = screen.resource_create(&screen, &volume_template);
    CHECK(volume && !poulsback_resource_texture(volume, NULL));
    struct pipe_framebuffer_state slice = {
        .width = 32,
        .height = 32,
        .nr_cbufs = 1,
        .cbufs = {{.texture = volume, .format = volume->format, .first_layer = 2, .last_layer = 2}},
        .zsbuf = {.texture = small, .format = small->format}};
    struct pipe_framebuffer_state bound = {0};
    struct poulsback_ws_target place;
    slice.width = 32, slice.height = 32;
    slice.zsbuf = (struct pipe_surface){0};
    CHECK(!poulsback_surface_mixed(&slice) &&
          !poulsback_surface_framebuffer_set(&screen, &bound, &slice));
    util_unreference_framebuffer_state(&bound);
    slice.width = 20, slice.height = 16;
    CHECK(poulsback_surface_framebuffer_set(&screen, &bound, &slice) == -EINVAL);
    slice.zsbuf = (struct pipe_surface){.texture = small, .format = small->format};
    CHECK(poulsback_surface_mixed(&slice) == POULSBACK_MIXED_AXES &&
          !poulsback_surface_framebuffer_set(&screen, &bound, &slice));
    c.fb = bound;
    CHECK(!poulsback_context_target_place(&c, &place) && place.mixed && place.mixed_pitch &&
          place.stride == 128u && place.span == 128u * 16u);
    memset(&c.fb, 0, sizeof(c.fb));
    util_unreference_framebuffer_state(&bound);
    pipe_resource_reference(&volume, NULL);
    pipe_resource_reference(&square, NULL);
    pipe_resource_reference(&flat, NULL);
    pipe_resource_reference(&wide, NULL);
    pipe_resource_reference(&small, NULL);
    pipe_resource_reference(&tall, NULL);
    poulsback_fragment_destroy(c.load_fragment);
    CHECK(!poulsback_ws_render_destroy(c.render));
    pipe_resource_reference(&c.depth_only_sink, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    puts("mixed laid-out colour: twiddled levels, copied level, load words, volume slice PASS");
}

/* Real context binding, import, scissored clear submission and resolve; the
 * ioctl model does not rasterize, so simulate the native depth change. */
static bool depth_mip_lost_fence(struct pipe_screen *s, struct pipe_context *p,
                                 struct pipe_fence_handle *f, uint64_t timeout)
{
    (void)s;
    (void)p;
    (void)f;
    (void)timeout;
    return false;
}

/* depth_mip_pipeline's split continuation is refused for capacity at every SUBMIT */
static bool depth_mip_refused;

/* COLOUR: the colour attachment's width, 0 for none; one narrower than the level's 8 makes a mixed
 * framebuffer whose depth level still stages whole. */
static void depth_mip_pipeline(int fd, enum pipe_format format, bool lost, bool split, bool oned,
                               unsigned colour_width)
{
    const bool color = colour_width != 0;
    const unsigned old_submits = frame_submits, old_waits = slot_waits;
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen, .flush = pipeline_flush},
                                  .sample_mask = UINT_MAX};
    struct pipe_context foreign = {.screen = &screen};
    multi_memory = memfd_create("poulsback-depth-mip-stage", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    poulsback_context_state_init(&c);
    poulsback_context_frame_init(&c);
    const struct pipe_resource levels = {.target = oned ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D,
                                         .format = format,
                                         .width0 = 32,
                                         .height0 = oned ? 1 : 32,
                                         .depth0 = 1,
                                         .array_size = 1,
                                         .last_level = 3,
                                         .bind = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *chain = screen.resource_create(&screen, &levels);
    CHECK(chain);
    const unsigned rows = oned ? 1u : 8u, y = oned ? 0u : 2u;
    const struct pipe_box all = {.width = 8, .height = (int)rows, .depth = 1};
    const struct pipe_box neighbour = {.width = 4, .height = oned ? 1 : 4, .depth = 1};
    const struct pipe_box one = {.x = 3, .y = (int)y, .width = 1, .height = 1, .depth = 1};
    uint32_t values24[64];
    uint16_t values16[64];
    for (unsigned i = 0; i < 64; i++) {
        values24[i] = ((format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? (i + 1u) : 0u) << 24) |
                      ((i * 0x11337u) & 0xffffffu);
        values16[i] = (uint16_t)(i * 997u);
    }
    uint32_t neighbour24[16];
    uint16_t neighbour16[16];
    memcpy(neighbour24, values24, sizeof(neighbour24));
    memcpy(neighbour16, values16, sizeof(neighbour16));
    cpu_write(&c.base, chain, 2, &all,
              format == PIPE_FORMAT_Z16_UNORM ? (void *)values16 : (void *)values24);
    cpu_write(&c.base, chain, 3, &neighbour,
              format == PIPE_FORMAT_Z16_UNORM ? (void *)values16 : (void *)values24);
    struct pipe_resource *colour = color ? cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM,
                                                    colour_width, rows, 0, PIPE_BIND_RENDER_TARGET)
                                         : NULL;
    struct pipe_framebuffer_state fb = {.width = color ? colour_width : 8,
                                        .height = rows,
                                        .zsbuf = {.texture = chain, .format = format, .level = 2}};
    if (color) {
        fb.nr_cbufs = 1;
        fb.cbufs[0] = (struct pipe_surface){.texture = colour, .format = colour->format};
    }
    c.base.set_framebuffer_state(&c.base, &fb);
    CHECK(!c.error && c.depth_mip.canonical == chain && c.fb.zsbuf.texture == c.depth_mip.native);
    CHECK(c.depth_mip.native->width0 == 8 && c.depth_mip.native->height0 == rows &&
          c.fb.width == fb.width);
    CHECK(!poulsback_context_depth_mip_prepare(&c));
    CHECK(poulsback_resource_slice_access(chain, &foreign) == -EBUSY);
    uint8_t *got = cpu_read(&c.base, c.depth_mip.native, 0, &all);
    CHECK(!memcmp(got, format == PIPE_FORMAT_Z16_UNORM ? (void *)values16 : (void *)values24,
                  8u * rows *
                      (format == PIPE_FORMAT_Z16_UNORM ? sizeof(*values16) : sizeof(*values24))));
    free(got);
    const uint32_t update24 = format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? 0xa5123456u : 0x123456u;
    const uint16_t update16 = 0x1234u;
    cpu_write(&c.base, c.depth_mip.native, 0, &one,
              format == PIPE_FORMAT_Z16_UNORM ? (const void *)&update16 : (const void *)&update24);
    values16[y * 8 + 3] = update16;
    values24[y * 8 + 3] = update24;
    slice_pipeline = engine_alloc = true;
    pipeline_alloc_fail = -1;
    CHECK(!poulsback_context_ensure_frame(&c));
    pipeline_canonical = UINT_MAX;
    pipeline_roles(&c);
    pipeline_scratch = UINT_MAX;
    const struct pipe_scissor_state scissor = {.minx = 3, .miny = y, .maxx = 4, .maxy = y + 1};
    c.base.clear(&c.base, PIPE_CLEAR_DEPTH, 0, 0xff, &scissor, NULL, .5, 0);
    CHECK(!c.error && c.frame && c.depth_mip.active);
    if (split) {
        /* the scratch for the attachment first, as a loop-budget split makes it
         * (depth_split_ready) */
        struct poulsback_ws_depth *zs = NULL;
        struct poulsback_ws_target place;
        CHECK(!poulsback_resource_depth_acquire(c.scene_depth_target, c.render, &zs) && zs);
        CHECK(!poulsback_context_target_place(&c, &place));
        CHECK(!poulsback_ws_render_split_ready(c.render, zs, &place,
                                               poulsback_context_stencil_target(&c)));
        CHECK(!poulsback_ws_depth_unref(zs));
        CHECK(!poulsback_context_split_frame(&c));
        CHECK(c.depth_mip.active && c.depth_mip.submitted &&
              poulsback_resource_slice_access(chain, &foreign) == -EBUSY);
    }
    if (depth_mip_refused) {
        /* The split's first part was submitted, its continuation is refused for
         * capacity at every SUBMIT (the retry's too): the frame is dropped and counted, the level
         * keeps what it held before the frame, and the next flush goes on */
        const unsigned drops = c.capacity[CAPACITY_DROP];
        submit_refuse_after = frame_submits;
        submit_refuse_errno = ENOSPC;
        submit_refusals = 8;
        CHECK(!poulsback_context_flush_frame(&c) && !c.error && !c.frame);
        submit_refusals = 0;
        CHECK(c.capacity[CAPACITY_DROP] == drops + 1u && !c.depth_mip.active &&
              !c.depth_mip.submitted && !poulsback_resource_slice_access(chain, &foreign));
        CHECK(!poulsback_context_flush_frame(&c) && !c.error);
        uint32_t before[64];
        memcpy(before, values24, sizeof(before));
        before[y * 8 + 3] = (y * 8 + 3) * 0x11337u & 0xffffffu; /* the update went with the frame */
        got = cpu_read(&c.base, chain, 2, &all);
        CHECK(format == PIPE_FORMAT_Z24X8_UNORM &&
              !memcmp(got, before, 8u * rows * sizeof(*before)));
        free(got);
        return; /* the child exits; the dropped frame's split part still holds the scratch */
    }
    if (lost)
        screen.fence_finish = depth_mip_lost_fence;
    if (lost) {
        poulsback_lost_view_init(&c.lost);
        CHECK(poulsback_context_flush_frame(&c) == -EIO && c.depth_mip.active);
        CHECK(poulsback_lost_status(&c.lost) == PIPE_UNKNOWN_CONTEXT_RESET);
        CHECK(poulsback_resource_slice_access(chain, &foreign) == -EIO);
        CHECK(poulsback_resource_stage_end(chain, &c.base, false) == -EIO);
        return; /* The child exits with the uncertain scene's owners held. */
    }
    {
        /* A draw of this frame samples level 0 while level 2 is staged: it ends the frame, whose
         * copy back gives the chain free, and reads the chain itself. */
        const struct pipe_sampler_view desc = {.target = chain->target,
                                               .format = format,
                                               .swizzle_r = PIPE_SWIZZLE_X,
                                               .swizzle_g = PIPE_SWIZZLE_X,
                                               .swizzle_b = PIPE_SWIZZLE_X,
                                               .swizzle_a = PIPE_SWIZZLE_1};
        const struct pipe_sampler_state nearest = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
        struct pipe_sampler_view *view = NULL;
        struct poulsback_texture_capture cap = {0};
        struct poulsback_fragment_texture t = {0};
        void *state = NULL;
        const char *why = NULL;
        c.base.sampler_view_destroy = destroy_sampler_view;
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        CHECK(!poulsback_sampler_view_create(c.samplers, chain, &desc, &view) &&
              !poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view) &&
              !poulsback_sampler_state_create(c.samplers, &nearest, &state) &&
              !poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
        CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, &t, &why, &cap));
        CHECK(!c.frame && !c.depth_mip.active && cap.count == 1 && cap.image[0]);
        CHECK(!poulsback_context_texture_capture_release(&cap));
        poulsback_context_texture_units_release(&c);
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL) &&
              !poulsback_sampler_state_delete(c.samplers, state) &&
              !poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
        c.samplers = NULL;
    }
    CHECK(!poulsback_context_flush_frame(&c));
    CHECK(frame_submits >= old_submits + (split ? 2u : 1u));
    CHECK(!c.depth_mip.active && !poulsback_resource_slice_access(chain, &foreign));
    got = cpu_read(&c.base, chain, 2, &all);
    CHECK(!memcmp(got, format == PIPE_FORMAT_Z16_UNORM ? (void *)values16 : (void *)values24,
                  8u * rows *
                      (format == PIPE_FORMAT_Z16_UNORM ? sizeof(*values16) : sizeof(*values24))));
    free(got);
    got = cpu_read(&c.base, chain, 3, &neighbour);
    CHECK(!memcmp(got, format == PIPE_FORMAT_Z16_UNORM ? (void *)neighbour16 : (void *)neighbour24,
                  format == PIPE_FORMAT_Z16_UNORM ? (oned ? 4u : 16u) * sizeof(*values16)
                                                  : (oned ? 4u : 16u) * sizeof(*values24)));
    free(got);
    const uint32_t later24 = format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? 0x5a654321u : 0x654321u;
    const uint16_t later16 = 0x4321u;
    cpu_write(&c.base, chain, 2, &one,
              format == PIPE_FORMAT_Z16_UNORM ? (const void *)&later16 : (const void *)&later24);
    CHECK(!poulsback_context_depth_mip_prepare(&c));
    got = cpu_read(&c.base, c.depth_mip.native, 0, &one);
    CHECK(!memcmp(got,
                  format == PIPE_FORMAT_Z16_UNORM ? (const void *)&later16 : (const void *)&later24,
                  format == PIPE_FORMAT_Z16_UNORM ? sizeof(later16) : sizeof(later24)));
    free(got);
    CHECK(!poulsback_context_depth_mip_finish(&c, false, NULL));
    const struct pipe_framebuffer_state empty = {0};
    c.base.set_framebuffer_state(&c.base, &empty);
    CHECK(!c.error && !c.depth_mip.canonical && !c.depth_mip.native);
    poulsback_fragment_destroy(c.load_fragment);
    screen.fence_reference(&screen, &c.last_fence, NULL);
    CHECK(!poulsback_ws_render_destroy(c.render));
    pipe_resource_reference(&c.depth_only_sink, NULL);
    pipe_resource_reference(&chain, NULL);
    pipe_resource_reference(&colour, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = old_submits;
    slot_waits = old_waits;
}

/* The real mip callback submits one job per NPOT stride level. The fake
 * kernel confirms publication but does not rasterize or claim pixel results. */
static bool mip_format_supported(struct pipe_screen *screen, enum pipe_format format,
                                 enum pipe_texture_target target, unsigned samples,
                                 unsigned storage_samples, unsigned bind)
{
    (void)screen;
    return (format == PIPE_FORMAT_B8G8R8A8_UNORM || format == PIPE_FORMAT_B8G8R8X8_UNORM) &&
           target == PIPE_TEXTURE_2D && samples <= 1 && storage_samples <= 1 &&
           !(bind & ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW));
}
enum colour_copy_case {
    COLOUR_OTHER_CONTEXT,
    COLOUR_SAMPLED_MAP,
    COLOUR_MIP_RESTORE,
    COLOUR_TARGET_MAP,
    COLOUR_INVALID_BIND,
    COLOUR_ALLOC_BIND,
    COLOUR_REFUSED_AFTER_WAIT,
    COLOUR_DESTROY_MAP,
    COLOUR_PENDING_STORE,
    COLOUR_PENDING_LOSS,
    COLOUR_CASES
};

/* The fake GPU publishes jobs without touching pixels. Seed individual texels in the
 * stride image to represent their writes, then check the canonical storage. */
static void colour_copy_lifecycle(int fd, enum colour_copy_case case_id)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-colour-copy", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = colour_copy_fixture = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    struct pipe_context other = {.screen = &screen};
    poulsback_resource_context_init(&other);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    const enum pipe_format format = PIPE_FORMAT_B8G8R8A8_UNORM;
    struct pipe_resource *r = cpu_make(&screen, format, 64, 32, 2, binds);
    struct pipe_framebuffer_state fb = {
        .width = 32,
        .height = 16,
        .nr_cbufs = 1,
        .cbufs = {{.texture = r, .format = format, .level = 1}},
    };
    p->set_framebuffer_state(p, &fb);
    struct pipe_resource *stage = NULL;
    pipe_resource_reference(&stage, c->colour_copy.image);
    CHECK(!c->error && stage && c->fb.cbufs[0].texture == stage);
    const struct pipe_box pixel = {.width = 1, .height = 1, .depth = 1};
    const struct pipe_box next = {.x = 1, .width = 1, .height = 1, .depth = 1};
    const struct pipe_box pair = {.width = 2, .height = 1, .depth = 1};
    const uint32_t patch = 0xff287143, draw = 0xff903661;
    const union pipe_color_union black = {0};
    struct pipe_transfer *t = NULL;

    if (case_id == COLOUR_OTHER_CONTEXT || case_id == COLOUR_SAMPLED_MAP) {
        engine_alloc = true;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        CHECK(c->frame);
        if (case_id == COLOUR_OTHER_CONTEXT) {
            p->flush(p, NULL, 0);
            cpu_write(&other, r, 1, &pixel, &patch);
            p->set_framebuffer_state(p, &fb);
            p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
            CHECK(c->frame && c->fb.cbufs[0].texture == stage);
        } else {
            /* The open frame holds the canonical image for another level. */
            CHECK(!c->frame_texture_count &&
                  !poulsback_resource_image_acquire(r, &c->frame_image[0]));
            pipe_resource_reference(&c->frame_texture[0], r);
            c->frame_depth[0] = NULL;
            c->frame_texture_count = 1;
            void *map = p->texture_map(p, r, 0, PIPE_MAP_WRITE, &pixel, &t);
            CHECK(map && !c->frame && !c->frame_texture_count);
            memcpy(map, &patch, sizeof(patch));
            p->texture_unmap(p, t);
            p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        }
        cpu_write(&other, stage, 0, &next, &draw);
        p->flush(p, NULL, 0);
        const uint32_t *read = (const uint32_t *)cpu_read(&other, r, 1, &pair);
        CHECK(read[1] == draw && (case_id == COLOUR_SAMPLED_MAP || read[0] == patch));
        free((void *)read);
        if (case_id == COLOUR_SAMPLED_MAP) {
            read = (const uint32_t *)cpu_read(&other, r, 0, &pixel);
            CHECK(*read == patch);
            free((void *)read);
        }
    } else if (case_id == COLOUR_MIP_RESTORE) {
        struct pipe_resource *square = cpu_make(&screen, format, 64, 64, 2, binds);
        engine_alloc = true;
        CHECK(p->generate_mipmap(p, square, format, 0, 2, 0, 0));
        CHECK(frame_submits == previous + 2 && c->fb.cbufs[0].texture == stage);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == previous + 3);
        pipe_resource_reference(&square, NULL);
    } else if (case_id == COLOUR_TARGET_MAP || case_id == COLOUR_DESTROY_MAP) {
        const bool destroying = case_id == COLOUR_DESTROY_MAP;
        struct poulsback_ws_image *canonical = NULL;
        uint32_t handle;
        uint64_t va;
        int shared = -1; /* so that its CPU access asks the kernel, where the fault is */
        CHECK(!poulsback_resource_image_acquire(r, &canonical) &&
              !poulsback_ws_image_gpu(canonical, &handle, &va) &&
              !poulsback_ws_image_export(canonical, &shared) && !close(shared) &&
              !poulsback_ws_image_unref(canonical));
        if (destroying)
            cpu_write(&other, r, 1, &pixel, &patch);
        engine_alloc = true;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        cpu_write(&other, stage, 0, &pixel, &draw);
        cpu_sync_fault_handle = handle;
        /* a START that fails for good (ENOMEM); EINTR and EAGAIN are repeated (drmIoctl) */
        cpu_sync_fault_errno = ENOMEM;
        if (destroying) {
            p->destroy(p);
            p = NULL;
            CHECK(!cpu_sync_fault_errno);
            CHECK(!context_live);
            const uint32_t *read = (const uint32_t *)cpu_read(&other, r, 1, &pixel);
            CHECK(*read == patch);
            free((void *)read);
            cpu_write(&other, r, 1, &pixel, &draw);
            read = (const uint32_t *)cpu_read(&other, r, 1, &pixel);
            CHECK(*read == draw);
            free((void *)read);
            goto cleanup;
        }
        void *map = p->texture_map(p, r, 1, PIPE_MAP_READ, &pixel, &t);
        CHECK(!map && !cpu_sync_fault_errno && c->colour_copy.written &&
              c->fb.cbufs[0].texture == stage);
        CHECK(!other.texture_map(&other, r, 1, PIPE_MAP_READ, &pixel, &t));
        CHECK(!c->error && c->colour_copy.error == -ENOMEM);
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->colour_copy.written && !c->colour_copy.error);
        /* a handled signal without SA_RESTART during START's fence wait (EINTR) is
         * repeated, as every other ioctl of the winsys is, and the map goes on */
        const unsigned started = syncs;
        cpu_sync_fault_handle = handle;
        cpu_sync_fault_errno = EINTR;
        void *again = other.texture_map(&other, r, 1, PIPE_MAP_READ, &pixel, &t);
        CHECK(again && !cpu_sync_fault_errno && syncs == started + 1u);
        other.texture_unmap(&other, t);
        const uint32_t *read = (const uint32_t *)cpu_read(&other, r, 1, &pixel);
        CHECK(*read == draw);
        free((void *)read);
    } else if (case_id == COLOUR_PENDING_STORE || case_id == COLOUR_PENDING_LOSS) {
        const bool lost = case_id == COLOUR_PENDING_LOSS;
        engine_alloc = true;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        cpu_write(&other, stage, 0, &pixel, &draw);
        const unsigned waits = pipeline_finishes, transfers = syncs;
        struct pipe_fence_handle *fence = NULL;
        jobs_run = job_pending_next = true;
        kms_fence_status = lost ? -EIO : 0;
        p->flush(p, &fence, 0);
        jobs_run = false;
        CHECK(!job_pending_next && pipeline_finishes == waits + 1u && fence);
        if (lost) {
            CHECK(poulsback_fence_error(fence) == -EIO && c->colour_copy.held &&
                  c->colour_copy.written && c->colour_copy.leased && syncs == transfers);
            CHECK(!other.texture_map(&other, r, 1, PIPE_MAP_READ, &pixel, &t));
            screen.fence_reference(&screen, &fence, NULL);
            return;
        }
        CHECK(!poulsback_fence_error(fence) && !c->error && !c->colour_copy.written &&
              !c->colour_copy.leased && syncs == transfers);
        screen.fence_reference(&screen, &fence, NULL);
        const uint32_t *read = (const uint32_t *)cpu_read(&other, r, 1, &pixel);
        CHECK(*read == draw);
        free((void *)read);
    } else if (case_id == COLOUR_INVALID_BIND) {
        struct pipe_resource *sample_only =
            cpu_make(&screen, format, 64, 32, 2, PIPE_BIND_SAMPLER_VIEW);
        fb.cbufs[0].texture = sample_only;
        p->set_framebuffer_state(p, &fb);
        CHECK(c->target_refused && !c->fb.nr_cbufs &&
              c->colour_copy.surface.texture != sample_only);
        fb.cbufs[0].texture = r;
        fb.cbufs[0].nr_samples = 2;
        p->set_framebuffer_state(p, &fb);
        CHECK(c->target_refused && !c->fb.nr_cbufs);
        pipe_resource_reference(&sample_only, NULL);
    } else if (case_id == COLOUR_REFUSED_AFTER_WAIT) {
        struct pipe_resource *waiting = cpu_make(&screen, format, 64, 32, 2, binds);
        struct pipe_resource *sample_only =
            cpu_make(&screen, format, 64, 32, 2, PIPE_BIND_SAMPLER_VIEW);
        /* no room for the first target's staging image, so it waits; the refused target bound after
         * it is the current one, and what is drawn then reaches neither */
        fb.cbufs[0].texture = waiting;
        pipeline_alloc_fail = 0;
        p->set_framebuffer_state(p, &fb);
        CHECK(!c->error && c->framebuffer_pending && c->pending_fb.cbufs[0].texture == waiting);
        fb.cbufs[0].texture = sample_only;
        p->set_framebuffer_state(p, &fb);
        pipeline_alloc_fail = -1;
        engine_alloc = true;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        CHECK(!c->error && c->target_refused && !c->framebuffer_pending && !c->fb.nr_cbufs &&
              !c->frame && c->colour_copy.surface.texture != waiting);
        pipe_resource_reference(&sample_only, NULL);
        pipe_resource_reference(&waiting, NULL);
    } else {
        struct pipe_resource *candidate = cpu_make(&screen, format, 64, 32, 2, binds);
        fb.cbufs[0].texture = candidate;
        /* The BO budget refuses the new staging image (ENOSPC after its retry): the change
         * waits instead of stopping the context; a clear while the budget is still full is
         * skipped, and the first one after it frees binds the candidate */
        pipeline_alloc_fail = 0;
        p->set_framebuffer_state(p, &fb);
        CHECK(!c->error && c->framebuffer_pending && c->pending_fb.cbufs[0].texture == candidate &&
              c->fb.cbufs[0].texture == stage && c->colour_copy.image == stage &&
              c->colour_copy.surface.texture == r);
        engine_alloc = true;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        CHECK(!c->error && c->framebuffer_pending && !c->frame);
        pipeline_alloc_fail = -1;
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 1.0, 0);
        CHECK(!c->error && !c->framebuffer_pending && c->colour_copy.surface.texture == candidate &&
              c->fb.cbufs[0].texture == c->colour_copy.image && c->frame);
        p->flush(p, NULL, 0);
        CHECK(!c->error);
        pipe_resource_reference(&candidate, NULL);
    }

cleanup:
    engine_alloc = false;
    if (p)
        p->destroy(p);
    pipe_resource_reference(&stage, NULL);
    pipe_resource_reference(&r, NULL);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

static void colour_copy_cases(int fd)
{
    bool passed = true;
    for (enum colour_copy_case i = 0; i < COLOUR_CASES; i++) {
        const pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            colour_copy_lifecycle(fd, i);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "colour copy lifecycle case %u failed\n", i);
            passed = false;
        }
    }
    CHECK(passed);
}

static void npot_mipmap_jobs(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-npot-mipmap", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    engine_alloc = false;
    struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 63, 39, 5,
                                       PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    CHECK(r);
    {
        struct sgx535_texture_layout pot_l;
        struct poulsback_ws_image *pot_img = NULL;
        uint64_t pot_gen = 0;
        CHECK(!poulsback_resource_pot_acquire(r, &pot_l, &pot_gen, &pot_img) && pot_img);
        CHECK(!poulsback_ws_image_unref(pot_img));
    }
    struct poulsback_slab_stats st_before = {0}, st_after = {0};
    poulsback_resource_buffer_counts(&screen, &st_before);
    const unsigned before = frame_submits;
    engine_alloc = true;
    CHECK(p->generate_mipmap(p, r, r->format, 0, 5, 0, 0));
    engine_alloc = false;
    CHECK(frame_submits == before + 5);
    /* GL_GENERATE_MIPMAP's GPU pass renders into the texture's own levels: the
     * NPOT texture keeps its POT shadow and marks generated levels dirty. */
    {
        struct sgx535_texture_layout pot_l;
        struct poulsback_ws_image *pot_img = NULL;
        uint64_t pot_gen = 0;
        p->flush(p, NULL, 0);
        CHECK(!poulsback_resource_pot_acquire(r, &pot_l, &pot_gen, &pot_img) && pot_img &&
              pot_l.width == 64u && pot_l.height == 64u);
        poulsback_resource_buffer_counts(&screen, &st_after);
        CHECK(st_after.pot_hits == st_before.pot_hits + 1u);
        CHECK(st_after.pot_rebuilds == st_before.pot_rebuilds + 1u);
        CHECK(!poulsback_ws_image_unref(pot_img));
    }
    /* the fixture's reference only: the context's unit slot still holds the texture its passes
     * sampled, and drops it when it goes */
    pipe_resource_reference(&r, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

/* A context that has submitted no job flushes to its preallocated signalled fence, never NULL:
 * EGL's fence sync (dri_create_fence) takes NULL for EGL_BAD_ALLOC, while GL's glFenceSync takes
 * it for signalled, and both now read the same signalled fence. With the real fence callbacks the
 * wait is finished at once without error, a server wait returns and nothing is submitted. The
 * last job's fence, and a stopped context's failed fence, are handed out as before. The failed
 * fence of a store that still waits (its image is mapped) comes after the last job's end, as it
 * is finished at once itself. */
static struct pipe_fence_handle *flush_waited;
static bool flush_wait(struct pipe_screen *screen, struct pipe_context *p,
                       struct pipe_fence_handle *fence, uint64_t timeout)
{
    (void)screen, (void)p;
    CHECK(timeout == OS_TIMEOUT_INFINITE);
    flush_waited = fence;
    return true;
}
static void unsubmitted_flush_fence(int fd)
{
    struct pipe_screen screen = {.is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    struct pipe_fence_handle *egl = NULL, *gl = NULL, *job = poulsback_fence_create_signalled();
    const unsigned previous = frame_submits;
    int status = 0;
    multi_memory = memfd_create("poulsback-unsubmitted-flush", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(job && !poulsback_fence_screen_init(&screen));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    p->flush(p, &egl, 0);
    CHECK(egl && egl == c->signalled_fence && !c->last_fence && !c->error);
    CHECK(screen.fence_finish(&screen, NULL, egl, 0) && !poulsback_fence_error(egl));
    CHECK(!poulsback_fence_completion(egl, &status) && status == 1);
    /* an import only writes its output; only sync-files are taken (test_fence.c) */
    struct pipe_fence_handle *imported = job;
    p->create_fence_fd(p, &imported, 0, PIPE_FD_TYPE_SYNCOBJ);
    CHECK(!imported);
    p->fence_server_sync(p, egl, 0);
    p->flush(p, &gl, PIPE_FLUSH_DEFERRED);
    CHECK(gl == egl && screen.fence_finish(&screen, p, gl, 0) && !c->error);
    screen.fence_reference(&screen, &c->last_fence, job);
    p->flush(p, &gl, 0);
    CHECK(gl == job);
    engine_alloc = false;
    struct pipe_resource *mapped =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 8, 8, 0, PIPE_BIND_SAMPLER_VIEW);
    engine_alloc = true;
    struct pipe_transfer *map = NULL;
    const struct pipe_box box = {.width = 8, .height = 8, .depth = 1};
    CHECK(p->texture_map(p, mapped, 0, PIPE_MAP_WRITE, &box, &map));
    screen.fence_finish = flush_wait;
    c->colour_copy.surface.texture = mapped;
    c->colour_copy.written = true;
    p->flush(p, NULL, 0);
    CHECK(!flush_waited && !c->error);
    p->flush(p, &gl, 0);
    CHECK(gl == c->failed_fence && flush_waited == job && !c->error);
    c->colour_copy.surface.texture = NULL;
    c->colour_copy.written = false;
    c->colour_copy.error = 0;
    p->texture_unmap(p, map);
    pipe_resource_reference(&mapped, NULL);
    flush_waited = NULL;
    c->error = -EIO;
    p->flush(p, &gl, 0);
    CHECK(gl == c->failed_fence && !flush_waited);
    c->error = 0;
    screen.fence_reference(&screen, &c->last_fence, NULL);
    screen.fence_reference(&screen, &job, NULL);
    screen.fence_reference(&screen, &gl, NULL);
    p->destroy(p);
    CHECK(frame_submits == previous && !poulsback_fence_error(egl));
    screen.fence_reference(&screen, &egl, NULL);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    puts("unsubmitted flush: the signalled fence, finished at once, a returning server wait");
}

/* A BGRX8 chain takes the GPU route as BGRA8 does (QuakeSpasm's GL_RGB warp image, 512x512 POT
 * twiddled): one job per level above 32x32 and one 32x32 job for the 16x16..1x1 tail, each in the
 * engine's utility ring, and the call never waits for a
 * fence. A BGRX8 shape the route
 * refuses (a non-square twiddled chain) takes the CPU route with no job. */
static void x8_mipmap_jobs(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-x8-mipmap", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    const unsigned engine_syncobjs = sync_objects;
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    mipmap_context = ctx(p);
    mipmap_level_jobs = 0;
    /* the engine's first frame slot and its copy: no other frame slot before a frame waits, no
     * utility ring before the first pass */
    CHECK(sync_objects == engine_syncobjs + 2u);
    engine_alloc = false;
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 512, 9, binds);
    struct sgx535_texture_layout layout;
    CHECK(!poulsback_resource_texture(r, &layout) && layout.type == SGX535_TEXTYPE_2D);
    unsigned before = frame_submits, raster_only = raster_only_submits;
    const unsigned finishes = pipeline_finishes, syncobjs = sync_objects;
    submit_syncobjs[0] = UINT32_MAX, submit_syncobjs[1] = 0;
    engine_alloc = true;
    CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
    engine_alloc = false;
    CHECK(frame_submits == before + 5 && pipeline_finishes == finishes);
    /* levels 1..4 are plain LINEAR reads (four raster-only jobs); the 16x16..1x1 tail is one
     * 32x32 job */
    CHECK(raster_only_submits == raster_only + 4);
    /* the first pass made the utility ring (32 slots), and every level's job ran in it */
    CHECK(sync_objects == syncobjs + 32u && submit_syncobjs[0] > syncobjs &&
          submit_syncobjs[1] <= sync_objects);
    /* the next chain reuses every level's frame state: no BO is made or freed (the writer kept
     * the ten frame sizes; with four it rebuilt each, 54 BOs a call) */
    {
        const unsigned made = engine_next, live = engine_live, jobs = frame_submits;
        engine_alloc = true;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
        engine_alloc = false;
        CHECK(engine_next == made && engine_live == live && frame_submits == jobs + 5);
    }
    /* an empty utility frame left open after a pass: a batch it cannot take ends it,
     * not -E2BIG, and the batch opens a frame slot */
    {
        struct poulsback_context *c = ctx(p);
        struct poulsback_frame_space space = {.objects = 1, .stream_bytes = 64};
        poulsback_ws_render_utility(c->render, true);
        CHECK(poulsback_ws_render_prepare(c->render, &space, NULL, 0) == -EINVAL);
        poulsback_ws_render_utility(c->render, false);
        CHECK(poulsback_ws_render_utility_open(c->render) && !poulsback_ws_render_draws(c->render));
        CHECK(!poulsback_context_batch_continue(c, 0) &&
              !poulsback_ws_render_utility_open(c->render));
        space.stream_bytes = 65536;
        CHECK(poulsback_ws_render_prepare(c->render, &space, NULL, 0) == -EINVAL &&
              !poulsback_ws_render_utility_open(c->render));
        CHECK(poulsback_context_batch_continue(c, 0) == -E2BIG);
        poulsback_ws_render_discard(c->render);
    }
    /* A level that queues nothing, at each level of the range (its job refused for capacity,
     * again after the context's one retry, or by SUBMIT itself): the context goes on and the CPU
     * route makes the whole range again from the base. This fixture's jobs write no texels and
     * every level starts as junk, so each level must read back as the CPU box filter. */
    {
        static uint32_t want[10][512 * 512], junk[256 * 256];
        const struct pipe_box all = {.width = 512, .height = 512, .depth = 1};
        unsigned *drops = &ctx(p)->capacity[CAPACITY_DROP];
        for (unsigned y = 0; y < 512; y++)
            for (unsigned x = 0; x < 512; x++)
                want[0][y * 512 + x] = 0xff000000u | ((x * 7u + y * 3u) & 0xffu) |
                                       ((x ^ y) & 0xffu) << 8 | ((x * y) & 0xffu) << 16;
        for (unsigned level = 1, w = 256; level <= 9; level++, w >>= 1)
            for (unsigned y = 0; y < w; y++)
                for (unsigned x = 0; x < w; x++) {
                    const uint32_t *s = want[level - 1] + 2u * y * (2u * w) + 2u * x;
                    uint32_t v = 0xff000000u;
                    for (unsigned b = 0; b < 24; b += 8)
                        v |= ((s[0] >> b & 0xffu) + (s[1] >> b & 0xffu) + (s[2 * w] >> b & 0xffu) +
                              (s[2 * w + 1] >> b & 0xffu) + 2u) >>
                             2 << b;
                    want[level][y * w + x] = v;
                }
        for (unsigned i = 0; i < 256u * 256u; i++)
            junk[i] = 0x5a0000a5u ^ i;
        cpu_write(p, r, 0, &all, want[0]);
        for (unsigned refused = 1; refused <= 5; refused++) {
            static const int errnos[] = {ENOSPC, ENOMEM, EINVAL};
            const int answer = errnos[refused % 3u];
            for (unsigned level = 1; level <= 9; level++) {
                const struct pipe_box box = {
                    .width = 512 >> level, .height = 512 >> level, .depth = 1};
                cpu_write(p, r, level, &box, junk);
            }
            const unsigned jobs = frame_submits, dropped = *drops;
            submit_refuse_after = jobs + refused - 1u;
            submit_refuse_errno = answer;
            submit_refusals = answer == EINVAL ? 1u : 2u; /* no retry for EINVAL */
            engine_alloc = true;
            CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
            engine_alloc = false;
            CHECK(!ctx(p)->error && !submit_refusals && frame_submits == jobs + refused - 1u &&
                  *drops == dropped + 1u);
            for (unsigned level = 0; level <= 9; level++) {
                const struct pipe_box box = {
                    .width = 512 >> level, .height = 512 >> level, .depth = 1};
                uint8_t *got = cpu_read(p, r, level, &box);
                CHECK(!memcmp(got, want[level], (size_t)4u * (512u >> level) * (512u >> level)));
                free(got);
            }
        }
        /* a capacity refusal the retry cures stays on the GPU: all five jobs, nothing dropped */
        const unsigned jobs = frame_submits, dropped = *drops;
        submit_refuse_after = jobs + 3u;
        submit_refuse_errno = ENOSPC;
        submit_refusals = 1;
        engine_alloc = true;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
        engine_alloc = false;
        CHECK(!ctx(p)->error && !submit_refusals && frame_submits == jobs + 5u &&
              *drops == dropped);
    }
    /* A CPU transfer of the target that another context holds open during the flush (that
     * context's map flushes nothing of this one's): the frame is dropped and counted, the
     * context goes on, and the next frame submits. */
    {
        const struct pipe_framebuffer_state fb = {.width = 512,
                                                  .height = 512,
                                                  .nr_cbufs = 1,
                                                  .cbufs = {{.texture = r, .format = r->format}}};
        const struct pipe_framebuffer_state empty = {0};
        const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
        const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
        struct pipe_transfer *t = NULL;
        struct pipe_context q = {.screen = &screen, .flush = foreign_flush};
        poulsback_resource_context_init(&q);
        engine_alloc = true;
        const unsigned jobs = frame_submits, dropped = ctx(p)->capacity[CAPACITY_DROP];
        p->set_framebuffer_state(p, &fb);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        CHECK(q.texture_map(&q, r, 0, PIPE_MAP_READ, &one, &t));
        p->flush(p, NULL, 0);
        CHECK(!ctx(p)->error && frame_submits == jobs &&
              ctx(p)->capacity[CAPACITY_DROP] == dropped + 1u);
        q.texture_unmap(&q, t);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->flush(p, NULL, 0);
        CHECK(!ctx(p)->error && frame_submits == jobs + 1u);
        p->set_framebuffer_state(p, &empty);
        engine_alloc = false;
    }
    pipe_resource_reference(&r, NULL); /* as in npot_mipmap_jobs: a unit slot may hold it */
    r = cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 256, 9, binds);
    before = frame_submits;
    CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
    CHECK(frame_submits == before);
    /* every level job of the chains above, the fallbacks' and the retried one's too */
    CHECK(mipmap_level_jobs == 5u + 5u + 10u + 5u);
    mipmap_context = NULL;
    pipe_resource_reference(&r, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

/* One flipped util_blitter copy (QuakeSpasm's glCopyTexSubImage2D from its window) of SRC into
 * BOX of LEVEL of DST: its one job, and whether that job loaded the level first. */
static bool copy_loaded(struct pipe_context *p, struct pipe_resource *dst, unsigned level,
                        struct pipe_resource *src, const struct pipe_box *box, unsigned mask,
                        bool blend, bool scissor)
{
    struct pipe_blit_info b = {
        .dst = {.resource = dst, .format = dst->format, .level = level, .box = *box},
        .src = {.resource = src, .format = src->format},
        .mask = mask,
        .filter = PIPE_TEX_FILTER_NEAREST,
        .alpha_blend = blend,
        .scissor_enable = scissor,
        .scissor = {.maxx = (uint16_t)box->width, .maxy = (uint16_t)box->height}};
    b.src.box = (struct pipe_box){.x = box->x,
                                  .y = box->y + box->height,
                                  .width = box->width,
                                  .height = -box->height,
                                  .depth = 1};
    const unsigned jobs = copy_jobs, loads = copy_loads;
    p->blit(p, &b);
    CHECK(!ctx(p)->error && !ctx(p)->frame && !ctx(p)->frame_cover && !ctx(p)->cover_copy &&
          copy_jobs == jobs + 1u);
    return copy_loads != loads;
}

/* One covering copy of SRC_BOX of SRC's SRC_LEVEL, read through VIEW, into the whole LEVEL of
 * DST: its one job is raster-only with the coordinates UV, or keeps the TA path for the rule
 * WHY (poulsback_context_utility_sample's words). */
static void copy_sample(struct pipe_context *p, struct pipe_resource *dst, unsigned level,
                        struct pipe_resource *src, enum pipe_format view, unsigned src_level,
                        struct pipe_box src_box, const float uv[4], const char *why, int line)
{
    struct pipe_blit_info b = {
        .dst = {.resource = dst,
                .format = dst->format,
                .level = level,
                .box = {.width = (int)u_minify(dst->width0, level),
                        .height = (int)u_minify(dst->height0, level),
                        .depth = 1}},
        .src = {.resource = src, .format = view, .level = src_level, .box = src_box},
        .mask = PIPE_MASK_RGBA,
        .filter = PIPE_TEX_FILTER_LINEAR};
    const unsigned jobs = copy_jobs, ro = raster_only_submits, calls = sample_calls;
    p->blit(p, &b);
    const bool done = !ctx(p)->error && copy_jobs == jobs + 1u && sample_calls == calls + 1u;
    const bool taken = raster_only_submits == ro + 1u;
    bool ok = done && taken == !why;
    if (ok && why)
        ok = sample_why && !strcmp(sample_why, why);
    else if (ok)
        ok = !sample_why && !memcmp(sample_uv, uv, sizeof(sample_uv));
    if (!ok) {
        fprintf(stderr, "copy_sample line %d: done %d taken %d why %s uv %g %g %g %g\n", line, done,
                taken, sample_why ? sample_why : "-", sample_uv[0], sample_uv[1], sample_uv[2],
                sample_uv[3]);
        exit(1);
    }
}
#define COPY_SAMPLE(p, d, l, s, v, sl, box, uv, why)                                               \
    copy_sample(p, d, l, s, v, sl, box, (const float[4])uv, why, __LINE__)
#define UV(a, b, c, d) {a, b, c, d}

/* A copy whose draw writes every texel of its destination level opaquely begins its frame
 * cleared, as a mipmap level's does, so that its job holds the copy's draw and no load draw of
 * the level (docs/internals/mesa/draw-state.md#fragment-state-and-blits). Any copy that may leave a texel as it
 * was (a partial box, a channel the mask or a blend keeps, a scissor) loads the level first. */
static void cover_copy_jobs(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-cover-copy", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    engine_alloc = false;
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *window =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 512, 0, binds);
    struct pipe_resource *warp = cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 512, 9, binds);
    struct pipe_resource *rgba = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
    const struct pipe_box all = {.width = 512, .height = 512, .depth = 1};
    const struct pipe_box left = {.width = 256, .height = 512, .depth = 1};
    const struct pipe_box quarter = {.width = 256, .height = 256, .depth = 1};
    engine_alloc = true;
    copy_context = ctx(p);
    copy_jobs = copy_loads = 0;
    /* the whole level, every channel (GL_RGB's mask on BGRX8: X is not stored), level 1 too */
    CHECK(!copy_loaded(p, warp, 0, window, &all, PIPE_MASK_RGB, false, false));
    CHECK(!copy_loaded(p, warp, 0, window, &all, PIPE_MASK_RGBA, false, false));
    CHECK(!copy_loaded(p, warp, 1, window, &quarter, PIPE_MASK_RGB, false, false));
    CHECK(!copy_loaded(p, rgba, 0, window, &all, PIPE_MASK_RGBA, false, false));
    /* part of the level; a stored channel outside the mask; a blend; a scissor: loaded */
    CHECK(copy_loaded(p, warp, 0, window, &left, PIPE_MASK_RGB, false, false));
    CHECK(copy_loaded(p, warp, 1, window,
                      &(struct pipe_box){.width = 256, .height = 255, .depth = 1}, PIPE_MASK_RGB,
                      false, false));
    CHECK(copy_loaded(p, rgba, 0, window, &all, PIPE_MASK_RGB, false, false));
    CHECK(copy_loaded(p, warp, 0, window, &all, PIPE_MASK_RGB, true, false));
    CHECK(copy_loaded(p, warp, 0, window, &all, PIPE_MASK_RGB, false, true));
    /* The raster-only rules of a covering copy (docs/internals/mesa/frames.md#raster-only-utility-frames):
     * the coordinates of the source box over the source level's size, a flip in either axis
     * reversing them, a scale or a part of the source as boxed; each rule's refusal keeps TA. */
    const struct pipe_box flipped = {.y = 512, .width = 512, .height = -512, .depth = 1};
    COPY_SAMPLE(p, warp, 0, window, window->format, 0, flipped, UV(0.0f, 1.0f, 1.0f, 0.0f), NULL);
    COPY_SAMPLE(p, warp, 1, window, window->format, 0,
                ((struct pipe_box){.x = 128, .y = 64, .width = 256, .height = 128, .depth = 1}),
                UV(0.25f, 0.75f, 0.125f, 0.375f), NULL);
    COPY_SAMPLE(p, warp, 0, window, window->format, 0,
                ((struct pipe_box){.x = 512, .width = -512, .height = 512, .depth = 1}),
                UV(1.0f, 0.0f, 0.0f, 1.0f), NULL);
    COPY_SAMPLE(p, warp, 0, rgba, PIPE_FORMAT_B8G8R8X8_UNORM, 1,
                ((struct pipe_box){.y = 64, .width = 128, .height = 128, .depth = 1}),
                UV(0.0f, 0.5f, 0.25f, 0.75f), NULL);
    /* an X8 view into a target that keeps alpha: its forced 1.0 alpha would be lost */
    COPY_SAMPLE(p, rgba, 0, window, window->format, 0, flipped, UV(0, 0, 0, 0), "not a plain read");
    copy_context = NULL;
    engine_alloc = false;
    pipe_resource_reference(&rgba, NULL);
    pipe_resource_reference(&warp, NULL);
    pipe_resource_reference(&window, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

/* The storage that R kept at its rename, idle now, is given back when a creation finds no room, at a
 * context's reclaim and when R is exported; and all textures together keep at most 8 MiB. */
static void kept_storage(struct pipe_context *p, struct pipe_resource *r)
{
    enum { MIB = 512, COUNT = 12 };
    const struct pipe_box all = {.width = 64, .height = 64, .depth = 1};
    struct pipe_resource *more, *big[COUNT];
    uint64_t charged;
    const unsigned kept = multi_live;
    multi_cap = multi_live;
    more = cpu_make(p->screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0, PIPE_BIND_SAMPLER_VIEW);
    CHECK(multi_live == kept);
    multi_cap = 0;
    pipe_resource_reference(&more, NULL);
    CHECK(multi_live == kept - 1u);
    free(cpu_read(p, r, 0, &all));
    CHECK(!poulsback_resource_texture_rename(r, 1u << 20, false, &charged) && multi_live == kept);
    CHECK(!poulsback_context_reclaim((struct poulsback_context *)p) && multi_live == kept - 1u);
    for (unsigned i = 0; i < COUNT; i++)
        big[i] =
            cpu_make(p->screen, PIPE_FORMAT_B8G8R8A8_UNORM, MIB, MIB, 0, PIPE_BIND_SAMPLER_VIEW);
    const unsigned all_live = multi_live;
    for (unsigned i = 0; i < COUNT; i++) {
        CHECK(!poulsback_resource_texture_rename(big[i], 1u << 20, false, &charged) &&
              charged == 1u << 20);
        CHECK(multi_live == all_live + i % 8u + 1u);
    }
    for (unsigned i = 0; i < COUNT; i++)
        pipe_resource_reference(&big[i], NULL);
    CHECK(multi_live == kept - 1u);
    CHECK(!poulsback_resource_texture_rename(r, 1u << 20, false, &charged) && multi_live == kept);
    struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_FD};
    CHECK(p->screen->resource_get_handle(p->screen, p, r, &handle, 0) && multi_live == kept - 1u);
    close((int)handle.handle);
}

/* An own image: the jobs that this winsys submitted say whether one still samples it, without a
 * question to the kernel. A whole write past a running job renames, and the storage before is the
 * next one's once its job ends, so a texture written every frame makes no BO. A write of a part
 * waits, and a read of a texture in the GPU's own layout does not. */
static void own_image_jobs(int fd)
{
    enum { SIDE = 64, FRAMES = 4 };
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-own-image", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    engine_alloc = false;
    struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 0,
                                       PIPE_BIND_SAMPLER_VIEW),
                         *target = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 6,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    const struct pipe_box all = {.width = SIDE, .height = SIDE, .depth = 1};
    const struct pipe_box part = {.x = 8, .y = 16, .width = 4, .height = 4, .depth = 1};
    static uint32_t texels[SIDE * SIDE];
    /* upside down, so a draw */
    const struct pipe_box flipped = {.y = SIDE, .width = SIDE, .height = -SIDE, .depth = 1};
    const struct pipe_blit_info info = cpu_blit_info(target, target->format, 0, &all, r, &flipped);
    struct poulsback_ws_image *image[FRAMES + 1] = {0};
    unsigned live = 0;
    jobs_run = true;
    for (unsigned frame = 0; frame < FRAMES; frame++) {
        uint64_t va;
        texels[0] = frame;
        /* the write before the job of the last frame ends */
        const unsigned asked = primes, waits = pipeline_finishes, made = multi_live;
        engine_alloc = false; /* the BOs made here are the texture's */
        cpu_write(p, r, 0, &all, texels);
        engine_alloc = true;
        CHECK(primes == asked && pipeline_finishes == waits);
        CHECK(!poulsback_resource_image_acquire(r, &image[frame]) &&
              !poulsback_ws_image_gpu(image[frame], &job_watch, &va) &&
              !poulsback_ws_image_unref(image[frame]));
        CHECK(!frame || image[frame] != image[frame - 1]);
        CHECK(frame < 2 || (image[frame] == image[frame - 2] && multi_live == made));
        jobs_finish();
        p->blit(p, &info);
        CHECK(job_listed && poulsback_resource_sampled_pending(r));
        live = multi_live;
    }
    /* a part keeps the storage: it waits for the job */
    const unsigned waits = pipeline_finishes;
    cpu_write(p, r, 0, &part, texels);
    CHECK(pipeline_finishes == waits + 1u && multi_live == live &&
          poulsback_resource_current_image(r, image[FRAMES - 1]) &&
          !poulsback_resource_sampled_pending(r));
    engine_alloc = false;
    struct pipe_resource *chain =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, SIDE, SIDE, 6, PIPE_BIND_SAMPLER_VIEW);
    engine_alloc = true;
    CHECK(!poulsback_resource_texture(chain, NULL));
    cpu_write(p, chain, 0, &all, texels);
    const struct pipe_blit_info laid =
        cpu_blit_info(target, target->format, 0, &all, chain, &flipped);
    p->blit(p, &laid);
    reserved_write_syncs = 0;
    const unsigned finishes = pipeline_finishes;
    CHECK(poulsback_resource_sampled_pending(chain));
    free(cpu_read(p, chain, 0, &all));
    CHECK(pipeline_finishes == finishes && !reserved_write_syncs &&
          poulsback_resource_sampled_pending(chain));
    pipe_resource_reference(&chain, NULL);
    jobs_run = engine_alloc = false;
    jobs_finish();
    job_watch = 0;
    kept_storage(p, r);
    pipe_resource_reference(&target, NULL);
    pipe_resource_reference(&r, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}
static bool use_is(const struct poulsback_frame_use *u, bool whole, bool zs, int32_t x0, int32_t y0,
                   int32_t x1, int32_t y1)
{
    return u->whole == whole && u->zs == zs && u->box.x0 == x0 && u->box.y0 == y0 &&
           u->box.x1 == x1 && u->box.y1 == y1;
}
static bool use_same(const struct poulsback_frame_use *a, const struct poulsback_frame_use *b)
{
    return use_is(a, b->whole, b->zs, b->box.x0, b->box.y0, b->box.x1, b->box.y1);
}
/* The frame's use record on the context's own path (poulsback_context_frame.c), read through
 * poulsback_ws_render_frame_use as the flush reads it: the context starts the record over with
 * each frame and marks a whole clear, the writer adds each draw, and the job the flush submits
 * follows from the record. A window's colour with a depth attachment nothing wrote yet. */
static void frame_use_glue(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-frame-use", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *colour = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 256, 256, 0, PIPE_BIND_DEPTH_STENCIL);
    engine_alloc = true;
    const struct pipe_framebuffer_state fb = {
        .width = 256,
        .height = 256,
        .nr_cbufs = 1,
        .cbufs = {{.texture = colour, .format = colour->format}},
        .zsbuf = {.texture = zs, .format = zs->format}};
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state small = {.minx = 8, .miny = 8, .maxx = 40, .maxy = 24};
    const struct pipe_scissor_state large = {.minx = 16, .miny = 32, .maxx = 80, .maxy = 96};
    struct poulsback_frame_use use;
    unsigned jobs = frame_submits;
    use_render = c->render;
    p->set_framebuffer_state(p, &fb);
    /* A scissored colour clear alone (a draw with its cover): the record is its box, and the
     * flush decides the job from it, a region of whole 16-pixel tiles at the origin. */
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
    poulsback_ws_render_frame_use(c->render, &use);
    CHECK(!c->error && c->frame && poulsback_ws_render_draws(c->render) == 1 &&
          use_is(&use, false, false, 8, 8, 40, 24) && !use.zs_written);
    use_noted = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && frame_submits == ++jobs && use_noted == 1 &&
          use_same(&use_submitted, &use) && use_job[0] == 48 && use_job[1] == 32);
    /* A new frame starts from an empty record: nothing of the last frame's box is in it. Its
     * whole clear of colour and depth comes before the writer opens a frame (no draw yet), and
     * the clear's marks are still there after the first draw opened one. The job is whole. */
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 1.0, 0);
    poulsback_ws_render_frame_use(c->render, &use);
    /* (a depth clear writes depth: zs_written, docs/internals/mesa/frames.md#unchanged-depth) */
    CHECK(!c->error && c->frame && !poulsback_ws_render_draws(c->render) &&
          use_is(&use, true, true, 0, 0, 0, 0) && use.zs_written);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &large, &grey, 1.0, 0);
    poulsback_ws_render_frame_use(c->render, &use);
    CHECK(!c->error && poulsback_ws_render_draws(c->render) == 1 &&
          use_is(&use, true, true, 16, 32, 80, 96));
    use_noted = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && frame_submits == ++jobs && use_noted == 1 &&
          use_same(&use_submitted, &use) && use_job[0] == 256 && use_job[1] == 256);
    /* The frame after a whole one with depth is neither. SUBMIT refuses it (its own EINVAL):
     * the frame is dropped, and the next one's record holds its own draw alone. */
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
    poulsback_ws_render_frame_use(c->render, &use);
    CHECK(!c->error && use_is(&use, false, false, 8, 8, 40, 24));
    submit_refuse_after = frame_submits;
    submit_refuse_errno = EINVAL;
    submit_refusals = 1;
    use_noted = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && !submit_refusals && frame_submits == jobs && use_noted == 1 &&
          use_same(&use_submitted, &use));
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &large, &grey, 1.0, 0);
    poulsback_ws_render_frame_use(c->render, &use);
    CHECK(!c->error && c->frame && use_is(&use, false, false, 16, 32, 80, 96));
    use_noted = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && frame_submits == ++jobs && use_noted == 1 && use_same(&use_submitted, &use));
    p->set_framebuffer_state(p, &empty);
    use_render = NULL;
    pipe_resource_reference(&zs, NULL);
    pipe_resource_reference(&colour, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

static void count_message(void *data, unsigned *id, enum util_debug_type type, const char *format,
                          va_list args)
{
    (void)id, (void)type, (void)format, (void)args;
    ++*(unsigned *)data;
}
static void skipped_clear(struct pipe_context *p, unsigned buffers, uint32_t colors,
                          uint8_t stencil_mask, const struct pipe_scissor_state *s,
                          const union pipe_color_union *value, double depth, unsigned stencil)
{
    (void)buffers, (void)colors, (void)stencil_mask, (void)s, (void)value, (void)depth;
    (void)stencil;
    poulsback_context_outcome(ctx(p), -EOPNOTSUPP, POULSBACK_METRICS_CLEAR);
}
/* Pending clears (docs/internals/mesa/frames.md#pending-clears): a window's whole colour clear
 * that a framebuffer change leaves alone is held, not submitted; a rebind of the window replays
 * it (its frame starts cleared, nothing to load), and each other use renders it first: a flush
 * and its fence, a map, a bound view, a present (flush_resource), a blit source, a binding of
 * the target at another size, two targets' clears, glWaitSync, the context's end; a target only
 * the clear still holds is dropped, and a view bound before the switch keeps the clear in its
 * frame. A capacity refusal of the clears' jobs keeps the context and loses no clear (each is
 * submitted or counted); a stopped context counts the clears it could not render. */
static void pending_clears(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-pending-clears", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    const unsigned window_bind =
        PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *window =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0, window_bind);
    struct pipe_resource *other =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0, window_bind);
    struct pipe_resource *fbo = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 128, 128, 0,
                                         PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    engine_alloc = true;
    const struct pipe_framebuffer_state on_window = {
        .width = 256,
        .height = 256,
        .nr_cbufs = 1,
        .cbufs = {{.texture = window, .format = window->format}}};
    struct pipe_framebuffer_state on_other = on_window, on_fbo = on_window, small = on_window;
    on_other.cbufs[0].texture = other;
    on_fbo.width = on_fbo.height = 128;
    on_fbo.cbufs[0].texture = fbo;
    small.width = small.height = 128;
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state corner = {.minx = 0, .miny = 0, .maxx = 16, .maxy = 16};
    struct pipe_sampler_view desc = {.target = PIPE_TEXTURE_2D,
                                     .format = window->format,
                                     .swizzle_r = PIPE_SWIZZLE_X,
                                     .swizzle_g = PIPE_SWIZZLE_Y,
                                     .swizzle_b = PIPE_SWIZZLE_Z,
                                     .swizzle_a = PIPE_SWIZZLE_W};
    unsigned jobs = frame_submits;
#define HOLD()                                                                                     \
    do {                                                                                           \
        p->set_framebuffer_state(p, &on_window);                                                   \
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);                               \
        p->set_framebuffer_state(p, &on_fbo);                                                      \
        CHECK(!c->error && !c->frame && c->pending_clears == 1 && frame_submits == jobs);          \
    } while (0)

    /* mpv's frame: the window's clear, a pass into the FBO, the pass to the window. The rebind
     * starts the window's frame cleared: one job, the window's, and no load */
    HOLD();
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &corner, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_window);
    CHECK(!c->error && c->frame && c->frame_cleared && !c->pending_clears &&
          frame_submits == ++jobs);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &corner, &grey, 1.0, 0);
    CHECK(!c->error && c->frame_cleared && poulsback_ws_render_draws(c->render) == 1);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && frame_submits == ++jobs);

    /* a flush renders the clear before its fence: the fence is the clear's job's */
    HOLD();
    struct pipe_fence_handle *fence = NULL;
    p->flush(p, &fence, 0);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs && fence &&
          fence == c->last_fence && c->fb.cbufs[0].texture == fbo && !c->frame);
    screen.fence_reference(&screen, &fence, NULL);

    /* a map of the target */
    HOLD();
    struct pipe_transfer *t = NULL;
    const struct pipe_box box = {.width = 4, .height = 4, .depth = 1};
    void *map = p->texture_map(p, window, 0, PIPE_MAP_READ, &box, &t);
    CHECK(map && t && !c->error && !c->pending_clears && frame_submits == ++jobs);
    p->texture_unmap(p, t);

    /* a view of it bound for a draw; the FBO stays the framebuffer */
    HOLD();
    struct pipe_sampler_view *view = p->create_sampler_view(p, window, &desc);
    CHECK(view && !c->error);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs &&
          c->fb.cbufs[0].texture == fbo);
    /* while the view is bound, the switch submits the clear (no hold) */
    p->set_framebuffer_state(p, &on_window);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_fbo);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs);
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
    pipe_sampler_view_reference(&view, NULL);

    /* a present */
    HOLD();
    p->flush_resource(p, window);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs);

    /* a blit from it: the clear first, then the blit's own work */
    HOLD();
    const unsigned before_blit = frame_submits;
    const struct pipe_blit_info blit = {.dst = {.resource = fbo,
                                                .format = fbo->format,
                                                .box = {.width = 16, .height = 16, .depth = 1}},
                                        .src = {.resource = window,
                                                .format = window->format,
                                                .box = {.width = 16, .height = 16, .depth = 1}},
                                        .mask = PIPE_MASK_RGBA,
                                        .filter = PIPE_TEX_FILTER_NEAREST};
    const unsigned copies = copy_calls;
    copy_any = true;
    p->blit(p, &blit);
    copy_any = false;
    CHECK(!c->error && !c->pending_clears && frame_submits == before_blit + 1u &&
          copy_calls == copies + 1u);
    jobs = frame_submits;

    /* the target bound at another size: the clear is rendered, not replayed */
    HOLD();
    p->set_framebuffer_state(p, &small);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs && !c->frame &&
          c->fb.cbufs[0].texture == window && c->fb.width == 128);

    /* two targets' clears; one flush renders both */
    p->set_framebuffer_state(p, &on_other);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_window);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_fbo);
    CHECK(!c->error && c->pending_clears == 2 && frame_submits == jobs);
    p->flush(p, NULL, 0);
    jobs += 2;
    CHECK(!c->error && !c->pending_clears && frame_submits == jobs);

    /* a target only the held clear still references: dropped, never rendered */
    engine_alloc = false;
    struct pipe_resource *gone =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0, window_bind);
    engine_alloc = true;
    struct pipe_framebuffer_state on_gone = on_window;
    on_gone.cbufs[0].texture = gone;
    p->set_framebuffer_state(p, &on_gone);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_fbo);
    CHECK(!c->error && c->pending_clears == 1);
    pipe_resource_reference(&gone, NULL);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->pending_clears && frame_submits == jobs);

    /* glWaitSync renders held clears first, in their old order */
    struct pipe_fence_handle *earlier = NULL;
    p->flush(p, &earlier, 0);
    HOLD();
    p->fence_server_sync(p, earlier, 0);
    CHECK(!c->error && !c->pending_clears && frame_submits == ++jobs);
    screen.fence_reference(&screen, &earlier, NULL);

    /* SUBMIT refuses the held clears' jobs for capacity: the context goes on, the map goes on,
     * and no clear is lost: each is submitted later or counted as a dropped frame */
    for (unsigned refusals = 1; refusals <= 8; refusals += 7) {
        const unsigned drops = c->capacity[CAPACITY_DROP];
        p->set_framebuffer_state(p, &on_other);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->set_framebuffer_state(p, &on_window);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->set_framebuffer_state(p, &on_fbo);
        CHECK(!c->error && c->pending_clears == 2 && frame_submits == jobs);
        submit_refuse_after = frame_submits;
        submit_refuse_errno = ENOSPC;
        submit_refusals = refusals;
        t = NULL;
        map = p->texture_map(p, other, 0, PIPE_MAP_READ, &box, &t);
        CHECK(!c->error && map && t && c->pending_clears == 1);
        p->texture_unmap(p, t);
        p->flush(p, NULL, 0);
        submit_refusals = 0;
        CHECK(!c->error && !c->pending_clears &&
              frame_submits + (c->capacity[CAPACITY_DROP] - drops) == jobs + 2u);
        jobs = frame_submits;
    }

    /* the context's end renders a held clear */
    HOLD();
    p->set_framebuffer_state(p, &empty);
    CHECK(!c->error && c->pending_clears == 1);
    p->destroy(p);
    CHECK(frame_submits == ++jobs);

    /* a held clear that is skipped when its turn comes: GL's debug output hears of it from a
     * flush, but not from the context's end, when the callback's data may be gone */
    for (unsigned end = 0; end < 2; end++) {
        unsigned messages = 0;
        const struct util_debug_callback debug = {.debug_message = count_message,
                                                  .data = &messages};
        p = poulsback_context_create(&screen, NULL, 0);
        CHECK(p);
        c = ctx(p);
        p->set_debug_callback(p, &debug);
        HOLD();
        p->clear = skipped_clear;
        if (!end) {
            p->flush(p, NULL, 0);
            CHECK(!c->error && !c->pending_clears && c->skipped == 1 && messages == 1);
            messages = 0;
        }
        p->destroy(p);
        CHECK(!messages && frame_submits == jobs);
    }

    /* a stopped context (its error set as a failed job sets it) cannot render held clears: each
     * is counted as a dropped frame, never lost unseen */
    p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    c = ctx(p);
    p->set_framebuffer_state(p, &on_other);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_window);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &on_fbo);
    CHECK(!c->error && c->pending_clears == 2 && frame_submits == jobs);
    const unsigned drops = c->capacity[CAPACITY_DROP];
    c->error = -EIO;
    p->flush(p, NULL, 0);
    CHECK(!c->pending_clears && c->capacity[CAPACITY_DROP] == drops + 2u && frame_submits == jobs);
    c->error = 0; /* no job failed: the context ends cleanly */
    p->set_framebuffer_state(p, &empty);
    p->destroy(p);
#undef HOLD
    pipe_resource_reference(&fbo, NULL);
    pipe_resource_reference(&other, NULL);
    pipe_resource_reference(&window, NULL);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

/* Splits the open part of a window frame as a draw it has no room for does: the engine first
 * makes the chain's scratch (the context asks it before it splits), then the part is submitted
 * with its depth in that scratch and its continuation begins. */
static int entry_split(struct poulsback_context *c, struct pipe_resource *zs, bool s8)
{
    struct poulsback_ws_depth *planes = NULL;
    struct poulsback_ws_target place;
    CHECK(!poulsback_resource_depth_acquire(zs, c->render, &planes));
    CHECK(!poulsback_context_target_place(c, &place) &&
          !poulsback_ws_render_split_ready(c->render, planes, &place, s8));
    CHECK(!poulsback_ws_depth_unref(planes));
    return poulsback_context_split_frame(c);
}
/* The validity of a window's depth entry across the parts of one window frame, and what the
 * next part's job takes from it: ISP_ZLSCTL's load bits (LOADMASK, FORCEZLOAD, ZLOADEN and
 * SLOADEN), its extent and whether it lists the attachment's planes (a Z-free job has the
 * engine's scratch in their place). The entry is invalid when st has invalidated the attachment
 * and no part has written it since. A part that used no depth or stencil is Z-free and leaves
 * the entry so: the part after it loads nothing and may be a region. A part that wrote depth, a
 * region's too, makes it valid: the part after it loads, whole. A valid entry stays valid
 * through a part without depth, and the part after that still loads. A part SUBMIT rejects
 * leaves the entry as it was. A split marks depth valid whatever the part used (its depth is in
 * the chain's scratch). With a stencil plane (Z24S8) a part that began with a load and wrote
 * depth makes both planes valid, and a whole depth-only clear after it keeps the stencil's
 * load; after colour-only parts on an invalid entry the same clear loads nothing. */
static void depth_entry_parts(int fd, enum pipe_format format)
{
    /* CHAIN_LOAD and CHAIN_STORE: LOAD without SLOADEN and STORE without SSTOREEN, a chain's
     * load and store of a scratch that has no stencil plane. LOAD_FORMAT and STORE_FORMAT: the
     * fields that are 0 (F32Z) on the scratch's side. */
    enum {
        LOAD = 0x00200026,
        CHAIN_LOAD = 0x00200024,
        STORE = 0x004000d0,
        CHAIN_STORE = 0x00400050,
        LOAD_FORMAT = 0x00030000,
        STORE_FORMAT = 0x000c0000
    };
    const bool s8 = format == PIPE_FORMAT_Z24_UNORM_S8_UINT;
    const uint8_t valid =
        (uint8_t)(POULSBACK_ZS_VALID_DEPTH | (s8 ? POULSBACK_ZS_VALID_STENCIL : 0u));
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-depth-entry", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *colour = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *zs = cpu_make(&screen, format, 256, 256, 0, PIPE_BIND_DEPTH_STENCIL);
    struct poulsback_ws_depth *planes = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_depth_acquire(zs, c->render, &planes));
    CHECK(!poulsback_ws_depth_gpu(planes, &submit_watch, &address) && submit_watch);
    CHECK(!poulsback_ws_depth_unref(planes));
    engine_alloc = true;
    const struct pipe_framebuffer_state fb = {
        .width = 256,
        .height = 256,
        .nr_cbufs = 1,
        .cbufs = {{.texture = colour, .format = colour->format}},
        .zsbuf = {.texture = zs, .format = zs->format}};
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state small = {.minx = 8, .miny = 8, .maxx = 40, .maxy = 24};
    unsigned jobs = frame_submits;
    use_render = c->render;
    p->set_framebuffer_state(p, &fb);
    for (unsigned round = 0; round < 2; round++) {
        /* st invalidates the window's depth, no frame open */
        p->invalidate_resource(p, zs);
        CHECK(!poulsback_resource_zs_valid_mask(zs));
        /* colour alone, twice (each part begins with the colour's load): neither loads depth
         * and the entry stays invalid. The context's first such part keeps its attachment (the
         * engine sizes its scratch for the frame after it) and stores the cleared planes there;
         * every later one is Z-free, does not list the attachment and stores nothing into the
         * scratch (no later job loads it). */
        for (unsigned part = 0; part < 2; part++) {
            p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
            use_noted = 0, submit_zls = ~0u;
            p->flush(p, NULL, 0);
            CHECK(!c->error && frame_submits == ++jobs && !use_submitted.zs &&
                  !(submit_zls & LOAD) && (submit_zls & STORE) == (submit_listed ? STORE : 0u) &&
                  submit_listed == (!round && !part) && submit_written == submit_listed &&
                  !poulsback_resource_zs_valid_mask(zs));
        }
        if (s8) {
            /* a whole clear of depth alone after them: nothing to load, the attachment written
             * whole, both planes valid after it */
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, NULL, &grey, 1.0, 0);
            use_noted = 0, submit_zls = ~0u;
            p->flush(p, NULL, 0);
            CHECK(!c->error && frame_submits == ++jobs && use_submitted.zs &&
                  !(submit_zls & LOAD) && (submit_zls & STORE) == STORE && submit_listed &&
                  submit_written && use_job[0] == 256 && use_job[1] == 256 &&
                  poulsback_resource_zs_valid_mask(zs) == valid);
            /* the same clear on the valid entry: the stencil plane that job stored is loaded */
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, NULL, &grey, 1.0, 0);
            use_noted = 0, submit_zls = 0;
            p->flush(p, NULL, 0);
            CHECK(!c->error && frame_submits == ++jobs && (submit_zls & LOAD) == LOAD &&
                  submit_listed && submit_written && poulsback_resource_zs_valid_mask(zs) == valid);
            p->invalidate_resource(p, zs);
        }
        /* a depth part SUBMIT rejects: dropped by name, the entry stays invalid */
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
        submit_refuse_after = frame_submits;
        submit_refuse_errno = EINVAL;
        submit_refusals = 1;
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->frame && !submit_refusals && frame_submits == jobs &&
              !poulsback_resource_zs_valid_mask(zs));
        /* a part that writes depth in a box on the invalid entry: no load, a region of whole
         * tiles with the attachment, and the entry is valid after it */
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
        use_noted = 0, submit_zls = ~0u;
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == ++jobs && use_submitted.zs && !(submit_zls & LOAD) &&
              submit_listed && submit_written && use_job[0] == 48 && use_job[1] == 32 &&
              poulsback_resource_zs_valid_mask(zs) == valid);
        /* the part after it loads what that part wrote, whole */
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.25, 0);
        use_noted = 0, submit_zls = 0;
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == ++jobs && (submit_zls & LOAD) == LOAD &&
              submit_listed && submit_written && use_job[0] == 256 && use_job[1] == 256 &&
              poulsback_resource_zs_valid_mask(zs) == valid);
        /* colour alone on the valid entry: Z-free, it stays valid, and the depth part after it
         * loads */
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
        use_noted = 0;
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == ++jobs && !use_submitted.zs && !submit_listed &&
              poulsback_resource_zs_valid_mask(zs) == valid);
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.75, 0);
        use_noted = 0, submit_zls = 0;
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == ++jobs && (submit_zls & LOAD) == LOAD &&
              submit_listed && use_job[0] == 256 && use_job[1] == 256);
        /* a split of a colour-only part on an invalid entry (the engine has made the chain's
         * scratch, as the context asks before it splits) marks the planes valid, as a split
         * always did: its depth is in the scratch, which the part after it loads and stores
         * into the attachment */
        p->invalidate_resource(p, zs);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
        use_noted = 0, submit_zls = ~0u;
        /* A full batch has one retry. A refused second retry must not close the job. */
        CHECK(poulsback_context_batch_continue(c, 1) == -E2BIG && frame_submits == jobs);
        CHECK(!poulsback_context_batch_continue(c, 0) && !c->error && frame_submits == ++jobs &&
              !(submit_zls & LOAD) && submit_listed && use_job[0] == 256 && use_job[1] == 256 &&
              poulsback_resource_zs_valid_mask(zs) == valid);
        /* the split stores the planes its scratch has, as F32Z; the part after it loads them */
        CHECK((submit_zls & STORE) == (s8 ? STORE : CHAIN_STORE) && !(submit_zls & STORE_FORMAT));
        submit_zls = 0;
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits == ++jobs &&
              (submit_zls & LOAD) == (s8 ? LOAD : CHAIN_LOAD) && !(submit_zls & LOAD_FORMAT) &&
              submit_listed && submit_written && poulsback_resource_zs_valid_mask(zs) == valid);
        /* A chain given up past its first split part: the attachment never received the
         * scratch, so the entry returns to what it was before the chain, clearing bits only.
         * GIVEN: the part SUBMIT refuses twice for capacity (the try and the retry after the
         * reclaim), dropped and counted. Kinds: 0, an invalid entry and one split; 1, a valid
         * entry and one split (nothing changes); 2, a valid entry, one split and a part that
         * clears all its planes whole before it is dropped (the clear invalidated the entry,
         * which stays invalid); 3, an invalid entry and two splits, the third part given up
         * (the chain's first split records the entry); 4, a valid entry, one split, then st
         * invalidates the attachment while the chain is open (no flush, no discard), and the
         * entry stays invalid (a restore that set the recorded bits would make it valid). After
         * it, a depth part in a box loads nothing on an invalid entry and is a region (its TA
         * stream keeps the depth clear, the same decision as the load bits), and loads the
         * attachment whole on a valid one. */
        for (unsigned kind = 0; kind < 5; kind++) {
            const bool valid_before = kind == 1 || kind == 2 || kind == 4;
            const unsigned all = PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL;
            p->invalidate_resource(p, zs);
            if (valid_before) {
                p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
                p->flush(p, NULL, 0);
                CHECK(!c->error && frame_submits == ++jobs &&
                      poulsback_resource_zs_valid_mask(zs) == valid);
            }
            for (unsigned split = 0; split < (kind == 3 ? 2u : 1u); split++) {
                p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
                CHECK(!entry_split(c, zs, s8) && !c->error && frame_submits == ++jobs &&
                      poulsback_resource_zs_valid_mask(zs) == valid);
            }
            if (kind == 2)
                p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
            if (kind == 4) {
                p->invalidate_resource(p, zs);
                CHECK(c->chain_depth && c->frame && !poulsback_resource_zs_valid_mask(zs));
            }
            const unsigned dropped = c->capacity[CAPACITY_DROP];
            submit_refuse_after = frame_submits;
            submit_refuse_errno = ENOSPC;
            submit_refusals = 2;
            p->flush(p, NULL, 0);
            CHECK(!c->error && !c->frame && !submit_refusals && frame_submits == jobs &&
                  c->capacity[CAPACITY_DROP] == dropped + 1u && !c->chain_depth &&
                  poulsback_resource_zs_valid_mask(zs) == (kind == 1 ? valid : 0u));
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
            use_noted = 0, submit_zls = ~0u;
            p->flush(p, NULL, 0);
            CHECK(!c->error && frame_submits == ++jobs && use_submitted.zs && submit_listed &&
                  (submit_zls & LOAD) == (kind == 1 ? (unsigned)LOAD : 0u) &&
                  use_job[0] == (kind == 1 ? 256u : 48u) &&
                  use_job[1] == (kind == 1 ? 256u : 32u) &&
                  (poulsback_resource_zs_valid_mask(zs) & POULSBACK_ZS_VALID_DEPTH));
        }
    }
    p->set_framebuffer_state(p, &empty);
    use_render = NULL;
    submit_watch = 0;
    pipe_resource_reference(&zs, NULL);
    pipe_resource_reference(&colour, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    printf("depth entry (%s): a part without depth leaves it as it was; the next part's load "
           "follows it\n",
           s8 ? "Z24S8" : "Z24X8");
}

/* What the driver writes to stderr between the two calls, as one string; a CHECK that fails
 * in between is shown at the exit. */
static int err_saved = -1, err_memory = -1;
static void err_shown(void)
{
    char text[512];
    const ssize_t n = err_memory < 0 ? 0 : pread(err_memory, text, sizeof(text), 0);
    if (n > 0 && write(err_saved, text, (size_t)n) < 0)
        abort();
}
static void err_begin(void)
{
    static bool shown;
    if (!shown)
        CHECK(!atexit(err_shown));
    shown = true;
    fflush(stderr);
    err_saved = dup(STDERR_FILENO);
    err_memory = memfd_create("poulsback-stderr", MFD_CLOEXEC);
    CHECK(err_saved >= 0 && err_memory >= 0 && dup2(err_memory, STDERR_FILENO) == STDERR_FILENO);
}
static void err_end(char *text, size_t size)
{
    fflush(stderr);
    const ssize_t n = pread(err_memory, text, size - 1u, 0);
    const bool restored = dup2(err_saved, STDERR_FILENO) == STDERR_FILENO;
    CHECK(n >= 0 && restored && !close(err_saved) && !close(err_memory));
    err_memory = -1;
    text[n] = 0;
}

/* EGL's swap (docs/internals/mesa/frames.md#discarded-window-depth): st invalidates the window's depth/stencil
 * attachment, then the flush with PIPE_FLUSH_END_OF_FRAME ends the frame. Its job stores no depth
 * or stencil (no ZLS store bit, FORCEZSTORE among them), the attachment still bound, and the
 * planes stay invalid, so the next frame loads nothing. GLX's swap (no invalidate), a flush
 * without END_OF_FRAME after an invalidate, an invalidate followed by a clear or a draw, one of
 * the colour buffer, a Z-free part that keeps its attachment and an FBO's depth all store as
 * before. A split chain's last part stores nothing, either. NOSTORE: the kernel splits a job
 * without store bits (POULSBACK_BO_FEATURE_NOSTORE_SPLIT); without it EGL's swap stores too, its
 * ZLSCTL GLX's word, and the planes stay valid. */
static void window_zs_discard(int fd, bool nostore)
{
    enum { LOAD = 0x00200026, STORE = 0x004000d0, FORCE_STORE = 0x40 };
    const uint8_t valid = POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL;
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    const unsigned previous = frame_submits;
    const unsigned all = PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL;
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state small = {.minx = 8, .miny = 8, .maxx = 40, .maxy = 24};
    const struct pipe_framebuffer_state empty = {0};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-zs-discard", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    /* the older kernel has neither: the engine maps its shader code and never asks for a write */
    engine_features =
        nostore ? POULSBACK_BO_FEATURE_CODE_WRITE | POULSBACK_BO_FEATURE_NOSTORE_SPLIT : 0u;
    const unsigned codes = code_writes;
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *window = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *fbo =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 256, 256, 0, PIPE_BIND_RENDER_TARGET);
    struct pipe_resource *zs =
        cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 256, 256, 0, PIPE_BIND_DEPTH_STENCIL);
    struct poulsback_ws_depth *planes = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_depth_acquire(zs, c->render, &planes));
    CHECK(!poulsback_ws_depth_gpu(planes, &submit_watch, &address) && submit_watch);
    CHECK(!poulsback_ws_depth_unref(planes));
    engine_alloc = true;
    struct pipe_framebuffer_state fb = {.width = 256,
                                        .height = 256,
                                        .nr_cbufs = 1,
                                        .cbufs = {{.texture = window, .format = window->format}},
                                        .zsbuf = {.texture = zs, .format = zs->format}};
    use_render = c->render;
    p->set_framebuffer_state(p, &fb);
    /* Kinds: 0, EGL's swap; 1, GLX's (no invalidate); 2, an invalidate before a flush without
     * END_OF_FRAME, then a frame of draws and its swap; 3, an invalidate, then a whole clear and
     * draws (scissored depth clears) before the swap; 4, an invalidate of the window's colour
     * buffer; 5, a draw after the invalidate. Each frame begins from stored planes and draws
     * into its depth. SWAP: each swap job's ZLSCTL. */
    uint32_t swap[6];
    for (unsigned kind = 0; kind < 6; kind++) {
        p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
        p->flush(p, NULL, 0);
        CHECK(!c->error && poulsback_resource_zs_valid_mask(zs) == valid);
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
        if (kind != 1)
            p->invalidate_resource(p, kind == 4 ? window : zs);
        if (kind == 2) {
            /* the flush without END_OF_FRAME stores and ends the invalidate: a swap after it, with
             * as many draws as the frame had at the invalidate, stores too */
            submit_zls = 0;
            p->flush(p, NULL, 0);
            CHECK(!c->error && (submit_zls & STORE) == STORE &&
                  poulsback_resource_zs_valid_mask(zs) == valid);
        }
        if (kind == 3)
            p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
        /* a clear (3) or a draw (5) after the invalidate redefines the planes; 2 and 3 draw up to
         * the count the invalidate saw, so only the clear or the ended frame tells them apart */
        if (kind == 5)
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.25, 0);
        for (unsigned n = 0; (kind == 2 || kind == 3) && n < 8 &&
                             poulsback_ws_render_draws(c->render) < c->zs_discard_draws;
             n++)
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.25, 0);
        CHECK((kind != 2 && kind != 3) ||
              poulsback_ws_render_draws(c->render) == c->zs_discard_draws);
        const unsigned jobs = frame_submits;
        submit_zls = kind ? 0u : ~0u;
        p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
        CHECK(!c->error && frame_submits == jobs + 1u && submit_listed);
        swap[kind] = submit_zls;
        if (!kind && nostore) {
            /* the swap's job loaded the planes and stores none: they stay invalid */
            CHECK((submit_zls & LOAD) == LOAD && !(submit_zls & STORE) &&
                  !poulsback_resource_zs_valid_mask(zs));
            /* the next frame's part loads nothing (a region of whole tiles) and stores */
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.25, 0);
            use_noted = 0, submit_zls = ~0u;
            p->flush(p, NULL, 0);
            CHECK(!c->error && frame_submits == jobs + 2u && !(submit_zls & LOAD) &&
                  (submit_zls & STORE & ~FORCE_STORE) == (STORE & ~FORCE_STORE) &&
                  use_job[0] == 48u && poulsback_resource_zs_valid_mask(zs) == valid);
        } else {
            CHECK((submit_zls & STORE) == STORE && poulsback_resource_zs_valid_mask(zs) == valid);
        }
    }
    /* EGL's swap differs from GLX's in the store bits alone, and only with NOSTORE */
    CHECK(swap[0] == (nostore ? swap[1] & ~(uint32_t)STORE : swap[1]));
    /* GLX's swap of a window over the whole screen, once 300 frames cleared both planes first: no
     * store bit either (test_swap_depth.c has what teaches the context that). A stencil clear
     * through a mask, which st draws itself, teaches nothing. */
    for (unsigned masked = 2; masked--;) {
        /* the frames before used stored depth, which ends it for this context and buffer */
        c->swap_depth.keep = false;
        *poulsback_resource_depth_history(zs) = (struct poulsback_depth_history){0};
        for (unsigned n = 1; n <= 301; n++) {
            const bool stores = n < 300 || masked || !nostore;
            p->clear(p, all, 0xf, masked ? 0x0f : 0xff, NULL, &grey, 1.0, 0);
            p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
            submit_zls = stores ? 0u : ~0u;
            p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME | PIPE_FLUSH_POULSBACK_WHOLE_SCREEN);
            CHECK(!c->error && submit_listed && (submit_zls & STORE) == (stores ? STORE : 0u) &&
                  poulsback_resource_zs_valid_mask(zs) == (stores ? valid : 0u));
        }
        CHECK(c->swap_depth.keep == masked);
    }
    /* A colour-only frame at EGL's swap, after a swap that left the planes invalid, is a Z-free
     * part; the context's first keeps its attachment (the engine has no scratch for it yet),
     * loads nothing and stores its cleared planes as before. */
    p->invalidate_resource(p, zs);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &small, &grey, 1.0, 0);
    p->invalidate_resource(p, zs);
    use_noted = 0, submit_zls = ~0u;
    p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
    CHECK(!c->error && !use_submitted.zs && submit_listed && !(submit_zls & LOAD) &&
          (submit_zls & STORE) == STORE);
    /* A split chain's last part at EGL's swap loads the chain's scratch, ends the chain and stores
     * as an unsplit frame's job does: nothing with NOSTORE. So does one that draws without depth
     * (FLAT), which the engine does not end Z-free in a chain. Where the planes stay invalid the
     * next frame loads nothing. */
    for (unsigned flat = 0; flat < 2; flat++) {
        p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.5, 0);
        CHECK(!entry_split(c, zs, true) && c->chain_depth);
        p->clear(p, flat ? PIPE_CLEAR_COLOR0 : PIPE_CLEAR_DEPTH, flat ? 0xf : 0, 0, &small, &grey,
                 0.25, 0);
        p->invalidate_resource(p, zs);
        submit_zls = nostore ? ~0u : 0u;
        p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
        CHECK(!c->error && !c->chain_depth && (submit_zls & LOAD) == LOAD &&
              (submit_zls & STORE) == (nostore ? 0u : STORE) &&
              poulsback_resource_zs_valid_mask(zs) == (nostore || flat ? 0u : valid));
        if (poulsback_resource_zs_valid_mask(zs))
            continue;
        p->clear(p, PIPE_CLEAR_DEPTH, 0, 0, &small, &grey, 0.25, 0);
        submit_zls = ~0u;
        p->flush(p, NULL, 0);
        CHECK(!c->error && !(submit_zls & LOAD) && poulsback_resource_zs_valid_mask(zs) == valid);
    }
    /* an FBO's colour with the same depth: not a window's, so an invalidate leaves the swap's
     * job storing */
    fb.cbufs[0] = (struct pipe_surface){.texture = fbo, .format = fbo->format};
    p->set_framebuffer_state(p, &fb);
    p->clear(p, all, 0xf, 0xff, NULL, &grey, 1.0, 0);
    p->invalidate_resource(p, zs);
    submit_zls = 0;
    p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
    CHECK(!c->error && (submit_zls & STORE) == STORE &&
          poulsback_resource_zs_valid_mask(zs) == valid);
    p->set_framebuffer_state(p, &empty);
    use_render = NULL;
    submit_watch = 0;
    pipe_resource_reference(&zs, NULL);
    pipe_resource_reference(&fbo, NULL);
    pipe_resource_reference(&window, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    engine_features = POULSBACK_BO_FEATURE_NOSTORE_SPLIT | POULSBACK_BO_FEATURE_CODE_WRITE;
    CHECK((code_writes != codes) == nostore);
    printf("window depth discard%s: EGL's swap stores %s; GLX, FBOs, Z-free parts and "
           "redefined planes store\n",
           nostore ? "" : " (older kernel)", nostore ? "no depth or stencil" : "as GLX's");
}

/* One cleared frame of WINDOW with depth ZS, flushed: its ZLSCTL's LOADTILED and STORETILED bits
 * (engine BOs; depth and 2D ones from the CPU-mapped pool). */
static unsigned zs_job_zlsctl(struct pipe_context *p, struct pipe_resource *window,
                              struct pipe_resource *zs, bool engine)
{
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_framebuffer_state empty = {0};
    struct pipe_framebuffer_state fb = {.width = window->width0,
                                        .height = window->height0,
                                        .nr_cbufs = 1,
                                        .cbufs = {{.texture = window, .format = window->format}},
                                        .zsbuf = {.texture = zs, .format = zs->format}};
    const bool before[3] = {engine_alloc, depth_multi, colour_copy_fixture};
    engine_alloc = engine;
    depth_multi = colour_copy_fixture = true;
    p->set_framebuffer_state(p, &fb);
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL, 0xf, 0xff, NULL, &grey,
             1.0, 0);
    submit_zls = 0;
    p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
    p->set_framebuffer_state(p, &empty);
    engine_alloc = before[0], depth_multi = before[1], colour_copy_fixture = before[2];
    CHECK(!ctx(p)->error && (submit_zls & 0x004000d0u) == 0x004000d0u);
    return submit_zls & 0x9u;
}
static bool tiled_format_supported(struct pipe_screen *screen, enum pipe_format format,
                                   enum pipe_texture_target target, unsigned samples,
                                   unsigned storage_samples, unsigned bind)
{
    return format == PIPE_FORMAT_Z24_UNORM_S8_UINT || format == PIPE_FORMAT_Z16_UNORM
               ? target == PIPE_TEXTURE_2D && samples <= 1 && storage_samples <= 1 &&
                     !(bind & ~(PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW))
               : mip_format_supported(screen, format, target, samples, storage_samples, bind);
}
/* The kept-job race: a slice frame with a tiled depth, ended and refused at
 * SUBMIT for capacity, is kept for its context's next flush with LOADTILED and STORETILED in its
 * ZLSCTL. Another context's map meanwhile reads a linear copy and leaves the planes tiled; the
 * resubmitted job stores them tiled, and the next map detiles them for good. */
static void tiled_kept(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits, copies = copy_calls;
    const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
    struct pipe_transfer *t = NULL;
    multi_memory = memfd_create("poulsback-zs-kept", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    struct pipe_context *q = poulsback_context_create(&screen, NULL, 0);
    CHECK(p && q);
    struct poulsback_context *c = ctx(p);
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 8,
                                              .height0 = 8,
                                              .depth0 = 8,
                                              .array_size = 1,
                                              .bind =
                                                  PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *volume = screen.resource_create(&screen, &description);
    struct pipe_resource *zs =
        cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(volume && zs && poulsback_resource_depth_tiled(zs));
    struct poulsback_ws_image *image = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_image_acquire(volume, &image));
    CHECK(!poulsback_ws_image_gpu(image, &pipeline_canonical, &address));
    CHECK(!poulsback_ws_image_unref(image));
    const struct pipe_framebuffer_state fb = {
        .width = 8,
        .height = 8,
        .nr_cbufs = 1,
        .cbufs = {{.texture = volume, .format = volume->format, .first_layer = 4, .last_layer = 4}},
        .zsbuf = {.texture = zs, .format = zs->format}};
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    p->set_framebuffer_state(p, &fb);
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL, 0xf, 0, NULL, &grey,
             0.25, 0);
    CHECK(!c->error && c->frame && c->slice);
    pipeline_roles(c);
    pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done = pipeline_raw_rows = 0;
    submit_refuse_after = frame_submits;
    submit_refuse_errno = ENOSPC;
    submit_refusals = 2;
    submit_zls = 0;
    p->flush(p, NULL, 0);
    submit_refusals = 0;
    /* the ended job, refused with the tiled bits, is kept: the frame stays for the next flush */
    CHECK(!c->error && c->frame && frame_submits == previous && (submit_zls & 0x9u) == 0x9u);
    CHECK(q->texture_map(q, zs, 0, PIPE_MAP_READ, &one, &t) && t);
    q->texture_unmap(q, t);
    CHECK(poulsback_resource_depth_tiled(zs));
    submit_zls = 0;
    p->flush(p, NULL, 0);
    /* the kept job (its ZLSCTL written tiled above), then the slice's raw copy */
    CHECK(!c->error && !c->frame && frame_submits > previous && poulsback_resource_depth_tiled(zs));
    p->set_framebuffer_state(p, &empty);
    CHECK(q->texture_map(q, zs, 0, PIPE_MAP_READ, &one, &t) && t);
    q->texture_unmap(q, t);
    CHECK(!poulsback_resource_depth_tiled(zs));
    pipe_resource_reference(&zs, NULL);
    pipe_resource_reference(&volume, NULL);
    q->destroy(q);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    pipeline_canonical = pipeline_staging = 0;
    pipeline_scratch = UINT_MAX;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    copy_calls = copies;
    printf("tiled window depth kept: a kept slice job keeps the planes tiled through another "
           "context's map\n");
}
/* The tiled planes' other users: an open split chain (its continuation loads
 * the scratch the first part stored) was written tiled, as is a kept job (a slice frame refused for
 * capacity, resubmitted by its context's next flush; the same pin, render_pin). While one waits,
 * another context's map of the depth reads a linear copy and leaves the planes tiled; once
 * submitted, the next map detiles them for good. */
static void tiled_pins(int fd)
{
    enum { W = 200, H = 120 };
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = tiled_format_supported};
    const unsigned previous = frame_submits;
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_framebuffer_state empty = {0};
    const struct pipe_box one = {.width = 1, .height = 1, .depth = 1};
    struct poulsback_resource_domain *domain;
    struct pipe_transfer *t = NULL;
    multi_memory = memfd_create("poulsback-zs-pins", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    slice_pipeline = true; /* the fake's second exec context */
    struct pipe_context *q = poulsback_context_create(&screen, NULL, 0);
    slice_pipeline = false;
    CHECK(p && q);
    engine_alloc = false;
    struct pipe_resource *window = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *zs[2];
    for (unsigned i = 0; i < 2; i++)
        zs[i] = cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, W, H, 0, PIPE_BIND_DEPTH_STENCIL);
    engine_alloc = depth_multi = colour_copy_fixture = true;
    /* an open chain: P's split part of zs[1] stored the scratch tiled */
    {
        struct pipe_framebuffer_state fb = {
            .width = W,
            .height = H,
            .nr_cbufs = 1,
            .cbufs = {{.texture = window, .format = window->format}},
            .zsbuf = {.texture = zs[1], .format = zs[1]->format}};
        CHECK(zs_job_zlsctl(p, window, zs[1], true) == 0x9u);
        engine_alloc = depth_multi = colour_copy_fixture = true;
        p->set_framebuffer_state(p, &fb);
        p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 0.25, 0);
        CHECK(!entry_split(ctx(p), zs[1], true) && !ctx(p)->error);
        CHECK(q->texture_map(q, zs[1], 0, PIPE_MAP_READ, &one, &t) && t);
        q->texture_unmap(q, t);
        CHECK(poulsback_resource_depth_tiled(zs[1]));
        /* a write map while pinned: only its box goes back, tiled; a store elsewhere that lands
         * while it is open (a job's, written here into the BO) stays */
        {
            const struct pipe_box box = {.x = 2, .y = 3, .width = 4, .height = 2, .depth = 1};
            const uint32_t P = (W + 31u) & ~31u, words = P * ((H + 31u) & ~31u);
            struct poulsback_ws_depth *planes = NULL;
            uint64_t address;
            uint32_t handle, *before = malloc(words * 4u), *after = malloc(words * 4u);
            CHECK(before && after &&
                  !poulsback_resource_depth_acquire(zs[1], ctx(q)->render, &planes));
            CHECK(!poulsback_ws_depth_gpu(planes, &handle, &address) && handle >= MULTI_HANDLE);
            const off_t at = (off_t)multi_offset[handle - MULTI_HANDLE];
            CHECK(pread(multi_memory, before, words * 4u, at) == (ssize_t)(words * 4u));
            uint8_t *map = q->texture_map(q, zs[1], 0, PIPE_MAP_WRITE, &box, &t);
            CHECK(map && t);
            for (unsigned y = 0; y < 2; y++)
                for (unsigned x = 0; x < 4; x++)
                    ((uint32_t *)(map + y * t->stride))[x] = 0xc0de0000u + y * 4u + x;
            const uint32_t store = 0x5703e5u, store_at = sgx535_zls_tiled_index(P, 100, 50);
            CHECK(pwrite(multi_memory, &store, 4, at + store_at * 4) == 4);
            q->texture_unmap(q, t);
            CHECK(pread(multi_memory, after, words * 4u, at) == (ssize_t)(words * 4u));
            before[store_at] = store;
            for (unsigned y = 0; y < 2; y++)
                for (unsigned x = 0; x < 4; x++)
                    before[sgx535_zls_tiled_index(P, 2 + x, 3 + y)] = 0xc0de0000u + y * 4u + x;
            CHECK(!memcmp(before, after, words * 4u) && poulsback_resource_depth_tiled(zs[1]));
            CHECK(!poulsback_ws_depth_unref(planes));
            free(before), free(after);
        }
        /* a sampler view made while pinned: the planes stay tiled; its sampling detiles them once
         * the pin is gone */
        const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                      .format = zs[1]->format,
                                                      .swizzle_r = PIPE_SWIZZLE_X,
                                                      .swizzle_g = PIPE_SWIZZLE_Y,
                                                      .swizzle_b = PIPE_SWIZZLE_Z,
                                                      .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = q->create_sampler_view(q, zs[1], &description);
        CHECK(view && poulsback_resource_depth_tiled(zs[1]));
        submit_zls = 0;
        p->flush(p, NULL, PIPE_FLUSH_END_OF_FRAME);
        CHECK(!ctx(p)->error && (submit_zls & 0x9u) == 0x9u);
        p->set_framebuffer_state(p, &empty);
        {
            const struct pipe_sampler_state nearest = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                       .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                       .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                       .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                       .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                       .max_lod = 1000.0f};
            void *state = q->create_sampler_state(q, &nearest);
            struct poulsback_fragment_texture words;
            struct poulsback_texture_capture capture = {0};
            const char *why = NULL;
            q->bind_sampler_states(q, MESA_SHADER_FRAGMENT, 0, 1, &state);
            q->set_sampler_views(q, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
            /* A detile that cannot map the planes (their BO_INFO refused) is not the
             * pinned "not this time" skip: its errno is the draw's (the loss path's here), the
             * context does not stop and the planes stay tiled for the next sample */
            {
                struct poulsback_ws_depth *planes = NULL;
                uint64_t address;
                uint32_t handle;
                CHECK(!poulsback_resource_depth_acquire(zs[1], ctx(q)->render, &planes));
                CHECK(!poulsback_ws_depth_gpu(planes, &handle, &address) && handle >= MULTI_HANDLE);
                CHECK(!poulsback_ws_depth_unref(planes));
                multi_info_fail = handle;
                const int e = poulsback_context_textures_capture(ctx(q), MESA_SHADER_FRAGMENT, 1, 0,
                                                                 &words, &why, &capture);
                CHECK(e == -EIO && !multi_info_fail && !ctx(q)->error);
                CHECK(!capture.count && poulsback_resource_depth_tiled(zs[1]));
                CHECK(!poulsback_context_texture_capture_release(&capture));
                why = NULL;
            }
            const int e = poulsback_context_textures_capture(ctx(q), MESA_SHADER_FRAGMENT, 1, 0,
                                                             &words, &why, &capture);
            CHECK(!e && capture.count == 1 && !poulsback_resource_depth_tiled(zs[1]));
            CHECK(!poulsback_context_texture_capture_release(&capture));
            q->set_sampler_views(q, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
            q->bind_sampler_states(q, MESA_SHADER_FRAGMENT, 0, 1, NULL);
            q->delete_sampler_state(q, state);
            pipe_sampler_view_reference(&view, NULL);
        }
        CHECK(q->texture_map(q, zs[1], 0, PIPE_MAP_READ, &one, &t) && t);
        q->texture_unmap(q, t);
        CHECK(!poulsback_resource_depth_tiled(zs[1]));
    }
    engine_alloc = depth_multi = colour_copy_fixture = false;
    for (unsigned i = 0; i < 2; i++)
        pipe_resource_reference(&zs[i], NULL);
    pipe_resource_reference(&window, NULL);
    q->destroy(q);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    printf("tiled window depth pins: an open chain keeps the planes tiled through another "
           "context's map\n");
}
/* Tiled window depth and stencil, at 1000x700 (neither side a
 * multiple of 32: 1024 words a row, 704 rows). A Z24S8 depth that nothing samples, shares, scans out
 * or asks linear for is tiled and its jobs set ZLSCTL LOADTILED and STORETILED; the layout is the
 * one a Dell stored (a device capture). The first use that reads the planes as rows, a CPU
 * map, a blit or depth-copy source or a sampler view, detiles them in place for good: later jobs
 * clear both bits and later maps and samples read them directly. A use before the planes exist
 * makes them linear. Each depth decides alone. */
static void tiled_window_zs(int fd)
{
    enum { TILED = 0x9, W = 1000, H = 700, P = 1024, R = 704, BYTES = P * R * 4 };
    /* word index -> pixel x, memory row: entries of the captured 400x200 map (pitch 416; 13311 is
     * an edge tile's padding word, placed by the capture's padding values) */
    static const uint32_t captured[][3] = {
        {0, 0, 0},      {1, 1, 0},       {31, 31, 0},       {32, 0, 1},        {1023, 31, 31},
        {1024, 32, 0},  {12288, 384, 0}, {12303, 399, 0},   {13311, 415, 31},  {13312, 0, 32},
        {13345, 1, 33}, {7173, 229, 0},  {91136, 352, 192}, {91391, 383, 199}, {92399, 399, 199}};
    static const unsigned linear_binds[] = {PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW,
                                            PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SHARED,
                                            PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SCANOUT,
                                            PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_LINEAR};
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish,
                                 .is_format_supported = tiled_format_supported};
    const unsigned previous = frame_submits;
    struct poulsback_resource_domain *domain;
    for (unsigned i = 0; i < sizeof(captured) / sizeof(captured[0]); i++)
        CHECK(sgx535_zls_tiled_index(416, captured[i][1], captured[i][2]) == captured[i][0]);
    multi_memory = memfd_create("poulsback-zs-tiled", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *window = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *zs[5], *linear[4], *z16;
    for (unsigned i = 0; i < 5; i++)
        zs[i] = cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, W, H, 0, PIPE_BIND_DEPTH_STENCIL);
    /* a shared, scanout or linear depth is refused when made; were it made, it would be linear */
    for (unsigned i = 0; i < 4; i++) {
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                        .width0 = W,
                                        .height0 = H,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = linear_binds[i]};
        char text[512];
        err_begin();
        linear[i] = screen.resource_create(&screen, &t);
        err_end(text, sizeof(text));
        CHECK(linear[i] || i >= 1); /* only the sampled depth is made */
    }
    z16 = cpu_make(&screen, PIPE_FORMAT_Z16_UNORM, W, H, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(!poulsback_resource_depth_tiled(window) && !poulsback_resource_depth_tiled(z16));
    for (unsigned i = 0; i < 4; i++)
        CHECK(!linear[i] || (!poulsback_resource_depth_tiled(linear[i]) &&
                             !zs_job_zlsctl(p, window, linear[i], true)));
    CHECK(!zs_job_zlsctl(p, window, z16, true));
    /* zs[4]: a sampler view before its planes exist makes them linear */
    {
        const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                      .format = zs[4]->format,
                                                      .swizzle_r = PIPE_SWIZZLE_X,
                                                      .swizzle_g = PIPE_SWIZZLE_Y,
                                                      .swizzle_b = PIPE_SWIZZLE_Z,
                                                      .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = p->create_sampler_view(p, zs[4], &description);
        CHECK(view && !poulsback_resource_depth_tiled(zs[4]));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!zs_job_zlsctl(p, window, zs[4], true));
    }
    for (unsigned i = 0; i < 4; i++)
        CHECK(poulsback_resource_depth_tiled(zs[i]) &&
              zs_job_zlsctl(p, window, zs[i], true) == TILED);
    /* zs[0], a CPU map: the planes, tiled in the BO, are detiled in place (padding included) */
    {
        struct poulsback_ws_depth *planes = NULL;
        struct pipe_transfer *t = NULL;
        const struct pipe_box one = {.x = 3, .y = 5, .width = 1, .height = 1, .depth = 1};
        uint32_t *bo = calloc(P * R, 4), *back = calloc(P * R, 4);
        uint64_t address;
        uint32_t handle;
        CHECK(bo && back && !poulsback_resource_depth_acquire(zs[0], c->render, &planes));
        CHECK(!poulsback_ws_depth_gpu(planes, &handle, &address) && handle >= MULTI_HANDLE);
        const unsigned index = handle - MULTI_HANDLE;
        CHECK(multi_size[index] >= BYTES && poulsback_ws_depth_tiled(planes));
        for (uint32_t r = 0; r < R; r++)
            for (uint32_t x = 0; x < P; x++)
                bo[sgx535_zls_tiled_index(P, x, r)] = r << 16 | x;
        CHECK(pwrite(multi_memory, bo, BYTES, (off_t)multi_offset[index]) == BYTES);
        CHECK(p->texture_map(p, zs[0], 0, PIPE_MAP_READ, &one, &t) && t);
        p->texture_unmap(p, t);
        CHECK(pread(multi_memory, back, BYTES, (off_t)multi_offset[index]) == BYTES);
        bool rows = true;
        for (uint32_t r = 0; r < R; r++)
            for (uint32_t x = 0; x < P; x++)
                rows &= back[r * P + x] == (r << 16 | x);
        CHECK(rows && !poulsback_ws_depth_tiled(planes) && !poulsback_resource_depth_tiled(zs[0]));
        CHECK(!poulsback_ws_depth_unref(planes));
        free(bo), free(back);
        CHECK(!zs_job_zlsctl(p, window, zs[0], true));
    }
    /* zs[1], a flipped and offset Z blit source into a sampled depth: taken (the GPU depth copy or
     * util_blitter, no skip) after the detile */
    {
        const struct pipe_blit_info copy = {
            .dst = {.resource = linear[0],
                    .format = linear[0]->format,
                    .box = {.x = 16, .y = 8, .width = 300, .height = 200, .depth = 1}},
            .src = {.resource = zs[1],
                    .format = zs[1]->format,
                    .box = {.x = 40, .y = 600, .width = 300, .height = -200, .depth = 1}},
            .mask = PIPE_MASK_Z,
            .filter = PIPE_TEX_FILTER_NEAREST};
        char text[4096];
        c->refusal = NULL;
        c->blit_refusal = NULL;
        engine_alloc = depth_multi = colour_copy_fixture = true;
        err_begin();
        p->blit(p, &copy);
        p->flush(p, NULL, 0);
        err_end(text, sizeof(text));
        engine_alloc = depth_multi = colour_copy_fixture = false;
        CHECK(!c->error && !c->refusal && !c->blit_refusal && !strstr(text, "skipped"));
        CHECK(!poulsback_resource_depth_tiled(zs[1]) && !zs_job_zlsctl(p, window, zs[1], true));
    }
    /* zs[2], a sampler view: detiled, and sampled */
    {
        const struct pipe_sampler_state nearest = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                   .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                                   .max_lod = 1000.0f};
        const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                      .format = zs[2]->format,
                                                      .swizzle_r = PIPE_SWIZZLE_X,
                                                      .swizzle_g = PIPE_SWIZZLE_Y,
                                                      .swizzle_b = PIPE_SWIZZLE_Z,
                                                      .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = p->create_sampler_view(p, zs[2], &description);
        void *state = p->create_sampler_state(p, &nearest);
        struct poulsback_fragment_texture words;
        struct poulsback_texture_capture capture = {0};
        const char *why = NULL;
        CHECK(view && state && !poulsback_resource_depth_tiled(zs[2]));
        p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, &state);
        p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
        CHECK(!poulsback_context_textures_capture(c, MESA_SHADER_FRAGMENT, 1, 0, &words, &why,
                                                  &capture) &&
              capture.count == 1);
        CHECK(!poulsback_context_texture_capture_release(&capture));
        p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
        p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, NULL);
        p->delete_sampler_state(p, state);
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!zs_job_zlsctl(p, window, zs[2], true));
    }
    /* zs[3], untouched by any reader: still tiled */
    CHECK(poulsback_resource_depth_tiled(zs[3]) && zs_job_zlsctl(p, window, zs[3], true) == TILED);
    for (unsigned i = 0; i < 5; i++)
        pipe_resource_reference(&zs[i], NULL);
    for (unsigned i = 0; i < 4; i++)
        pipe_resource_reference(&linear[i], NULL);
    pipe_resource_reference(&z16, NULL);
    pipe_resource_reference(&window, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    printf("tiled window depth: 1000x700 tiled planes, LOADTILED and STORETILED until the first "
           "map, blit source or sampler view detiles them; sampled, shared, scanout, linear and "
           "Z16 depths linear\n");
}

/* A context destroyed while its slice frame is kept (SUBMIT still refuses it for capacity): nothing
 * was queued, so the frame and its unpublished slice end with the context, which is destroyed
 * whole: no engine, BO or kernel context stays. PUBLISHED: the slice's first part is published (a
 * split) and the open frame is its last part. 1: the destroy's flush submits it, the slice resolves
 * and nothing stays. 2: SUBMIT refuses that part for capacity; it is dropped by name and counted,
 * and the destroy resolves the slice from its published part. 3: SUBMIT refuses the slice's raw job
 * too; the slice is given up, the texture keeps the bytes from before it (only the copy job writes
 * them) and is no longer the slice's. Nothing stays in either. 4: a volume of two raw bands; the
 * destroy's flush submits the last part and the first band, SUBMIT refuses the second band to that
 * flush and to the destroy's own resolve, and the slice is given up after the queued band's job
 * ended: by name, counted once, without a copy, and nothing stays. 5: the context has stopped (an
 * error of its own) after its published part, and SUBMIT would refuse the raw job; 6: the same
 * with room. The destroy submits no job of the slice and gives it up by name, counted once,
 * without a copy; nothing stays and the volume has no owner left. */
static void kept_frame_destroy(int fd, unsigned published)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-kept-destroy", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    /* robust buffer access is the creation flag's alone */
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p && !ctx(p)->robust_access);
    p->destroy(p);
    p = poulsback_context_create(&screen, NULL, PIPE_CONTEXT_ROBUST_BUFFER_ACCESS);
    CHECK(p && ctx(p)->robust_access);
    struct poulsback_context *c = ctx(p);
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = published == 4 ? 64 : 8,
                                              .height0 = published == 4 ? 64 : 8,
                                              .depth0 = published == 4 ? 64 : 8,
                                              .array_size = 1,
                                              .bind =
                                                  PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *volume = screen.resource_create(&screen, &description);
    CHECK(volume);
    struct pipe_context foreign = {.screen = &screen};
    poulsback_resource_context_init(&foreign);
    const struct pipe_framebuffer_state fb = {
        .width = description.width0,
        .height = description.height0,
        .nr_cbufs = 1,
        .cbufs = {
            {.texture = volume, .format = volume->format, .first_layer = 4, .last_layer = 4}}};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    p->set_framebuffer_state(p, &fb);
    if (published) { /* the storage that the binding moved the volume to */
        struct poulsback_ws_image *image = NULL;
        uint64_t address;
        CHECK(!poulsback_resource_image_acquire(volume, &image));
        CHECK(!poulsback_ws_image_gpu(image, &pipeline_canonical, &address));
        CHECK(!poulsback_ws_image_unref(image));
    }
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice);
    if (published) {
        const unsigned copies = copy_calls;
        char said[512];
        pipeline_roles(c);
        pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done = pipeline_raw_rows = 0;
        pipeline_fail_job = 0;
        CHECK(!poulsback_context_split_frame(c) && c->slice && !c->frame && !c->error &&
              pipeline_stage_jobs == 1 && !pipeline_raw_jobs);
        if (published >= 5) {
            c->error = -EIO;
        } else {
            p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
            CHECK(!c->error && c->frame && c->slice && pipeline_stage_jobs == 1);
        }
        if (published >= 2) {
            /* SUBMIT refuses the last part, at the submit and after the context's jobs retired:
             * the part ends with its context, whose destroy resolves the slice from its
             * published part as the next flush would have. 3: the raw job is refused as well,
             * at its submit and after the reclaim; the slice is given up with its context. */
            submit_refuse_after = frame_submits;
            submit_refuse_errno = ENOSPC;
            submit_refusals = published == 2 ? 2 : published == 6 ? 0 : 8;
        }
        if (published == 4) {
            /* the last part and the first band are taken; the second band is refused at its
             * submit and after the reclaim, to the flush and to the destroy's resolve */
            submit_refusals = 0;
            pipeline_fail_job = frame_submits + 3u;
            pipeline_frame_error = ENOSPC;
        }
        err_begin();
        p->destroy(p);
        err_end(said, sizeof(said));
        pipeline_fail_job = 0;
        pipeline_frame_error = 0;
        /* the give-up is named and counted once, with the frames no room was found for, among
         * them a last part the destroy's flush could not submit (2 and 3) */
        const bool named =
            strstr(said, "poulsback: slice dropped with its context (-28): no room\n");
        const bool part = strstr(said, "poulsback: frame dropped before submit (-28): no room\n");
        const unsigned drops = (published == 2 || published == 3) + (published >= 3);
        char counted[64];
        snprintf(counted, sizeof(counted), ", %u frames dropped,", drops);
        if (published >= 5) {
            CHECK(strstr(said, "poulsback: slice dropped with its context (-5): the context "
                               "stopped\n") &&
                  !named && !part && strstr(said, ", 1 frames dropped,"));
            CHECK(submit_refusals == (published == 5 ? 8u : 0u) && pipeline_stage_jobs == 1 &&
                  !pipeline_raw_jobs && copy_calls == copies);
        } else {
            CHECK(named == (published >= 3) && part == (drops > named) &&
                  (strstr(said, counted) || (!drops && !strstr(said, "frames dropped"))));
            CHECK(pipeline_stage_jobs == (published == 1 || published == 4 ? 2u : 1u));
            if (published == 4)
                CHECK(pipeline_raw_done == 1 && pipeline_raw_jobs == 5 && copy_calls == copies);
            else if (published == 3)
                CHECK(submit_refusals == 4 && !pipeline_raw_jobs && copy_calls == copies);
            else
                CHECK(!submit_refusals && pipeline_raw_done && copy_calls == copies + 1u);
        }
        /* resolved or given up, the volume has no owner left */
        CHECK(!poulsback_resource_slice_access(volume, &foreign));
        pipe_resource_reference(&volume, NULL);
        copy_calls = copies;
        frame_submits = previous;
    }
    submit_refuse_after = frame_submits;
    submit_refuse_errno = ENOSPC;
    submit_refusals = published ? 0 : 8;
    if (!published) {
        p->flush(p, NULL, 0);
        CHECK(!c->error && c->frame && c->slice && poulsback_ws_render_frame_kept(c->render) &&
              submit_refusals == 6 && frame_submits == previous);
        pipe_resource_reference(&volume, NULL);
        p->destroy(p);
        CHECK(submit_refusals == 5 && frame_submits == previous);
    }
    submit_refusals = 0;
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    static const char *const outcome[] = {
        "kept slice frame: a context destroyed with it gives it up and keeps nothing",
        "slice with a published part: the context's destroy submits its last part",
        "slice with a published part: the context's destroy resolves it",
        "slice with a published part and no room: its context's destroy gives it up",
        "slice with a queued raw band and no room: its context's destroy gives it up after it",
        "slice of a stopped context and no room: its destroy gives it up, submitting nothing",
        "slice of a stopped context with room: its destroy gives it up, submitting nothing"};
    puts(outcome[published]);
}

/* The frame writer's end, refused once on request as the writer refuses a TA stream past its
 * slot (-E2BIG): a capacity refusal the engine does not keep, so the render gives the frame up. */
static bool pipeline_end_refusal;
static int pipeline_end_error;
/* The frames the context's render ended since PIPELINE_WRITER was cleared (its writer ends the
 * first). */
static const struct poulsback_frame_writer *pipeline_writer;
static unsigned pipeline_ends;

/* A slice frame of FB's volume layer, a clear and a part's clear, whose new depth attachment's
 * first storage is refused from now on (pipeline_alloc_fail 0), after a job: its flush keeps it
 * once, without a wait. The attachment is returned. */
static struct pipe_resource *refused_frame(struct pipe_context *p,
                                           const struct pipe_framebuffer_state *fb)
{
    struct poulsback_context *c = ctx(p);
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state part = {.minx = 1, .miny = 1, .maxx = 5, .maxy = 4};
    struct pipe_resource *zs =
        cpu_make(p->screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(zs);
    struct pipe_framebuffer_state refused = *fb;
    refused.zsbuf.texture = zs;
    p->set_framebuffer_state(p, &refused);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && c->last_fence);
    pipeline_roles(c);
    const unsigned finishes = pipeline_finishes, submits = frame_submits;
    pipeline_alloc_fail = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && c->frame && c->frame_refused && pipeline_finishes == finishes &&
          frame_submits == submits);
    return zs;
}

/* A slice frame with draws whose flush is refused for capacity before the frame reaches its
 * SUBMIT (the first storage of its depth attachment, refused while the fixture says): nothing
 * was ended or queued, and the frame stays open with its draws once; refused before its SUBMIT
 * again it is given up, named and counted with its holds and query units, and its slice, no
 * part published, ends without a job. So a split's part and then a flush; a query's result,
 * whose wait flushes while the refusal lasts and then answers what was counted (nothing); a
 * query's begin that finds the kept frame's counters all taken fails; a framebuffer change
 * whose own flush gives that frame up binds at the next operation. Kept once and flushed with
 * room, the frame is submitted with its draws, query unit and texture holds, and the slice
 * resolves; after a job, the flush that meets the second refusal retires the context's jobs
 * and acquires the storage once more, and their room lets the frame be submitted. The begin
 * whose own flush meets SUBMIT's first refusal of a frame does not fail: the job it kept goes
 * once more and, refused again, is dropped, and the query begins on the counters the frame
 * gave back. */
static void slice_frame_unended(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits, copies = copy_calls;
    multi_memory = memfd_create("poulsback-unended-slice", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 8,
                                              .height0 = 8,
                                              .depth0 = 8,
                                              .array_size = 1,
                                              .bind =
                                                  PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *volume = screen.resource_create(&screen, &description);
    struct pipe_resource *zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(volume && zs);
    struct poulsback_ws_image *image = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_image_acquire(volume, &image));
    CHECK(!poulsback_ws_image_gpu(image, &pipeline_canonical, &address));
    CHECK(!poulsback_ws_image_unref(image));
    const struct pipe_framebuffer_state fb = {
        .width = 8,
        .height = 8,
        .nr_cbufs = 1,
        .cbufs = {{.texture = volume, .format = volume->format, .first_layer = 4, .last_layer = 4}},
        .zsbuf = {.texture = zs, .format = zs->format}};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state part = {.minx = 1, .miny = 1, .maxx = 5, .maxy = 4};
    p->set_framebuffer_state(p, &fb);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && poulsback_ws_render_draws(c->render) == 1);
    pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done = pipeline_raw_rows = 0;
    pipeline_alloc_fail = 0;
    CHECK(poulsback_context_split_frame(c) == -ENOSPC);
    CHECK(!c->error && c->frame && c->slice && poulsback_ws_render_draws(c->render) == 1 &&
          !c->capacity[CAPACITY_DROP] && frame_submits == previous && !pipeline_stage_jobs);
    /* no earlier job: the second refusal waits for nothing, but the screen's idle storage goes
     * and the storage is asked for once more before the frame is dropped */
    const unsigned unfenced_finishes = pipeline_finishes,
                   unfenced_reclaims = c->capacity[CAPACITY_RECLAIM];
    CHECK(!c->last_fence);
    pipeline_alloc_refusals = 0;
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && c->slice && c->capacity[CAPACITY_DROP] == 1 &&
          !c->frame_texture_count && !poulsback_ws_render_frame_kept(c->render) &&
          pipeline_alloc_refusals == 2 && pipeline_finishes == unfenced_finishes &&
          c->capacity[CAPACITY_RECLAIM] == unfenced_reclaims + 1u);
    p->flush(p, NULL, 0);
    pipeline_alloc_fail = -1;
    CHECK(!c->error && !c->slice && frame_submits == previous && !pipeline_stage_jobs &&
          copy_calls == copies);
    struct pipe_query *query = p->create_query(p, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(query && p->begin_query(p, query));
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(poulsback_context_query_counter(c) == 1 && p->end_query(p, query));
    CHECK(!c->error && c->frame && c->slice && c->frame_query_mask == 1);
    union pipe_query_result result = {.u64 = 1};
    unsigned waits = 1;
    pipeline_alloc_fail = 0;
    while (!p->get_query_result(p, query, true, &result))
        CHECK(++waits <= 3);
    CHECK(!c->error && !c->frame && c->slice && !c->frame_query_mask && !result.u64 &&
          c->capacity[CAPACITY_DROP] == 2 && frame_submits == previous);
    p->flush(p, NULL, 0);
    pipeline_alloc_fail = -1;
    CHECK(!c->error && !c->slice);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    c->frame_query_mask = 0xff;
    pipeline_alloc_fail = 0;
    CHECK(!p->begin_query(p, query) && !c->query_active);
    CHECK(!c->error && c->frame && poulsback_ws_render_draws(c->render) == 1 &&
          c->frame_query_mask == 0xff && c->capacity[CAPACITY_DROP] == 2 &&
          frame_submits == previous);
    const unsigned skips = c->capacity[CAPACITY_SKIP];
    p->set_framebuffer_state(p, &(struct pipe_framebuffer_state){0});
    CHECK(!c->error && !c->frame && !c->frame_query_mask && c->framebuffer_pending &&
          c->capacity[CAPACITY_DROP] == 3);
    p->blit(p, NULL);
    pipeline_alloc_fail = -1;
    CHECK(!c->error && !c->framebuffer_pending && !c->fb.nr_cbufs && !c->slice &&
          c->capacity[CAPACITY_SKIP] == skips && frame_submits == previous);
    /* a frame refused before its submit once, then flushed with room: the frame it kept, with
     * its draws, its query unit and its texture holds, is the job submitted */
    p->set_framebuffer_state(p, &fb);
    CHECK(p->begin_query(p, query));
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(poulsback_context_query_counter(c) == 1 && p->end_query(p, query));
    CHECK(!c->error && c->frame && c->slice && c->frame_query_mask == 1);
    pipeline_roles(c);
    /* a texture the frame samples: the frame holds its image until the job is submitted */
    struct pipe_resource *sampled =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 8, 8, 0, PIPE_BIND_SAMPLER_VIEW);
    CHECK(sampled && !c->frame_texture_count);
    CHECK(!poulsback_resource_image_acquire(sampled, &c->frame_image[0]));
    c->frame_depth[0] = NULL;
    c->frame_texture[0] = NULL;
    pipe_resource_reference(&c->frame_texture[0], sampled);
    c->frame_texture_count = 1;
    const uint32_t queries = c->query_next;
    pipeline_query_mask = 0;
    pipeline_alloc_fail = 0;
    p->flush(p, NULL, 0);
    pipeline_alloc_fail = -1;
    CHECK(!c->error && c->frame && c->frame_refused && c->slice && c->frame_texture_count == 1 &&
          c->frame_texture[0] == sampled && poulsback_ws_render_draws(c->render) == 1 &&
          c->frame_query_mask == 1 && c->query_next == queries && c->capacity[CAPACITY_DROP] == 3 &&
          frame_submits == previous && !pipeline_stage_jobs);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && !c->frame_refused && !c->slice && !c->frame_query_mask &&
          !c->frame_texture_count && c->query_next == queries + 1u && pipeline_query_mask == 1 &&
          c->capacity[CAPACITY_DROP] == 3 && frame_submits == previous + 2u &&
          pipeline_stage_jobs == 1 && pipeline_raw_done == 1 && copy_calls == copies + 1u);
    CHECK(p_atomic_read(&sampled->reference.count) == 1);
    pipe_resource_reference(&sampled, NULL);
    result.u64 = 1;
    CHECK(p->get_query_result(p, query, true, &result) && !result.u64);
    /* the next frame, not flushed yet: SUBMIT refuses it to the begin's flush (at the submit
     * and after the reclaim) and to the one more submit of the job that flush kept */
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && !c->frame_query_mask);
    c->frame_query_mask = 0xff;
    submit_refuse_after = frame_submits;
    submit_refuse_errno = ENOSPC;
    submit_refusals = 8;
    CHECK(p->begin_query(p, query) && c->query_active && !c->error && !c->frame &&
          !c->frame_query_mask && c->capacity[CAPACITY_DROP] == 4 && submit_refusals == 5 &&
          frame_submits == previous + 2u && copy_calls == copies + 1u);
    submit_refusals = 0;
    CHECK(p->end_query(p, query));
    p->destroy_query(p, query);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->slice && frame_submits == previous + 2u);
    puts("query begin: fails while a frame keeps every counter, begins after a refused SUBMIT");
    /* After a job, whose fence the context's retry would wait for, a frame the render gave up
     * at the writer's end (-E2BIG) has nothing to submit again: SUBMIT sees nothing, the frame
     * is dropped by name and the context goes on. A slice frame, then one without a slice. */
    const struct pipe_resource flat_description = {.target = PIPE_TEXTURE_2D,
                                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                   .width0 = 8,
                                                   .height0 = 8,
                                                   .depth0 = 1,
                                                   .array_size = 1,
                                                   .bind = PIPE_BIND_SAMPLER_VIEW |
                                                           PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *flat = screen.resource_create(&screen, &flat_description);
    CHECK(flat && c->last_fence);
    const struct pipe_framebuffer_state flat_fb = {
        .width = 8,
        .height = 8,
        .nr_cbufs = 1,
        .cbufs = {{.texture = flat, .format = flat->format}}};
    const unsigned drops = c->capacity[CAPACITY_DROP], submits = frame_submits;
    pipeline_writer = NULL;
    pipeline_ends = 0;
    for (unsigned flat_frame = 0; flat_frame < 2; flat_frame++) {
        if (flat_frame)
            p->set_framebuffer_state(p, &flat_fb);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
        CHECK(!c->error && c->frame && !c->slice == (bool)flat_frame);
        pipeline_end_error = -E2BIG;
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->frame && !pipeline_end_error && pipeline_ends == flat_frame + 1u &&
              c->capacity[CAPACITY_DROP] == drops + flat_frame + 1u && frame_submits == submits);
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->slice && frame_submits == submits);
    }
    puts("frame given up at the writer's end after a job: dropped, never submitted again");
    /* After a job: a slice frame whose depth attachment's first storage is refused while the
     * context's own finished jobs keep the room. Kept at the first refusal; at the second the
     * flush retires those jobs and acquires the storage once more, and the frame is submitted. */
    struct pipe_resource *retired_zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(retired_zs);
    struct pipe_framebuffer_state retired = fb;
    retired.zsbuf.texture = retired_zs;
    p->set_framebuffer_state(p, &retired);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && c->last_fence);
    pipeline_roles(c);
    const unsigned reclaims = c->capacity[CAPACITY_RECLAIM], before_retire = frame_submits;
    pipeline_stage_jobs = pipeline_raw_done = 0;
    pipeline_alloc_fail = 0;
    pipeline_alloc_retire = true;
    p->flush(p, NULL, 0);
    CHECK(!c->error && c->frame && c->frame_refused && !pipeline_alloc_fail &&
          frame_submits == before_retire && c->capacity[CAPACITY_DROP] == drops + 2u);
    p->flush(p, NULL, 0);
    pipeline_alloc_retire = false;
    CHECK(!c->error && !c->frame && !c->slice && pipeline_alloc_fail < 0 &&
          c->capacity[CAPACITY_DROP] == drops + 2u &&
          c->capacity[CAPACITY_RECLAIM] == reclaims + 1u && frame_submits == before_retire + 2u &&
          pipeline_stage_jobs == 1 && pipeline_raw_done == 1);
    pipe_resource_reference(&retired_zs, NULL);
    puts("slice frame refused before its submit twice: the context's jobs retired, then submitted");
    /* The retry's bound, after a job. A refusal that outlasts the wait: the second flush waits
     * once and is refused once more, then drops the frame (the fixture fails a third refusal of
     * that flush), and the next frame, with room, is submitted. A wait for the job that fails
     * (a child: the loss) makes no retry, and the frame is dropped once. */
    struct pipe_resource *lasting = refused_frame(p, &fb);
    const unsigned finishes = pipeline_finishes, lasting_reclaims = c->capacity[CAPACITY_RECLAIM],
                   lasting_submits = frame_submits;
    pipeline_alloc_refusals = 0;
    pipeline_alloc_bound = 2;
    p->flush(p, NULL, 0);
    pipeline_alloc_bound = 0;
    pipeline_alloc_fail = -1;
    CHECK(!c->error && !c->frame && pipeline_alloc_refusals == 2 &&
          pipeline_finishes == finishes + 1u &&
          c->capacity[CAPACITY_RECLAIM] == lasting_reclaims + 1u &&
          c->capacity[CAPACITY_DROP] == drops + 3u && frame_submits == lasting_submits);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->slice);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice);
    pipeline_roles(c);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && !c->slice && frame_submits == lasting_submits + 2u);
    pipe_resource_reference(&lasting, NULL);
    /* A flush that hands out a fence keeps no refused frame: its fence is that frame's. Refused
     * before its SUBMIT, then also by SUBMIT, twice as the refused flush retries once itself. */
    for (unsigned refusals = 0; refusals <= 2; refusals += 2) {
        struct pipe_resource *fenced_zs =
            cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
        struct pipe_framebuffer_state fenced = fb;
        fenced.zsbuf.texture = fenced_zs;
        p->set_framebuffer_state(p, &fenced);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
        CHECK(!c->error && c->frame && c->slice && c->last_fence);
        pipeline_roles(c);
        const unsigned fenced_submits = frame_submits;
        struct pipe_fence_handle *fence = NULL;
        pipeline_alloc_fail = 0;
        pipeline_alloc_retire = true;
        submit_refuse_after = frame_submits;
        submit_refuse_errno = ENOSPC;
        submit_refusals = refusals;
        p->flush(p, &fence, 0);
        pipeline_alloc_retire = false;
        CHECK(!c->error && !c->frame && !c->slice && pipeline_alloc_fail < 0 && !submit_refusals &&
              frame_submits == fenced_submits + 2u && fence && fence == c->last_fence);
        screen.fence_reference(&screen, &fence, NULL);
        pipe_resource_reference(&fenced_zs, NULL);
    }
    puts("slice frame refused in a flush with a fence: submitted by that flush");
    const pid_t lost = fork();
    CHECK(lost >= 0);
    if (!lost) {
        struct pipe_resource *lost_zs = refused_frame(p, &fb);
        const unsigned lost_reclaims = c->capacity[CAPACITY_RECLAIM],
                       lost_drops = c->capacity[CAPACITY_DROP];
        screen.fence_finish = depth_mip_lost_fence;
        pipeline_alloc_refusals = 0;
        pipeline_alloc_bound = 1;
        p->flush(p, NULL, 0);
        CHECK(lost_zs && !c->frame && pipeline_alloc_refusals == 1 &&
              c->capacity[CAPACITY_RECLAIM] == lost_reclaims &&
              c->capacity[CAPACITY_DROP] == lost_drops + 1u);
        _exit(0);
    }
    int lost_status;
    CHECK(waitpid(lost, &lost_status, 0) == lost && WIFEXITED(lost_status) &&
          !WEXITSTATUS(lost_status));
    puts("that retry: one wait, then dropped; no retry after a failed wait");
    /* A framebuffer change whose own flush meets the frame's first refusal before its submit
     * waits for the slice. The next operation's flush meets the second and drops the frame; the
     * operation goes on: the slice ends without the frame, the change binds and the clear is not
     * skipped. */
    struct pipe_resource *waiting_zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(waiting_zs);
    struct pipe_framebuffer_state waiting = fb;
    waiting.zsbuf.texture = waiting_zs;
    p->set_framebuffer_state(p, &waiting);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && !c->frame_refused && c->last_fence);
    pipeline_roles(c);
    const unsigned waiting_drops = c->capacity[CAPACITY_DROP],
                   waiting_skips = c->capacity[CAPACITY_SKIP], waiting_submits = frame_submits;
    pipeline_alloc_fail = 0;
    p->set_framebuffer_state(p, &(struct pipe_framebuffer_state){0});
    CHECK(!c->error && c->frame && c->frame_refused && c->framebuffer_pending &&
          c->capacity[CAPACITY_DROP] == waiting_drops);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    pipeline_alloc_fail = -1;
    CHECK(!c->error && !c->framebuffer_pending && !c->slice && !c->fb.nr_cbufs && !c->frame &&
          c->capacity[CAPACITY_DROP] == waiting_drops + 1u &&
          c->capacity[CAPACITY_SKIP] == waiting_skips && frame_submits == waiting_submits);
    pipe_resource_reference(&waiting_zs, NULL);
    puts("framebuffer change waiting on a frame refused before its submit: the next clear binds");
    /* The same wait, but the next operation's flush submits the frame (the wait for the context's
     * jobs ends the refusal) and SUBMIT refuses the slice's raw job, at its submit and after the
     * reclaim: nothing was dropped, so no second flush tries the raw job again; the operation is
     * skipped by name and the change waits. With room the next operation resolves the slice and
     * binds the change. */
    struct pipe_resource *raw_zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(raw_zs);
    struct pipe_framebuffer_state raw = fb;
    raw.zsbuf.texture = raw_zs;
    p->set_framebuffer_state(p, &raw);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && c->last_fence);
    pipeline_roles(c);
    pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done = 0;
    pipeline_alloc_fail = 0;
    pipeline_alloc_retire = true;
    p->set_framebuffer_state(p, &(struct pipe_framebuffer_state){0});
    CHECK(!c->error && c->frame && c->frame_refused && c->framebuffer_pending);
    const unsigned raw_drops = c->capacity[CAPACITY_DROP], raw_skips = c->capacity[CAPACITY_SKIP],
                   raw_copies = copy_calls;
    submit_refuse_after = frame_submits + 1u;
    submit_refuse_errno = ENOSPC;
    submit_refusals = 8;
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    pipeline_alloc_retire = false;
    CHECK(!c->error && !c->frame && c->slice && c->framebuffer_pending && pipeline_alloc_fail < 0 &&
          pipeline_stage_jobs == 1 && !pipeline_raw_jobs && submit_refusals == 6 &&
          c->capacity[CAPACITY_DROP] == raw_drops && c->capacity[CAPACITY_SKIP] == raw_skips + 1u);
    submit_refusals = 0;
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    CHECK(!c->error && !c->framebuffer_pending && !c->fb.nr_cbufs && !c->slice &&
          pipeline_raw_done == 1 && copy_calls == raw_copies + 1u &&
          c->capacity[CAPACITY_SKIP] == raw_skips + 1u);
    pipe_resource_reference(&raw_zs, NULL);
    puts("that wait with the frame submitted and its raw job refused: skipped once, then bound");
    /* That wait with a clear held for another target, which a write then maps: the refused
     * change cannot render the clear first, so the clear is dropped and counted; the written
     * texel survives the later flush (a clear landing after it would erase it) */
    engine_alloc = false;
    struct pipe_resource *cleared = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 8, 8, 0,
                                             PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    engine_alloc = true;
    struct pipe_resource *held_zs =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(cleared && held_zs);
    const struct pipe_framebuffer_state on_cleared = {
        .width = 8,
        .height = 8,
        .nr_cbufs = 1,
        .cbufs = {{.texture = cleared, .format = cleared->format}}};
    struct pipe_framebuffer_state held = fb;
    held.zsbuf.texture = held_zs;
    p->set_framebuffer_state(p, &on_cleared);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->set_framebuffer_state(p, &held);
    CHECK(!c->error && c->pending_clears == 1);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && c->last_fence && c->pending_clears == 1);
    pipeline_roles(c);
    pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done = 0;
    pipeline_alloc_fail = 0;
    pipeline_alloc_retire = true;
    p->set_framebuffer_state(p, &(struct pipe_framebuffer_state){0});
    CHECK(!c->error && c->frame && c->frame_refused && c->framebuffer_pending &&
          c->pending_clears == 1);
    const unsigned held_drops = c->capacity[CAPACITY_DROP];
    submit_refuse_after = frame_submits + 1u;
    submit_refuse_errno = ENOSPC;
    submit_refusals = 8;
    struct pipe_transfer *written = NULL;
    const struct pipe_box texel = {.width = 1, .height = 1, .depth = 1};
    uint32_t *map = p->texture_map(p, cleared, 0, PIPE_MAP_WRITE, &texel, &written);
    pipeline_alloc_retire = false;
    CHECK(map && written && !c->error && c->framebuffer_pending && !c->pending_clears &&
          c->capacity[CAPACITY_DROP] > held_drops);
    *map = 0xff00ff00u;
    p->texture_unmap(p, written);
    submit_refusals = 0;
    p->flush(p, NULL, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->framebuffer_pending && !c->pending_clears);
    written = NULL;
    map = p->texture_map(p, cleared, 0, PIPE_MAP_READ, &texel, &written);
    CHECK(map && written && *map == 0xff00ff00u);
    p->texture_unmap(p, written);
    pipe_resource_reference(&held_zs, NULL);
    pipe_resource_reference(&cleared, NULL);
    puts("that wait with a clear held for a mapped target: the clear is counted, the write stays");
    /* After a job that still holds a deleted depth attachment (its handle closes only when a reap
     * finds the job done, and the job runs until the context's wait), a refusal that lasts until
     * that close. A slice frame whose new attachment's first storage is refused: kept at the
     * first refusal; at the second the flush retires and reaps the context's jobs, and the
     * storage acquired once more lets the frame be submitted. Refused by SUBMIT instead: the
     * retire and reap before its one more submit let it be queued. Neither is dropped or kept. */
    for (unsigned retry = 0; retry < 2; retry++) {
        struct pipe_resource *held_zs =
            cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
        struct pipe_resource *next_zs =
            cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
        CHECK(held_zs && next_zs);
        struct pipe_framebuffer_state held = fb;
        held.zsbuf.texture = held_zs;
        p->set_framebuffer_state(p, &held);
        p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 0.5, 0);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
        pipeline_roles(c);
        job_pending_next = true;
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->frame && !c->slice && c->last_fence && !job_pending_next);
        held.zsbuf.texture = next_zs;
        p->set_framebuffer_state(p, &held);
        p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 0.5, 0);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
        CHECK(!c->error && c->frame && c->slice);
        pipeline_roles(c);
        const unsigned held_drops = c->capacity[CAPACITY_DROP], held_submits = frame_submits;
        if (!retry) {
            pipeline_alloc_fail = 0;
            CHECK(poulsback_context_flush_frame(c) == -ENOSPC);
            CHECK(!c->error && c->frame && c->frame_refused && frame_submits == held_submits);
        } else {
            submit_refuse_after = frame_submits;
            submit_refuse_errno = ENOSPC;
            submit_refusals = 8;
        }
        const unsigned held_live = engine_live + multi_live;
        pipe_resource_reference(&held_zs, NULL);
        CHECK(engine_live + multi_live == held_live);
        pipeline_alloc_close = true;
        p->flush(p, NULL, 0);
        pipeline_alloc_close = false;
        pipeline_alloc_fail = -1;
        submit_refusals = 0;
        CHECK(!c->error && !c->frame && !c->slice && c->capacity[CAPACITY_DROP] == held_drops &&
              frame_submits > held_submits && engine_live + multi_live < held_live);
        pipe_resource_reference(&next_zs, NULL);
    }
    puts("refusal until a finished job's deleted attachment closes: the retry's reap frees it");
    /* After a job that runs until the context's next wait, the reap right after a reclaim's wait
     * reads that job. A frame dropped for capacity before its SUBMIT reclaims for the next frame:
     * a reap there that cannot read the job's fence (EIO: the GPU state is unknown) holds the
     * render and stops the context at that flush, before the pipe flush's own reap would. */
    p->set_framebuffer_state(p, &fb);
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 0.5, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    pipeline_roles(c);
    job_pending_next = true;
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && !c->slice && c->last_fence && !job_pending_next);
    const unsigned unread_live = engine_live + multi_live;
    const pid_t unread = fork();
    CHECK(unread >= 0);
    if (!unread) {
        struct pipe_resource *flat = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 8, 8, 0,
                                              PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
        struct pipe_resource *flat_zs =
            cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
        const struct pipe_framebuffer_state plain = {
            .width = 8,
            .height = 8,
            .nr_cbufs = 1,
            .cbufs = {{.texture = flat, .format = flat->format}},
            .zsbuf = {.texture = flat_zs, .format = flat_zs->format}};
        p->set_framebuffer_state(p, &plain);
        p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 0.5, 0);
        CHECK(!c->error && c->frame && !c->slice);
        const unsigned drops = c->capacity[CAPACITY_DROP], submits = frame_submits;
        pipeline_alloc_fail = 0;
        wait_query_errno = EIO;
        CHECK(poulsback_context_flush_frame(c) == -EIO);
        CHECK(c->error == -EIO && !c->frame && !query_errno &&
              c->capacity[CAPACITY_DROP] == drops + 1u && frame_submits == submits &&
              poulsback_ws_render_error(c->render) == -EIO);
        _exit(0);
    }
    int unread_status;
    CHECK(waitpid(unread, &unread_status, 0) == unread && WIFEXITED(unread_status) &&
          !WEXITSTATUS(unread_status));
    puts("a dropped frame's reclaim that cannot read a finished job stops the context");
    /* poulsback_context_reclaim, a clear's or draw's one retry, also reaps after its wait. A reap
     * that reads the job as still running (its fence query interrupted, EINTR) is no error: the
     * clear refused until that wait is retried once and kept, and the pipe flush reaps the job. */
    const unsigned running_skips = c->capacity[CAPACITY_SKIP],
                   running_reclaims = c->capacity[CAPACITY_RECLAIM];
    pipeline_alloc_fail = 0;
    pipeline_alloc_retire = true;
    wait_query_errno = EINTR;
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    pipeline_alloc_retire = false;
    CHECK(!c->error && c->frame && c->slice && pipeline_alloc_fail < 0 && !query_errno &&
          c->capacity[CAPACITY_SKIP] == running_skips &&
          c->capacity[CAPACITY_RECLAIM] == running_reclaims + 1u);
    pipeline_roles(c);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && !c->slice && engine_live + multi_live < unread_live);
    puts("a clear's reclaim reaps after its wait; a reap that finds the job running is no error");
    /* A context destroyed with the frame its first refusal before the submit kept (another
     * depth attachment's first storage): the frame ends with it, counted as a dropped frame. */
    struct pipe_resource *fresh =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 8, 8, 0, PIPE_BIND_DEPTH_STENCIL);
    CHECK(fresh);
    struct pipe_framebuffer_state last = fb;
    last.zsbuf.texture = fresh;
    p->set_framebuffer_state(p, &last);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &part, &grey, 1.0, 0);
    CHECK(!c->error && c->frame && c->slice && !c->frame_refused);
    char said[512], counted[64];
    snprintf(counted, sizeof(counted), ", %u frames dropped,", c->capacity[CAPACITY_DROP] + 1u);
    pipe_resource_reference(&volume, NULL);
    pipe_resource_reference(&zs, NULL);
    pipe_resource_reference(&flat, NULL);
    pipe_resource_reference(&fresh, NULL);
    pipeline_alloc_fail = 0;
    err_begin();
    p->destroy(p);
    err_end(said, sizeof(said));
    pipeline_alloc_fail = -1;
    CHECK(strstr(said, counted));
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    copy_calls = copies;
    puts("slice frame refused before its submit: kept once, then given up; queries answer; "
         "a destroy counts it");
}

/* The fence system calls a job costs: four jobs run at
 * once, as a lava frame's do, and each is followed by its own flush and REAPS empty flushes,
 * every one of which reaps the context's jobs (as a buffer write or creation does). Each job
 * exports one sync-file and closes it once, at the context's destroy (the slot's reference);
 * while the jobs run, a reap polls them once together and asks no status (the engine's ring asks
 * its oldest job's once at each of the three wraps that grow it to four frame slots), and their
 * completion is asked once a job, at the first reap after they end. */
static void fence_syscalls(int fd)
{
    enum { JOBS = 4, REAPS = 4 };
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-fence-syscalls", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *colour = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    engine_alloc = true;
    const struct pipe_framebuffer_state fb = {
        .width = 64,
        .height = 64,
        .nr_cbufs = 1,
        .cbufs = {{.texture = colour, .format = colour->format}}};
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state quad = {.minx = 0, .miny = 0, .maxx = 16, .maxy = 16};
    p->set_framebuffer_state(p, &fb);
    jobs_run = true;
    const unsigned exports = fence_exports, queries = fence_queries, polls = fence_polls,
                   fence_closed = fence_closes;
    for (unsigned job = 0; job < JOBS; job++) {
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
        for (unsigned reap = 0; reap <= REAPS; reap++)
            p->flush(p, NULL, 0);
        CHECK(!c->error && !c->frame && frame_submits == previous + job + 1 && reserved_count);
    }
    const unsigned running[3] = {fence_exports - exports, fence_queries - queries,
                                 fence_polls - polls};
    jobs_finish();
    p->flush(p, NULL, 0);
    const unsigned ended[2] = {fence_queries - queries, fence_polls - polls};
    jobs_run = false;
    p->set_framebuffer_state(p, &empty);
    pipe_resource_reference(&colour, NULL);
    p->destroy(p);
    const unsigned closed = fence_closes - fence_closed;
    printf("fence syscalls for %u jobs, %u reaps each: %u SUBMIT, %u exports, %u closes; "
           "running %u FILE_INFO, %u polls; after the end %u FILE_INFO, %u polls\n",
           JOBS, REAPS + 1, frame_submits - previous, running[0], closed, running[1], running[2],
           ended[0] - running[1], ended[1] - running[2]);
    /* while the jobs run: no status query but the ring's three growth probes, one poll a reap;
     * after the end one query a job and one poll */
    CHECK(running[0] == JOBS && closed == JOBS && running[1] == JOBS - 1u &&
          running[2] == JOBS * (REAPS + 1));
    CHECK(ended[0] - running[1] == JOBS && ended[1] - running[2] == 1);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

static void count_reset(void *data, enum pipe_reset_status status)
{
    CHECK(status == PIPE_UNKNOWN_CONTEXT_RESET);
    ++*(unsigned *)data;
}
/* Two jobs, and the GPU is lost. FLUSH: the context's own reap is the first to read a failed fence,
 * and it counts the loss: the context stops, its reset callback fires once, and another context's
 * status reports the loss. TEARDOWN: the render's teardown is the first instead. It counts nothing,
 * as a context made before it would report the loss of a context it replaced. ANOTHER: the context
 * has read the loss from its older job, and a context created since reaps the newer one: that is
 * the same loss, which the new context does not report. MAP: as ANOTHER, but the loss was read by
 * the wait of a CPU map, which stops no context; the context has reported the reset. UNCOUNTED: the
 * context stopped with an -EIO that counted no loss, so its failed job, reaped by another context,
 * does count and the context reports the reset. A child, which exits with the failed jobs' owners
 * held. */
enum loss_reader {
    LOSS_FLUSH,
    LOSS_TEARDOWN,
    LOSS_ANOTHER,
    LOSS_MAP,
    LOSS_UNCOUNTED,
    LOSS_READERS
};
/* The jobs fail during the wait. */
static bool lost_in_wait(struct pipe_screen *screen, struct pipe_context *context,
                         struct pipe_fence_handle *fence, uint64_t timeout)
{
    kms_fence_status = -EIO;
    return pipeline_fence_finish(screen, context, fence, timeout);
}
static void reaped_loss(int fd, enum loss_reader reader)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-reaped-loss", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *colour = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    engine_alloc = true;
    const struct pipe_framebuffer_state fb = {
        .width = 64,
        .height = 64,
        .nr_cbufs = 1,
        .cbufs = {{.texture = colour, .format = colour->format}}};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    unsigned resets = 0;
    const struct pipe_device_reset_callback callback = {.data = &resets, .reset = count_reset};
    struct poulsback_lost_view other;
    p->set_device_reset_callback(p, &callback);
    p->set_framebuffer_state(p, &fb);
    jobs_run = true;
    struct pipe_fence_handle *older = NULL;
    for (unsigned job = 0; job < 2; job++) {
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->flush(p, job ? NULL : &older, 0);
    }
    CHECK(!c->error && !c->frame && reserved_count && older);
    if (reader == LOSS_MAP) {
        const struct pipe_box pixels = {.width = 4, .height = 1, .depth = 1};
        struct pipe_transfer *transfer = NULL;
        screen.fence_finish = lost_in_wait;
        CHECK(!p->texture_map(p, colour, 0, PIPE_MAP_READ, &pixels, &transfer) && !transfer);
        CHECK(kms_fence_status == -EIO && !c->error && !resets);
        CHECK(!poulsback_ws_render_error(c->render)); /* the reap has not read the job yet */
        CHECK(p->get_device_reset_status(p) == PIPE_UNKNOWN_CONTEXT_RESET);
    } else {
        jobs_finish();
        kms_fence_status = -EIO;
    }
    if (reader == LOSS_UNCOUNTED) {
        poulsback_context_fail_at(c, -EIO, __func__, __LINE__);
        CHECK(c->error == -EIO && !resets);
    }
    if (reader == LOSS_ANOTHER) {
        p->fence_server_sync(p, older, 0);
        CHECK(c->error == -EIO && resets == 1 && !poulsback_ws_render_error(c->render));
    }
    poulsback_lost_view_init(&other);
    if (reader >= LOSS_ANOTHER) {
        const struct pipe_resource t = {.target = PIPE_BUFFER,
                                        .format = PIPE_FORMAT_R8_UNORM,
                                        .width0 = 4096,
                                        .height0 = 1,
                                        .depth0 = 1,
                                        .array_size = 1};
        CHECK(screen.resource_create(&screen, &t));
        CHECK(poulsback_ws_render_error(c->render) == -EIO); /* the creation has reaped the job */
        if (reader == LOSS_UNCOUNTED)
            CHECK(p->get_device_reset_status(p) == PIPE_UNKNOWN_CONTEXT_RESET);
        else
            CHECK(poulsback_lost_status(&other) == PIPE_NO_RESET);
    } else if (reader == LOSS_FLUSH) {
        p->flush(p, NULL, 0);
        CHECK(c->error == -EIO && resets == 1);
        CHECK(p->get_device_reset_status(p) == PIPE_NO_RESET); /* the callback has reported it */
        CHECK(poulsback_lost_status(&other) == PIPE_UNKNOWN_CONTEXT_RESET);
        p->flush(p, NULL, 0);
        CHECK(resets == 1);
    } else {
        CHECK(poulsback_ws_render_destroy(c->render) == -EIO && !resets);
        CHECK(poulsback_lost_status(&other) == PIPE_NO_RESET);
    }
}

/* A window's depth attachment while a job of its frame runs (st's glDrawPixels of stencil maps
 * the planes READ|WRITE, after the colour part it flushes): a job that has the attachment is
 * waited for through the attachment's fence; a Z-free job (docs/internals/mesa/frames.md#z-free-frames) has
 * the scratch in its place and neither lists nor fences the attachment, so the map is given
 * while that job runs, as it is for a Z-free job SUBMIT refused once for capacity and took at
 * the resubmission, and the planes' BO closes with the resource while such a job runs. A
 * Z-free part SUBMIT rejects (EINVAL) holds nothing, and the part after it has its attachment.
 * HOLD (a child, which exits with the render's owners held): SUBMIT's EFAULT leaves the last
 * job's publication unknown. 1: a Z-free job's attachment is not held, its planes map and their
 * BO closes with the resource. 2: a job that has its attachment holds it, the map is refused
 * and the BO stays. */
static void zfree_depth_map(int fd, unsigned hold)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-zfree-map", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    /* the window's buffers and the attachment's planes are resource BOs */
    engine_alloc = false;
    struct pipe_resource *colour = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 160, 160, 0,
                                            PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *zs =
        cpu_make(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, 160, 160, 0, PIPE_BIND_DEPTH_STENCIL);
    struct poulsback_ws_depth *planes = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_depth_acquire(zs, c->render, &planes));
    CHECK(!poulsback_ws_depth_gpu(planes, &job_watch, &address) && job_watch >= MULTI_HANDLE);
    CHECK(!poulsback_ws_depth_unref(planes));
    engine_alloc = true;
    const struct pipe_framebuffer_state fb = {
        .width = 160,
        .height = 160,
        .nr_cbufs = 1,
        .cbufs = {{.texture = colour, .format = colour->format}},
        .zsbuf = {.texture = zs, .format = zs->format}};
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    const struct pipe_scissor_state quad = {.minx = 0, .miny = 144, .maxx = 16, .maxy = 160};
    const struct pipe_box box = {.x = 0, .y = 144, .width = 16, .height = 16, .depth = 1};
    struct pipe_transfer *t = NULL;
    uint32_t *map;
    unsigned jobs = frame_submits;
    p->set_framebuffer_state(p, &fb);
    job_scratch = 0;
    jobs_run = true;
    /* round 0: the first colour part asks Z-free with the scratch unsized and keeps its
     * attachment, so the map waits for its job; the frame after it sizes the scratch.
     * round 1: the part is taken, and the map does not wait. round 2: the same after one
     * capacity refusal of its SUBMIT, which the context resubmits. */
    for (unsigned round = 0; round < 3; round++) {
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
        CHECK(!c->error && c->frame);
        if (round == 2) {
            submit_refuse_after = frame_submits;
            submit_refuse_errno = ENOSPC;
            submit_refusals = 1;
        }
        map = p->texture_map(p, zs, 0, PIPE_MAP_READ_WRITE, &box, &t);
        CHECK(!c->error && !c->frame && frame_submits == ++jobs && !submit_refusals);
        CHECK(map && t && t->stride >= 16u * 4u);
        /* a wait ends the running jobs: the attachment's own job is done, and the Z-free job,
         * which holds the colour buffer and the scratch, still runs */
        CHECK(job_listed == !round && reserved_count == (round ? 2u : 0u) &&
              is_reserved(job_scratch) == !!round);
        map[0] = (map[0] & 0xffffffu) | (0x81u + round) << 24;
        p->texture_unmap(p, t);
        jobs_finish();
        map = p->texture_map(p, zs, 0, PIPE_MAP_READ, &box, &t);
        CHECK(map && t && map[0] >> 24 == 0x81u + round);
        p->texture_unmap(p, t);
        if (!round) {
            CHECK(!job_scratch);
            p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 1.0, 0);
            p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
            p->flush(p, NULL, 0);
            CHECK(!c->error && !c->frame && frame_submits == ++jobs && job_listed && job_scratch &&
                  !is_reserved(job_scratch));
            jobs_finish();
        }
    }
    const unsigned live = multi_live;
    if (hold) {
        /* the next part's job: Z-free, or with its attachment after a depth clear */
        if (hold == 2)
            p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 1.0, 0);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
        submit_refuse_after = frame_submits;
        submit_refuse_errno = EFAULT;
        submit_refusals = 1;
        map = p->texture_map(p, zs, 0, PIPE_MAP_READ_WRITE, &box, &t);
        CHECK(!submit_refusals && frame_submits == jobs &&
              poulsback_ws_render_error(c->render) == -EFAULT);
        CHECK(poulsback_ws_depth_ref(planes) == (hold == 2 ? -EFAULT : 0));
        if (hold == 2) {
            CHECK(!map);
        } else {
            CHECK(map && !poulsback_ws_depth_unref(planes));
            p->texture_unmap(p, t);
        }
        /* The held context keeps its own references to the attachment for good, through its
         * destroy too. Dropped in its place, what is left is the job's: nothing of a Z-free
         * job's attachment, whose BO closes; the reference that keeps the other's BO. */
        const int32_t references = zs->reference.count;
        p->destroy(p);
        CHECK(references > 1 && zs->reference.count == references);
        for (int32_t n = references; n > 1; n--) {
            struct pipe_resource *kept = zs;
            pipe_resource_reference(&kept, NULL);
        }
        pipe_resource_reference(&zs, NULL);
        CHECK(multi_live == (hold == 2 ? live : live - 1u));
        return;
    }
    /* SUBMIT's own EINVAL drops the Z-free part: no job holds or fences anything, and the
     * part after it, which clears depth, has its attachment and is waited for */
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
    submit_refuse_after = frame_submits;
    submit_refuse_errno = EINVAL;
    submit_refusals = 1;
    map = p->texture_map(p, zs, 0, PIPE_MAP_READ_WRITE, &box, &t);
    CHECK(!c->error && !c->frame && frame_submits == jobs && !submit_refusals);
    CHECK(map && t && !reserved_count && map[0] >> 24 == 0x83u);
    p->texture_unmap(p, t);
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTH, 0xf, 0, NULL, &grey, 1.0, 0);
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
    map = p->texture_map(p, zs, 0, PIPE_MAP_READ_WRITE, &box, &t);
    CHECK(!c->error && !c->frame && frame_submits == ++jobs);
    CHECK(map && t && job_listed && !reserved_count);
    p->texture_unmap(p, t);
    /* the planes go with their resource while a Z-free job runs */
    p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, &quad, &grey, 1.0, 0);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->frame && frame_submits == ++jobs && !job_listed);
    p->set_framebuffer_state(p, &empty);
    pipe_resource_reference(&zs, NULL);
    CHECK(multi_live == live - 1u && reserved_count == 2 && is_reserved(job_scratch));
    jobs_finish();
    jobs_run = false;
    job_watch = job_scratch = 0;
    pipe_resource_reference(&colour, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
    puts("Z-free depth map: the attachment's map, release and hold are its own jobs' only");
}

/* an allocation of the flush is refused before the frame reaches its submit */
static bool pipeline_alloc_refusal;
/* whether an operation, not a flush, follows the kept frame's refusal */
static bool pipeline_operation;
/* with it: SUBMIT still refuses the kept job when the operation comes */
static bool pipeline_operation_refused;
static bool pipeline_split_refusal; /* the split's own job is refused for capacity once */
/* with pipeline_operation_refused: the operation is a query's begin that finds every counter
 * of the kept frame taken */
static bool pipeline_query_begin;
/* a framebuffer change, not a flush, meets the frame's refusal; an operation follows it while
 * SUBMIT still refuses */
static bool pipeline_pending_refused;
int __real_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *job)
{
    const int refusal = pipeline_end_error;
    pipeline_end_error = 0;
    if (!pipeline_writer)
        pipeline_writer = w;
    pipeline_ends += w == pipeline_writer;
    return refusal ? refusal : __real_poulsback_frame_end(w, target, depth, job);
}
/* The actual context path prepares and submits its three jobs. Fake ioctls inspect
 * each emitted BO role and inject a refusal at the real publication boundary. With
 * PIPELINE_END_REFUSAL the frame's own job is refused at the writer's end instead. */
static bool pipeline_lost; /* fault 2 with the frame's own job lost: the retry's wait reads it */
static bool pipeline_failed_fence; /* the frame's own job is accepted with a failed fence */
static void slice_pipeline_case(int fd, unsigned size, unsigned level, unsigned layer,
                                unsigned fault, bool split, bool load)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen, .flush = pipeline_flush},
                                  .sample_mask = UINT_MAX};
    struct pipe_context foreign = {.screen = &screen};
    const struct pipe_resource description = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = size,
                                              .height0 = size,
                                              .depth0 = size,
                                              .array_size = 1,
                                              .last_level = size == 6     ? 2
                                                            : size == 8   ? 3
                                                            : size == 128 ? 1
                                                                          : 0,
                                              .bind =
                                                  PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    const unsigned old_frame_submits = frame_submits, old_copy_calls = copy_calls;
    multi_memory = memfd_create("poulsback-three-job", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    frame_submits = copy_calls = pipeline_stage_jobs = pipeline_raw_jobs = pipeline_raw_done =
        pipeline_raw_rows = 0;
    pipeline_frame_error = 0;
    pipeline_fail_job = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    poulsback_context_state_init(&c);
    poulsback_context_frame_init(&c);
    poulsback_resource_context_init(&foreign);
    struct pipe_resource *r = screen.resource_create(&screen, &description);
    CHECK(r);
    const struct pipe_framebuffer_state fb = {.width = u_minify(size, level),
                                              .height = u_minify(size, level),
                                              .nr_cbufs = 1,
                                              .cbufs = {{.texture = r,
                                                         .format = r->format,
                                                         .level = level,
                                                         .first_layer = (uint16_t)layer,
                                                         .last_layer = (uint16_t)layer}}};
    c.base.set_framebuffer_state(&c.base, &fb);
    CHECK(!c.error && c.fb.cbufs[0].texture == r);
    /* the storage that the binding moved the volume to */
    struct poulsback_ws_image *image = NULL;
    uint64_t address;
    CHECK(!poulsback_resource_image_acquire(r, &image));
    CHECK(!poulsback_ws_image_gpu(image, &pipeline_canonical, &address));
    CHECK(!poulsback_ws_image_unref(image));
    if (fault >= 8)
        pipeline_alloc_fail = (int)(fault - 8u);
    const char *const reason = fragment_refusal ? fragment_refusal
                               : words_refused  ? "a texture's image or words"
                                                : NULL;
    const int prepared = poulsback_context_ensure_frame(&c);
    if (reason)
        CHECK(prepared == -EOPNOTSUPP && !fragment_refusal && !words_refused && c.refusal &&
              !strcmp(c.refusal, reason));
    if (fault >= 8 || reason) {
        CHECK(reason || prepared == -ENOMEM || prepared == -ENOSPC);
        CHECK(!c.slice && !c.frame && !frame_submits && !copy_calls &&
              !poulsback_resource_slice_access(r, &foreign));
        pipeline_alloc_fail = -1;
        CHECK(!poulsback_ws_render_destroy(c.render));
        util_unreference_framebuffer_state(&c.fb);
        util_unreference_framebuffer_state(&c.bound_fb);
        pipe_resource_reference(&r, NULL);
        CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
              !context_live && !indices_live);
        slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
        CHECK(!close(multi_memory));
        multi_memory = -1;
        frame_submits = old_frame_submits;
        copy_calls = old_copy_calls;
        return;
    }
    CHECK(!prepared && c.slice && c.scene_target != r);
    CHECK(!poulsback_resource_image_acquire(c.scene_target, &image));
    CHECK(!poulsback_ws_image_gpu(image, &pipeline_staging, &address));
    CHECK(!poulsback_ws_image_unref(image));
    pipeline_scratch = MULTI_HANDLE + multi_next - 1u;
    CHECK(poulsback_resource_slice_access(r, &foreign) == -EBUSY);
    struct pipe_transfer *transfer = NULL;
    const struct pipe_box box = {.width = 1, .height = 1, .depth = 1};
    CHECK(!foreign.texture_map(&foreign, r, level, PIPE_MAP_READ, &box, &transfer) && !transfer);
    const union pipe_color_union color = {.f = {.25f, .5f, .75f, .125f}};
    struct pipe_query *query = c.base.create_query(&c.base, PIPE_QUERY_OCCLUSION_COUNTER, 0);
    CHECK(query && c.base.begin_query(&c.base, query));
    struct poulsback_query *active = c.query_active;
    CHECK(poulsback_context_query_counter(&c) == 1 && c.frame_query_mask == 1);
    if (load)
        CHECK(!poulsback_context_frame_start(&c));
    else
        c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
    CHECK(!c.error && c.frame_cleared);
    if (pipeline_failed_fence) {
        /* The job's outcome is unknown and no part of the slice is published: its destroy must keep
         * the staging image, the raw render and the volume's writer. */
        struct pipe_fence_handle *failed = poulsback_fence_create_failed(-EIO);
        const unsigned engines = engine_live, images = multi_live;
        CHECK(failed && poulsback_context_slice_submit(
                            &c, false, failed, POULSBACK_PUBLICATION_CONFIRMED, 0) == -EINVAL);
        CHECK(!c.last_fence && !pipeline_raw_jobs && !copy_calls);
        CHECK(poulsback_context_slice_destroy(&c) == -EBUSY && c.slice && engine_live == engines &&
              multi_live == images && poulsback_resource_slice_access(r, &foreign) == -EBUSY);
        return; /* Child retains unknown owners. */
    }
    if (split && pipeline_split_refusal) {
        /* A split's part cannot wait for a later flush, which would not begin its continuation:
         * refused also after the reclaim, it is dropped by name and the slice goes on with the
         * next part. */
        pipeline_split_refusal = false;
        submit_refuse_after = frame_submits;
        submit_refuse_errno = ENOSPC;
        submit_refusals = 2;
        CHECK(poulsback_context_split_frame(&c) == -ENOSPC && !submit_refusals && c.slice &&
              !c.frame && !c.error && c.capacity[CAPACITY_DROP] == 1 && !frame_submits &&
              !poulsback_ws_render_frame_kept(c.render));
        if (load)
            CHECK(!poulsback_context_frame_start(&c));
        else
            c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
        CHECK(!c.error && c.frame_cleared);
    }
    if (split) {
        CHECK(!poulsback_context_split_frame(&c) && c.slice);
        CHECK(pipeline_stage_jobs == 1 && !pipeline_raw_jobs && !copy_calls);
        CHECK(!poulsback_context_frame_start(&c));
    }
    /* the padded mip's texels in scratch rows of 2048, in bands of 2^17 texels: a 128^3 mip's
     * raw pass is 16 jobs of 64 rows, 64^3 two; fault 2 refuses the second where there is one */
    const unsigned side = util_next_power_of_two(u_minify(size, level)), n = side * side * side;
    const unsigned rows = n < 2048u ? 1u : n / 2048u, bands = n > 1u << 17 ? n >> 17 : 1u;
    if (fault == 1 || fault == 2 || fault == 4 || fault == 5) {
        pipeline_fail_job = frame_submits + (fault == 1 || fault == 4  ? 1u
                                             : bands > 1 && fault == 2 ? 3u
                                                                       : 2u);
        pipeline_frame_error = fault <= 2 ? ENOSPC : EFAULT;
    }
    copy_error = fault == 3 ? ENOSPC : fault == 6 ? EFAULT : 0;
    pipeline_export_error = fault == 7;
    /* a texture the frame samples: its hold, which names the texture's handle for the job */
    const struct pipe_resource held_description = {.target = PIPE_TEXTURE_2D,
                                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                   .width0 = 16,
                                                   .height0 = 16,
                                                   .depth0 = 1,
                                                   .array_size = 1,
                                                   .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *held_texture = screen.resource_create(&screen, &held_description);
    const uint32_t hold = c.frame_texture_count++;
    CHECK(held_texture && hold < POULSBACK_CONTEXT_FRAME_TEXTURES &&
          !poulsback_resource_image_acquire(held_texture, &c.frame_image[hold]));
    c.frame_depth[hold] = NULL;
    c.frame_texture[hold] = NULL;
    pipe_resource_reference(&c.frame_texture[hold], held_texture);
    const bool unended = pipeline_alloc_refusal;
    const bool given_up = pipeline_end_refusal || unended, operation = pipeline_operation;
    const bool still_refused = pipeline_operation_refused, pending = pipeline_pending_refused;
    const bool query_begin = pipeline_query_begin;
    pipeline_end_refusal = pipeline_alloc_refusal = pipeline_operation =
        pipeline_operation_refused = pipeline_pending_refused = pipeline_query_begin = false;
    pipeline_end_error = given_up && !unended ? -E2BIG : 0;
    /* the frame whose own job is refused has a draw of its own, a part of the target cleared */
    const struct pipe_scissor_state part = {.minx = 1, .miny = 1, .maxx = 5, .maxy = 4};
    const union pipe_color_union other = {.f = {1, 0, 1, 0}};
    if (fault == 1) {
        c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, &part, &other, 1.0, 0);
        CHECK(!c.error && poulsback_ws_render_draws(c.render));
    }
    pipeline_writer = NULL;
    pipeline_ends = 0;
    use_render = c.render;
    use_noted = 0;
    const struct pipe_framebuffer_state empty = {0};
    int e;
    if (pending) {
        /* the change's flush makes the frame's first submission: refused, the job is kept and
         * the change waits for it */
        c.base.set_framebuffer_state(&c.base, &empty);
        CHECK(c.framebuffer_pending && c.fb.cbufs[0].texture == r);
        e = -ENOSPC;
    } else {
        pipeline_alloc_fail = unended ? 0 : -1;
        if (pipeline_lost) {
            screen.fence_finish = depth_mip_lost_fence;
            poulsback_lost_view_init(&c.lost);
        }
        e = poulsback_context_flush_frame(&c);
        pipeline_alloc_fail = -1;
    }
    use_render = NULL;
    if (pipeline_lost) {
        CHECK(e == -EIO && c.slice && poulsback_resource_slice_access(r, &foreign) == -EIO);
        CHECK(poulsback_lost_status(&c.lost) == PIPE_UNKNOWN_CONTEXT_RESET);
        return; /* Child retains unknown owners. */
    }
    if (given_up) {
        /* A capacity refusal the engine does not resubmit, at the writer's end or (UNENDED) of
         * an allocation before the frame reaches its submit, asked for again after one reclaim:
         * the render has no frame left, so nothing names the texture and the hold is given back
         * at once. The frame is dropped by name, as any frame is that no room was found for, and
         * the slice, which no part was published for, ends with the next flush without a job; the
         * context goes on. */
        const unsigned ends = unended ? 0u : 1u;
        CHECK(e == (unended ? -ENOSPC : -E2BIG) && c.slice && !c.error && !pipeline_end_error &&
              !frame_submits);
        CHECK(!poulsback_ws_render_frame_kept(c.render) && !c.frame_texture_count &&
              p_atomic_read(&held_texture->reference.count) == 1);
        CHECK(!c.frame && c.capacity[CAPACITY_DROP] == 1 && pipeline_ends == ends &&
              c.capacity[CAPACITY_RECLAIM] == !ends);
        CHECK(!poulsback_context_flush_frame(&c) && !c.slice && !frame_submits && !copy_calls &&
              pipeline_ends == ends && !poulsback_resource_slice_access(r, &foreign));
        c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
        CHECK(!c.error && c.frame_cleared && c.slice);
        pipeline_roles(&c);
        e = poulsback_context_flush_frame(&c);
        CHECK(pipeline_ends == ends + 1u && c.capacity[CAPACITY_DROP] == 1);
    }
    if (fault >= 4) {
        CHECK(e && c.slice && poulsback_resource_slice_access(r, &foreign) == -EIO);
        /* the held slice keeps its raw render too */
        const unsigned engines = engine_live;
        CHECK(poulsback_context_slice_destroy(&c) && engine_live == engines && multi_live);
        return; /* Child retains unknown owners. */
    }
    if (fault) {
        CHECK(e == -ENOSPC && c.slice && !c.error);
        CHECK(poulsback_resource_slice_access(r, &foreign) == -EBUSY);
        /* The frame whose own job was refused keeps its texture holds with the job: a texture
         * deleted before the retry stays the handle the job names. A frame whose job was
         * published (the later jobs' refusals) has given them back. */
        if (fault == 1)
            CHECK(poulsback_ws_render_frame_kept(c.render) && c.frame_texture_count == hold + 1u &&
                  c.frame_texture[hold] == held_texture &&
                  p_atomic_read(&held_texture->reference.count) == 2);
        else
            CHECK(!c.frame_texture_count && p_atomic_read(&held_texture->reference.count) == 1);
        /* The frame whose own job was refused is kept, and its use record with it: the record
         * after the refusal is the one the refused job was decided from, and so is the retry's. */
        const struct poulsback_frame_use refused = use_submitted;
        struct poulsback_frame_use kept;
        poulsback_ws_render_frame_use(c.render, &kept);
        if (fault == 1) {
            /* the job went twice, the second time after the flush's reclaim */
            CHECK(c.frame && use_noted == 2 && refused.whole && use_same(&kept, &refused));
            use_render = c.render;
            use_noted = 0;
        }
        const unsigned before_stage = pipeline_stage_jobs, before_raw = pipeline_raw_jobs;
        if (pending && split) {
            /* The same with a published part: the dropped job leaves a slice to resolve, and
             * SUBMIT refuses its raw job too, at the submit and after the reclaim. That
             * operation is skipped by name and the change still waits; with room again the
             * next one resolves the slice from its published part, binds the new framebuffer
             * and goes on. */
            const unsigned skips = c.capacity[CAPACITY_SKIP];
            CHECK(fault == 1 && !operation);
            c.base.blit(&c.base, NULL);
            CHECK(c.framebuffer_pending && c.fb.cbufs[0].texture == r && !c.error && !c.frame &&
                  c.slice && c.capacity[CAPACITY_SKIP] == skips + 1u &&
                  c.capacity[CAPACITY_DROP] == 1 && pipeline_stage_jobs == before_stage + 1u &&
                  pipeline_raw_jobs == 2 && !pipeline_raw_done && !copy_calls);
            pipeline_fail_job = 0;
            pipeline_frame_error = 0;
            c.base.blit(&c.base, NULL);
            CHECK(!c.framebuffer_pending && !c.fb.nr_cbufs && !c.error && !c.slice &&
                  c.capacity[CAPACITY_SKIP] == skips + 1u && c.capacity[CAPACITY_DROP] == 1 &&
                  pipeline_raw_done == bands && copy_calls == 1);
        } else if (pending) {
            /* An operation after that change while SUBMIT still refuses: the kept job is
             * submitted once more and, refused again, dropped by name with its frame; its
             * slice, no part published, ends without a job, the new framebuffer is bound and
             * the operation is not skipped. */
            const unsigned skips = c.capacity[CAPACITY_SKIP];
            CHECK(fault == 1 && !operation);
            c.base.blit(&c.base, NULL);
            CHECK(!c.framebuffer_pending && !c.fb.nr_cbufs && !c.error && !c.frame && !c.slice &&
                  c.capacity[CAPACITY_SKIP] == skips && c.capacity[CAPACITY_DROP] == 1 &&
                  pipeline_stage_jobs == before_stage + 1u && !pipeline_raw_jobs && !copy_calls);
        }
        if (operation && still_refused) {
            /* An operation while SUBMIT still refuses: the kept job is submitted once more and,
             * refused again, dropped by name with its frame and its holds; the operation's draw
             * begins a frame of its own in the same slice. Nothing submits that job again: a
             * second operation makes no SUBMIT. */
            const unsigned drops = c.capacity[CAPACITY_DROP];
            CHECK(fault == 1 && pipeline_ends == 1);
            if (query_begin) {
                /* A query's begin is such an operation: with the kept frame's counters all
                 * taken it submits the job, and begins on the counters the dropped frame gave
                 * back. */
                CHECK(c.base.end_query(&c.base, query));
                c.frame_query_mask = 0xff;
                CHECK(c.base.begin_query(&c.base, query) && c.query_active == active && !c.frame &&
                      !c.frame_query_mask && !c.error && pipeline_stage_jobs == before_stage + 1u &&
                      c.capacity[CAPACITY_DROP] == drops + 1u);
            }
            c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, &part, &other, 1.0, 0);
            CHECK(!c.error && c.frame && c.slice && poulsback_ws_render_draws(c.render) &&
                  pipeline_ends == 1 && pipeline_stage_jobs == before_stage + 1u &&
                  c.capacity[CAPACITY_DROP] == drops + 1u && !pipeline_raw_done && !copy_calls);
            CHECK(use_noted && use_same(&use_submitted, &refused));
            CHECK(p_atomic_read(&held_texture->reference.count) == 1);
            c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, &part, &other, 1.0, 0);
            CHECK(!c.error && c.frame && pipeline_ends == 1 &&
                  pipeline_stage_jobs == before_stage + 1u &&
                  c.capacity[CAPACITY_DROP] == drops + 1u);
            pipeline_fail_job = 0;
            pipeline_frame_error = 0;
        } else if (operation) {
            /* An operation instead of a flush: the kept job is submitted first, as it was
             * ended, and the operation's draw begins a frame of its own in a slice of its own. */
            pipeline_fail_job = 0;
            pipeline_frame_error = 0;
            CHECK(fault == 1 && pipeline_ends == 1);
            c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, &part, &other, 1.0, 0);
            CHECK(!c.error && c.frame && c.slice && poulsback_ws_render_draws(c.render) &&
                  pipeline_ends == 1 && pipeline_stage_jobs == before_stage + 1u &&
                  pipeline_raw_done == bands && copy_calls == 1);
            pipeline_roles(&c);
            CHECK(use_noted && use_same(&use_submitted, &refused));
            /* the kept frame's hold went with its job; the new frame holds what it loads */
            CHECK(p_atomic_read(&held_texture->reference.count) == 1);
        }
        c.base.set_framebuffer_state(&c.base, &empty);
        CHECK((operation || pending || c.framebuffer_pending) && !c.error &&
              (operation || pending ? !c.fb.nr_cbufs : c.fb.cbufs[0].texture == r));
        /* the flush that the framebuffer change makes submits the kept job once more, as it
         * was ended (the render ends no other frame in its place); refused again, the job is
         * dropped by name with its frame and its holds, and the change waits for the slice */
        if (fault == 1)
            CHECK(pipeline_ends == (operation ? 2u : 1u) &&
                  (operation ||
                   (pipeline_stage_jobs == before_stage + 1u && !c.frame &&
                    c.capacity[CAPACITY_DROP] == 1 && !poulsback_ws_render_frame_kept(c.render) &&
                    !c.frame_texture_count && p_atomic_read(&held_texture->reference.count) == 1)));
        pipeline_fail_job = 0;
        pipeline_frame_error = copy_error = 0;
        /* Utility entry must apply B before any state-save operation. Even
         * an empty utility dispatch cannot preserve A as the desired binding. */
        c.base.blit(&c.base, NULL);
        CHECK(!c.framebuffer_pending && !c.fb.nr_cbufs && !c.error);
        if (fault == 1)
            CHECK(use_noted && use_same(&use_submitted, &refused) &&
                  pipeline_ends == (operation ? 2u : 1u));
        /* submitted or dropped, the job's holds are given back; nothing submitted it again */
        CHECK(!c.frame_texture_count && p_atomic_read(&held_texture->reference.count) == 1);
        if (fault == 1 && !operation)
            CHECK(pipeline_stage_jobs == before_stage + 1u && c.capacity[CAPACITY_DROP] == 1);
        use_render = NULL;
        c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
        CHECK(!c.frame && !c.slice && !c.error);
        c.base.set_framebuffer_state(&c.base, &fb);
        if (fault == 3)
            CHECK(pipeline_stage_jobs == before_stage && pipeline_raw_jobs == before_raw);
        if (fault == 2)
            CHECK(pipeline_stage_jobs == before_stage &&
                  before_raw == (bands > 1 ? 3u : 2u)); /* the refused band, tried twice */
    } else {
        CHECK(!e && !c.frame_texture_count && p_atomic_read(&held_texture->reference.count) == 1);
    }
    pipe_resource_reference(&held_texture, NULL);
    CHECK(!c.slice && !c.frame && !c.error && !poulsback_resource_slice_access(r, &foreign));
    /* three more slice batches: two sampled, one mapped */
    const bool sampled = !fault && load && size == 8 && !level && layer == 7;
    if (sampled) {
        CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
        void *sampler = NULL;
        const struct pipe_sampler_state nearest = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE};
        CHECK(!poulsback_sampler_state_create(c.samplers, &nearest, &sampler));
        CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &sampler));
        const struct pipe_sampler_view descriptor = {.target = PIPE_TEXTURE_3D,
                                                     .format = r->format,
                                                     .swizzle_r = PIPE_SWIZZLE_X,
                                                     .swizzle_g = PIPE_SWIZZLE_Y,
                                                     .swizzle_b = PIPE_SWIZZLE_Z,
                                                     .swizzle_a = PIPE_SWIZZLE_W};
        struct pipe_sampler_view *view = NULL;
        CHECK(!poulsback_sampler_view_create(c.samplers, r, &descriptor, &view));
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
        for (unsigned cached = 0; cached < 2; cached++) {
            c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
            CHECK(c.slice && !c.error);
            pipeline_roles(&c);
            struct poulsback_fragment_texture texture[SGX535_FS_MAX_SAMPLERS];
            struct poulsback_texture_capture capture = {0};
            const char *why = NULL;
            CHECK(!poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, texture, &why,
                                                      &capture));
            CHECK(!c.slice && !c.error && !poulsback_context_texture_capture_release(&capture));
        }
        c.base.clear(&c.base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xff, NULL, &color, 1.0, 0);
        CHECK(c.slice && !c.error);
        pipeline_roles(&c);
        void *mapped = c.base.texture_map(&c.base, r, level, PIPE_MAP_READ, &box, &transfer);
        CHECK(mapped && transfer && !c.slice && !c.error);
        c.base.texture_unmap(&c.base, transfer);
        CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
        pipe_sampler_view_reference(&view, NULL);
        CHECK(!poulsback_sampler_state_delete(c.samplers, sampler));
        poulsback_context_texture_units_release(&c);
        CHECK(!poulsback_sampler_bank_close(c.samplers) &&
              !poulsback_sampler_bank_destroy(c.samplers));
    }
    CHECK(c.fb.cbufs[0].texture == r && c.fb.cbufs[0].level == level &&
          c.fb.cbufs[0].first_layer == layer && !c.query_paused && !c.frame_query_mask);
    /* a frame dropped before its submit took no query slot */
    CHECK(c.query_active == active && c.query_next == (unended ? 0u : 1u));
    CHECK(c.base.end_query(&c.base, query));
    union pipe_query_result result;
    CHECK(c.base.get_query_result(&c.base, query, true, &result) && !result.u64);
    c.base.destroy_query(&c.base, query);
    poulsback_context_query_destroy(&c);
    /* the frame whose own job was refused twice was dropped: its slice made no raw or copy job
     * unless a part of it was published before */
    const bool dropped = fault == 1 && !operation && !(pending && split);
    CHECK(pipeline_stage_jobs >= (split ? 2u : 1u) && (copy_calls || dropped));
    /* each batch queued every band once, a refused one too, after its retry; together the bands
     * cover the scratch's rows */
    const unsigned batches = sampled ? 4u : dropped ? 0u : operation && !still_refused ? 2u : 1u;
    CHECK(pipeline_raw_done == bands * batches && pipeline_raw_rows == rows * batches);
    CHECK(!poulsback_ws_render_destroy(c.render));
    c.render = NULL;
    util_unreference_framebuffer_state(&c.fb);
    util_unreference_framebuffer_state(&c.bound_fb);
    poulsback_fragment_destroy(c.load_fragment);
    poulsback_fence_reference(&c.last_fence, NULL);
    pipe_resource_reference(&r, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain));
    CHECK(!multi_live && !engine_live && !context_live && !indices_live);
    slice_pipeline = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = old_frame_submits;
    copy_calls = old_copy_calls;
}

static void slice_pipeline_fixture(int fd)
{
    slice_pipeline_case(fd, 1, 0, 0, 0, false, true);
    slice_pipeline_case(fd, 128, 0, 127, 0, true, true);
    slice_pipeline_case(fd, 128, 0, 127, 2, false, false);
    slice_pipeline_case(fd, 128, 1, 31, 0, false, false);
    /* a framebuffer change waits for a slice with a published part whose jobs SUBMIT refuses */
    pipeline_pending_refused = true;
    slice_pipeline_case(fd, 8, 0, 4, 1, true, false);
    for (unsigned size = 6; size <= 8; size += 2)
        for (unsigned level = 0; level <= (size == 6 ? 2u : 3u); level++)
            for (unsigned pass = 0; pass < 3; pass++) {
                const unsigned depth = u_minify(size, level);
                const unsigned layer = pass == 0 ? 0 : pass == 1 ? depth / 2 : depth - 1;
                slice_pipeline_case(fd, size, level, layer, 0, pass == 1, pass == 2);
            }
    for (unsigned fault = 1; fault <= 9; fault++) {
        if (fault <= 3) {
            slice_pipeline_case(fd, 8, 0, 4, fault, false, false);
            continue;
        }
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            pipeline_lost = fault == 8;
            pipeline_failed_fence = fault == 9;
            slice_pipeline_case(fd, 8, 0, 4, fault >= 8 ? 2 : fault, false, false);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    for (unsigned allocation = 0; allocation < 12; allocation++)
        slice_pipeline_case(fd, 8, 0, 4, 8u + allocation, false, false);
    for (unsigned load = 0; load < 2; load++) {
        pipeline_end_refusal = true;
        slice_pipeline_case(fd, 8, 0, 4, 0, false, load);
        slice_pipeline_case(fd, 8, 0, 4, 1, false, load);
        pipeline_operation = true;
        slice_pipeline_case(fd, 8, 0, 4, 1, false, load);
        pipeline_operation = pipeline_operation_refused = true;
        slice_pipeline_case(fd, 8, 0, 4, 1, false, load);
        pipeline_operation = pipeline_operation_refused = pipeline_query_begin = true;
        slice_pipeline_case(fd, 8, 0, 4, 1, false, load);
        pipeline_split_refusal = true;
        slice_pipeline_case(fd, 8, 0, 4, 0, true, load);
        pipeline_pending_refused = true;
        slice_pipeline_case(fd, 8, 0, 4, 1, false, load);
    }
    /* a frame of clears alone: the storage its flush makes for the inert object is refused */
    pipeline_alloc_refusal = true;
    slice_pipeline_case(fd, 8, 0, 4, 0, false, false);
    /* a slice whose copy back has no program, or no texture, is refused with that one's reason */
    fragment_refusal = "a refused band program";
    slice_pipeline_case(fd, 8, 0, 4, 0, false, false);
    words_refused = true;
    slice_pipeline_case(fd, 8, 0, 4, 0, false, false);
    puts(
        "slice pipeline: real three-job frame path, POT/NPOT mips/slices/load/split, refusal retry and HOLD");
}

/* The wait for the scanout fixture's copy job, which then is done or has failed. */
static unsigned kms_job_waits;
static bool kms_job_fails; /* the job failed after its submission (a fault, a timeout) */
static bool kms_job_finish(struct pipe_screen *screen, struct pipe_context *context,
                           struct pipe_fence_handle *fence, uint64_t timeout)
{
    int status = 0;
    (void)screen, (void)context;
    CHECK(timeout == OS_TIMEOUT_INFINITE && slot_pending);
    slot_pending = false;
    kms_job_waits++;
    return !kms_job_fails && !poulsback_fence_completion(fence, &status) && status == 1;
}
/* The staged reads' context flush: it submits the open frame, before the copy it records. */
static unsigned staged_flushes, staged_flush_copies;
static void staged_flush(struct pipe_context *p, struct pipe_fence_handle **f, unsigned flags)
{
    (void)f, (void)flags;
    staged_flushes++;
    staged_flush_copies = copy_calls;
    ctx(p)->frame = false;
}
/* The staged read (docs/internals/mesa/index.md#owned-image-client): a READ map of 4096 px or more of a
 * write-combined image (BO_INFO's CPU_WC: an imported WC buffer, a SCANOUT image) reads the
 * context's write-back stage, the 2D core's copy of the box, its job waited for (no flush) before
 * that map. A smaller box and any other usage read and write the WC pages directly. The images
 * are made as the driver places them (SHARED, not mode-sized: write-back); the kernel's reply
 * reports CPU_WC. */
static void staged_reads(int fd)
{
    enum { W = 640, H = 480, PITCH = W * 4 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen, .flush = staged_flush}};
    struct pipe_context *p = &c.base;
    const unsigned shared_rt = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    multi_memory = memfd_create("poulsback-staged-reads", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    poulsback_context_state_init(&c);
    const unsigned wc_bo = multi_next;
    multi_flags_or = POULSBACK_BO_CPU_WC;
    struct pipe_resource *wc = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 0, shared_rt);
    multi_flags_or = 0;
    CHECK(multi_next == wc_bo + 1 && multi_flags[wc_bo] == POULSBACK_BO_CPU_WC);
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    screen.fence_reference = pipeline_fence_reference;
    screen.fence_finish = kms_job_finish;
    depth_sampling = engine_alloc = frame_addresses = true;
    CHECK(!poulsback_resource_render_create(&screen, &c.render));
    engine_alloc = false;
    static uint32_t texels[W * H];
    for (unsigned i = 0; i < W * H; i++)
        texels[i] = 0x9e3779b9u * i;
    const struct pipe_box all = {.width = W, .height = H, .depth = 1};
    const unsigned copies = copy_calls;
    cpu_write(p, wc, 0, &all, texels);
    CHECK(copy_calls == copies);
    const struct pipe_box big = {.x = 16, .y = 8, .width = 128, .height = 32, .depth = 1},
                          small = {.x = 3, .y = 5, .width = 64, .height = 63, .depth = 1};
    staged_copies = true;
    const unsigned live = multi_live;
    unsigned waits = kms_job_waits, made = copies, flushes = staged_flushes;
    /* the first stage's creation refused: a direct read, no stage kept */
    multi_create_refusals = 1;
    uint32_t *direct = (uint32_t *)cpu_read(p, wc, 0, &big);
    CHECK(copy_calls == made && !c.error && !c.read_stage && !multi_create_refusals &&
          multi_live == live && direct[31 * 128 + 127] == texels[39 * W + 143]);
    free(direct);
    const unsigned stage_bo = multi_next;
    /* each staged read: one copy from SOURCE into the write-back BO, one wait, no flush, BOX's
     * texels */
#define STAGED(source, bo, b, pixels)                                                              \
    do {                                                                                           \
        slot_pending = true; /* the copy's job runs until the read waits for it */                 \
        uint32_t *got = (uint32_t *)cpu_read(p, source, 0, &(b));                                  \
        CHECK(copy_calls == ++made && kms_job_waits == ++waits && !slot_pending && !c.error &&     \
              staged_flushes == flushes && staged_dst == MULTI_HANDLE + (bo) &&                    \
              !multi_flags[bo] && staged_src == MULTI_HANDLE + (source == wc ? wc_bo : other_bo)); \
        for (int y = 0; y < (b).height; y++)                                                       \
            for (int x = 0; x < (b).width; x++)                                                    \
                CHECK(got[y * (b).width + x] == (pixels)[((b).y + y) * W + (b).x + x]);            \
        free(got);                                                                                 \
        CHECK(!poulsback_ws_render_reap(c.render));                                                \
    } while (0)
    unsigned other_bo = 0;
    STAGED(wc, stage_bo, big, texels);
    /* the stage stays the context's; a second read of the same size, any box, reuses it (a
     * smaller one too: the map of BIG below, once the stage has grown) */
    CHECK(multi_next == stage_bo + 1 && multi_live == live + 1 && c.read_stage);
    /* an open frame that writes the image is submitted before the copy */
    c.frame = true;
    c.scene_target = wc;
    flushes++;
    STAGED(wc, stage_bo, big, texels);
    CHECK(staged_flush_copies == made - 1);
    c.scene_target = NULL;
    const struct pipe_box moved = {.x = 100, .y = 200, .width = 128, .height = 32, .depth = 1},
                          square = {.x = 100, .y = 200, .width = 64, .height = 64, .depth = 1};
    STAGED(wc, stage_bo, moved, texels);
    CHECK(multi_next == stage_bo + 1);
    /* a box it does not hold grows it: max of both sides, the old stage gone */
    const struct pipe_box wide = {.x = 0, .y = 100, .width = 256, .height = 20, .depth = 1};
    STAGED(wc, stage_bo + 1, wide, texels);
    CHECK(multi_next == stage_bo + 2 && multi_live == live + 1 && c.read_stage->width0 == 256 &&
          c.read_stage->height0 == 32);
    struct pipe_resource *const kept = c.read_stage;
    /* while a transfer holds the stage, a second staged read takes a temporary */
    struct pipe_transfer *held = NULL, *transfer = NULL;
    slot_pending = true;
    CHECK(p->texture_map(p, wc, 0, PIPE_MAP_READ, &big, &held) && copy_calls == ++made &&
          kms_job_waits == ++waits && staged_dst == MULTI_HANDLE + stage_bo + 1);
    STAGED(wc, stage_bo + 2, square, texels);
    p->texture_unmap(p, held);
    CHECK(!poulsback_ws_render_reap(c.render) && multi_live == live + 1);
    /* direct: a smaller box, any usage but READ alone, an outside or no box (refused, the
     * context going on) */
    direct = (uint32_t *)cpu_read(p, wc, 0, &small);
    CHECK(direct[62 * 64 + 63] == texels[(small.y + 62) * W + small.x + 63]);
    free(direct);
    const unsigned usages[] = {PIPE_MAP_WRITE, PIPE_MAP_READ | PIPE_MAP_WRITE,
                               PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED};
    void *map;
    for (unsigned i = 0; i < ARRAY_SIZE(usages); i++) {
        map = p->texture_map(p, wc, 0, usages[i], &big, &transfer);
        CHECK(map && transfer->stride == PITCH);
        p->texture_unmap(p, transfer);
    }
    const struct pipe_box outside = {.x = W - 64, .y = 0, .width = 128, .height = 64, .depth = 1};
    CHECK(!p->texture_map(p, wc, 0, PIPE_MAP_READ, &outside, &transfer) && !c.error);
    CHECK(!p->texture_map(p, wc, 0, PIPE_MAP_READ, NULL, &transfer) && !c.error);
    CHECK(copy_calls == made && multi_next == stage_bo + 3);
    /* a copy refused for capacity before submission reads directly; the grown stage it would
     * have needed is not kept */
    const struct pipe_box grow = {.x = 0, .y = 0, .width = 300, .height = 16, .depth = 1};
    copy_error = ENOSPC;
    direct = (uint32_t *)cpu_read(p, wc, 0, &grow);
    CHECK(copy_calls == ++made && !c.error && c.read_stage == kept && multi_live == live + 1 &&
          direct[15 * 300 + 299] == texels[15 * W + 299]);
    free(direct);
    copy_error = 0;
    /* a stopped context reads directly */
    c.error = -EIO;
    map = p->texture_map(p, wc, 0, PIPE_MAP_READ, &big, &transfer);
    CHECK(copy_calls == made);
    if (map)
        p->texture_unmap(p, transfer);
    c.error = 0;
    /* a stage that cannot grow (past the image bound) reads through a box-sized temporary;
     * with no write-back image at all the read is direct, the context running */
    const struct pipe_box tall = {.x = 0, .y = 0, .width = 128, .height = 64, .depth = 1};
    const unsigned temporary_bo = multi_next;
    multi_create_refusals = 1;
    STAGED(wc, temporary_bo, tall, texels);
    CHECK(multi_next == temporary_bo + 1 && c.read_stage->height0 == 32 && multi_live == live + 1);
    multi_create_refusals = 2;
    direct = (uint32_t *)cpu_read(p, wc, 0, &tall);
    CHECK(copy_calls == made && !c.error && !multi_create_refusals &&
          direct[63 * 128 + 127] == texels[63 * W + 127]);
    free(direct);
    /* the context stops with no direct read: a kernel refusal before submission (EINVAL, EIO),
     * a copy whose job fails after it (the read's wait), and a held render: a copy failing
     * after submission (MAY), whose next refusal (NOT) is no reason to read directly */
    for (unsigned i = 0; i < 4; i++) {
        const pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            copy_error = i == 0 ? EINVAL : i == 1 ? EIO : i == 3 ? EFAULT : 0;
            kms_job_fails = slot_pending = i == 2;
            CHECK(!p->texture_map(p, wc, 0, PIPE_MAP_READ, &big, &transfer) && c.error &&
                  copy_calls == made + 1 && !slot_pending);
            if (i == 3) {
                CHECK(poulsback_ws_render_error(c.render));
                c.error = 0;
                copy_error = 0;
                CHECK(!p->texture_map(p, wc, 0, PIPE_MAP_READ, &big, &transfer) && c.error &&
                      copy_calls == made + 1);
            }
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    /* a SCANOUT image (write-combined too) is staged alike */
    other_bo = multi_next;
    multi_flags_or = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC;
    struct pipe_resource *scanout =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 0, shared_rt);
    multi_flags_or = 0;
    CHECK(multi_flags[other_bo] == (POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC));
    cpu_write(p, scanout, 0, &all, texels);
    STAGED(scanout, stage_bo + 1, big, texels);
    screen.resource_destroy(&screen, scanout);
    /* a write-back image of the same class reads its own pages */
    const unsigned wb_bo = multi_next;
    struct pipe_resource *wb = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, W, H, 0, shared_rt);
    CHECK(multi_next == wb_bo + 1 && !multi_flags[wb_bo]);
    cpu_write(p, wb, 0, &all, texels);
    direct = (uint32_t *)cpu_read(p, wb, 0, &big);
    CHECK(copy_calls == made && direct[31 * 128 + 127] == texels[39 * W + 143]);
    free(direct);
    /* another job of the render still running (an earlier copy into WB) is no failure: the
     * staged copy is retired, its stage mapped */
    job_pending_next = true;
    const struct pipe_blit_info earlier = cpu_blit_info(wb, wb->format, 0, &big, wc, &big);
    p->blit(p, &earlier);
    CHECK(copy_calls == ++made && !c.error && job_pending_syncobj);
    slot_pending = true;
    uint32_t *beside = (uint32_t *)cpu_read(p, wc, 0, &moved);
    CHECK(copy_calls == ++made && kms_job_waits == ++waits && !c.error && job_pending_count == 1 &&
          staged_dst == MULTI_HANDLE + stage_bo + 1 &&
          beside[31 * 128 + 127] == texels[231 * W + 227] &&
          poulsback_ws_render_reap(c.render) == -EBUSY);
    free(beside);
    job_pending_count = 0;
    job_pending_syncobj = 0;
    CHECK(!poulsback_ws_render_reap(c.render));
    /* -EBUSY reads directly, the context running: an open CPU map of the image (the staged
     * read and the direct map refuse it) and a copy refused busy before submission */
    map = p->texture_map(p, wc, 0, PIPE_MAP_WRITE, &small, &held);
    CHECK(map && !p->texture_map(p, wc, 0, PIPE_MAP_READ, &big, &transfer) && copy_calls == made &&
          !c.error);
    p->texture_unmap(p, held);
    copy_error = EBUSY;
    direct = (uint32_t *)cpu_read(p, wc, 0, &big);
    CHECK(copy_calls == ++made && !c.error && direct[31 * 128 + 127] == texels[39 * W + 143]);
    free(direct);
    copy_error = 0;
    screen.resource_destroy(&screen, wb);
    /* cpu_copy's source: a blit from the WC image into a mipmapped (laid-out) texture reads
     * the source through the same staged read */
    struct pipe_resource *chain = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 128, 32, 2,
                                           PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    const struct pipe_box whole = {.width = 128, .height = 32, .depth = 1};
    const struct pipe_blit_info blit = cpu_blit_info(chain, chain->format, 0, &whole, wc, &big);
    slot_pending = true;
    p->blit(p, &blit);
    CHECK(!c.error && copy_calls == ++made && kms_job_waits == ++waits &&
          staged_src == MULTI_HANDLE + wc_bo && staged_dst == MULTI_HANDLE + stage_bo + 1 &&
          !slot_pending);
    uint32_t *staged = (uint32_t *)cpu_read(p, chain, 0, &whole);
    for (int y = 0; y < big.height; y++)
        for (int x = 0; x < big.width; x++)
            CHECK(staged[y * big.width + x] == texels[(big.y + y) * W + big.x + x]);
    free(staged);
    screen.resource_destroy(&screen, chain);
    /* a read of the other format replaces the idle stage; with the stage held, a temporary */
    other_bo = multi_next;
    multi_flags_or = POULSBACK_BO_CPU_WC;
    struct pipe_resource *x8 = cpu_make(&screen, PIPE_FORMAT_B8G8R8X8_UNORM, W, H, 0, shared_rt);
    multi_flags_or = 0;
    cpu_write(p, x8, 0, &all, texels);
    STAGED(x8, other_bo + 1, big, texels);
    CHECK(c.read_stage->format == PIPE_FORMAT_B8G8R8X8_UNORM && multi_live == live + 2);
    slot_pending = true;
    CHECK(p->texture_map(p, x8, 0, PIPE_MAP_READ, &big, &held) && copy_calls == ++made &&
          kms_job_waits == ++waits);
    STAGED(wc, other_bo + 2, big, texels);
    p->texture_unmap(p, held);
    CHECK(!poulsback_ws_render_reap(c.render) && multi_live == live + 2 &&
          c.read_stage->format == PIPE_FORMAT_B8G8R8X8_UNORM);
    screen.resource_destroy(&screen, x8);
#undef STAGED
    staged_copies = false;
    screen.resource_destroy(&screen, wc);
    pipe_resource_reference(&c.read_stage, NULL); /* this fixture's context has no destroy */
    pipeline_fence_reference(&screen, &c.last_fence, NULL);
    CHECK(!poulsback_ws_render_reap(c.render) && !poulsback_ws_render_destroy(c.render));
    depth_sampling = frame_addresses = false;
    CHECK(!multi_live && !engine_live && !context_live && !indices_live &&
          !poulsback_resource_domain_destroy(domain));
    multi_bo = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}
/* A context's destroy releases its staged read's stage. */
static void staged_read_release(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain = NULL;
    multi_memory = memfd_create("poulsback-staged-release", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_fence_screen_init(&screen));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_resource *stage = screen.resource_create(
        &screen, &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                         .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                         .width0 = 128,
                                         .height0 = 32,
                                         .depth0 = 1,
                                         .array_size = 1,
                                         .bind = PIPE_BIND_RENDER_TARGET});
    CHECK(stage && multi_live == 1);
    engine_alloc = true; /* the context's own BOs */
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    ctx(p)->read_stage = stage; /* the context's reference alone */
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}
/* The words a fragment unit gets for RESOURCE through the view DESCRIPTION, nearest and clamped
 * to the edge (an external image's sampler). */
static int view_words(struct pipe_screen *screen, struct pipe_resource *resource,
                      const struct pipe_sampler_view *description,
                      struct poulsback_fragment_texture *out)
{
    struct poulsback_context c = {
        .base = {.screen = screen, .sampler_view_destroy = destroy_sampler_view}};
    const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                               .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_texture_capture capture = {0};
    const char *why = NULL;
    void *state = NULL;
    int e;
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_view_create(c.samplers, resource, description, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    memset(out, 0, sizeof(*out));
    e = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, out, &why, &capture);
    if (!e)
        CHECK(capture.count == 1 && !capture.shadow[0] &&
              !poulsback_context_texture_capture_release(&capture));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    return e;
}

/* view_words through a view of RESOURCE's own format. */
static int plane_words(struct pipe_screen *screen, struct pipe_resource *resource,
                       struct poulsback_fragment_texture *out)
{
    const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                  .format = resource->format,
                                                  .swizzle_r = PIPE_SWIZZLE_X,
                                                  .swizzle_g = PIPE_SWIZZLE_Y,
                                                  .swizzle_b = PIPE_SWIZZLE_Z,
                                                  .swizzle_a = PIPE_SWIZZLE_W};
    return view_words(screen, resource, &description, out);
}

/* EGL's NV12 import (Mesa's lowering: R8 plane 0 and R8G8 plane 1 of one BO, linked by next,
 * the handle's format NV12) and a VA export's lone GR88 layer: one GEM handle, each plane's
 * texels at its offset with the MSVDX pitch (explicit: 1920 and 960x2 bytes are not it), sampled
 * only. */
static void plane_imports_fixture(int fd)
{
    enum { W = 1920, H = 1080, PITCH = 2048, UV = PITCH * 1088 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource y = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_R8_UNORM,
                              .width0 = W,
                              .height0 = H,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource uv = y;
    uv.format = PIPE_FORMAT_R8G8_UNORM;
    uv.width0 = W / 2;
    uv.height0 = H / 2;
    struct winsys_handle hy = {.type = WINSYS_HANDLE_TYPE_FD,
                               .handle = (unsigned)fd,
                               .stride = PITCH,
                               .format = PIPE_FORMAT_NV12,
                               .modifier = DRM_FORMAT_MOD_INVALID};
    struct winsys_handle huv = hy;
    huv.plane = 1;
    huv.offset = UV;
    struct sgx535_texture_layout layout;
    struct poulsback_fragment_texture words;
    struct poulsback_ws_image *image;
    struct pipe_transfer *transfer = NULL;
    uint32_t offset = 1;
    plane_mode = true;
    plane_bo_size = (uint64_t)PITCH * 1088 * 3 / 2;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_resource *second = screen.resource_from_handle(&screen, &uv, &huv, 0);
    CHECK(second && plane_imports == 1);
    y.next = second;
    struct pipe_resource *first = screen.resource_from_handle(&screen, &y, &hy, 0);
    CHECK(first && first->next == second && plane_imports == 2);
    CHECK(!poulsback_resource_texture(first, &layout) && layout.explicit_pitch &&
          layout.level_pitch[0] == PITCH && layout.width == W);
    CHECK(!poulsback_resource_texture(second, &layout) && layout.explicit_pitch &&
          layout.level_pitch[0] == PITCH && layout.width == W / 2);
    CHECK(!poulsback_resource_image_acquire_at(second, &image, &offset) && offset == UV);
    CHECK(!poulsback_ws_image_unref(image));
    CHECK(!poulsback_resource_image_acquire_at(first, &image, &offset) && !offset);
    CHECK(!poulsback_ws_image_unref(image));
    /* the sampled words: the plane's address, the explicit pitch (DOUTT0 bit 31, pitch/4 - 1),
     * a U8 read of Y as (r, 0, 0, 1), a U88 read of UV as (r, g, 0, 1) */
    CHECK(!plane_words(&screen, first, &words) && words.handle == PLANE_HANDLE);
    CHECK(words.words[0] >> 31 && (words.words[0] & 0x1ffu) == 511u &&
          (words.words[2] & ~3u) == GPU_VA && words.form.result == SGX535_FS_RESULT_U8);
    CHECK(words.form.swizzle[0] == SGX535_FS_SWIZZLE_R &&
          words.form.swizzle[1] == SGX535_FS_SWIZZLE_ZERO &&
          words.form.swizzle[3] == SGX535_FS_SWIZZLE_ONE);
    CHECK(!plane_words(&screen, second, &words) && words.handle == PLANE_HANDLE);
    CHECK(words.words[0] >> 31 && (words.words[2] & ~3u) == GPU_VA + UV &&
          words.form.result == SGX535_FS_RESULT_U88 &&
          words.form.swizzle[1] == SGX535_FS_SWIZZLE_G);
    /* sampled only: no CPU map, view or export */
    struct pipe_context ctx = {.screen = &screen};
    const struct pipe_box box = {.width = 4, .height = 4, .depth = 1};
    struct poulsback_resource_view rv;
    struct winsys_handle out = {.type = WINSYS_HANDLE_TYPE_FD};
    poulsback_resource_context_init(&ctx);
    CHECK(!ctx.texture_map(&ctx, first, 0, PIPE_MAP_READ, &box, &transfer) && !transfer);
    CHECK(poulsback_resource_view_get(first, 0, 0, &rv) == -EOPNOTSUPP);
    CHECK(!screen.resource_get_handle(&screen, NULL, second, &out, 0));
    /* the chain is the frontend's to release: one reference frees both, one GEM close */
    pipe_resource_reference(&first, NULL);
    CHECK(plane_closes == 1);
    y.next = NULL;
    /* a VA export's GR88 layer alone: its own format, plane 0, LINEAR */
    struct winsys_handle layer = huv;
    layer.plane = 0;
    layer.format = PIPE_FORMAT_R8G8_UNORM;
    layer.modifier = DRM_FORMAT_MOD_LINEAR;
    struct pipe_resource *lone = screen.resource_from_handle(&screen, &uv, &layer, 0);
    CHECK(lone && !lone->next);
    screen.resource_destroy(&screen, lone);
    CHECK(plane_closes == 2);
    /* the same layer as Mesa's dma-buf import makes it once R8/R8G8 render:
     * RENDER_TARGET in the bind, FRAMEBUFFER_WRITE in the usage
     * (frontends/dri dri2.c dri_create_image_from_winsys); it stays sampled only */
    struct pipe_resource mesa_uv = uv;
    mesa_uv.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
    lone =
        screen.resource_from_handle(&screen, &mesa_uv, &layer, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    CHECK(lone && lone->bind == PIPE_BIND_SAMPLER_VIEW);
    CHECK(poulsback_resource_view_get(lone, 0, 0, &rv) == -EOPNOTSUPP);
    CHECK(!plane_words(&screen, lone, &words) && words.form.result == SGX535_FS_RESULT_U88);
    screen.resource_destroy(&screen, lone);
    CHECK(plane_closes == 3);
    struct pipe_resource mesa_y = y;
    struct winsys_handle ylayer = hy;
    mesa_y.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
    ylayer.format = PIPE_FORMAT_R8_UNORM;
    ylayer.modifier = DRM_FORMAT_MOD_LINEAR;
    lone =
        screen.resource_from_handle(&screen, &mesa_y, &ylayer, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    CHECK(lone && lone->bind == PIPE_BIND_SAMPLER_VIEW && !plane_words(&screen, lone, &words) &&
          words.form.result == SGX535_FS_RESULT_U8);
    screen.resource_destroy(&screen, lone);
    CHECK(plane_closes == 4);
    /* refusals, each before any import */
    const unsigned before = plane_imports;
    struct winsys_handle bad;
    struct pipe_resource bad_t;
#define REFUSED(field, value, tmpl, handle)                                                        \
    do {                                                                                           \
        bad = handle;                                                                              \
        bad_t = tmpl;                                                                              \
        field = value;                                                                             \
        CHECK(!screen.resource_from_handle(&screen, &bad_t, &bad, 0));                             \
    } while (0)
    REFUSED(bad.offset, UV + 2, uv, huv); /* not 4-byte aligned */
    REFUSED(bad.plane, 3, uv, huv);       /* a YUV format has at most three buffers */
    REFUSED(bad.format, PIPE_FORMAT_B8G8R8A8_UNORM, y, hy); /* another format, not a YUV one */
    REFUSED(bad.plane, 1, uv, layer);                       /* a lone layer is plane 0 */
    REFUSED(bad.modifier, I915_FORMAT_MOD_X_TILED, y, hy);  /* LINEAR only */
    REFUSED(bad.stride, W - 4, y, hy);                      /* below one row */
    REFUSED(bad.stride, PITCH + 2, y, hy);                  /* % 4 */
    REFUSED(bad.stride, 16384 + 4, y, hy);                  /* over 16 KiB */
    REFUSED(bad_t.target, PIPE_TEXTURE_RECT, y, hy);        /* 2D only */
    REFUSED(bad_t.bind, PIPE_BIND_RENDER_TARGET, y, hy);    /* never sampled */
    REFUSED(bad_t.bind, PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_DEPTH_STENCIL, y, hy);
    REFUSED(bad_t.last_level, 1, y, hy);
    CHECK(!screen.resource_from_handle(&screen, &y, &hy, PIPE_HANDLE_USAGE_SHADER_WRITE));
    CHECK(!screen.resource_from_handle(
        &screen, &y, &hy, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE | PIPE_HANDLE_USAGE_SHADER_WRITE));
    /* no protected content */
    REFUSED(bad_t.bind, PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_PROTECTED, y, hy);
    CHECK(plane_imports == before);
    bad = huv; /* past the BO: the plane's last row ends beyond its size (the BO's info refuses;
                * the handle is closed again) */
    bad.offset = (unsigned)plane_bo_size - PITCH * 539;
    CHECK(!screen.resource_from_handle(&screen, &uv, &bad, 0));
    CHECK(plane_imports == before + 1 && plane_closes == 5);
    /* a failure after the plane is linked (the handle's size is not the BO's) leaves NEXT with
     * the caller, its reference untouched */
    struct pipe_resource *kept = screen.resource_from_handle(&screen, &uv, &huv, 0);
    CHECK(kept);
    bad = hy;
    bad.size = (unsigned)plane_bo_size + 4096u;
    bad_t = y;
    bad_t.next = kept;
    CHECK(!screen.resource_from_handle(&screen, &bad_t, &bad, 0));
    CHECK(p_atomic_read(&kept->reference.count) == 1 && plane_closes == 5);
    screen.resource_destroy(&screen, kept);
    CHECK(plane_closes == 6);
    /* Mesa's other 8-bit lowerings: I420's R8 V plane, YUYV's B8G8R8A8 half-width plane (an
     * explicit pitch too: 960 x 4 bytes is not the 4096-byte row) */
    struct winsys_handle i420 = hy;
    i420.format = PIPE_FORMAT_IYUV;
    i420.plane = 2;
    i420.offset = UV + PITCH / 2 * 544;
    i420.stride = PITCH / 2;
    struct pipe_resource v = y;
    v.width0 = W / 2, v.height0 = H / 2;
    struct pipe_resource *vp = screen.resource_from_handle(&screen, &v, &i420, 0);
    CHECK(vp && !poulsback_resource_texture(vp, &layout) && layout.explicit_pitch);
    screen.resource_destroy(&screen, vp);
    struct winsys_handle yuyv = hy;
    yuyv.format = PIPE_FORMAT_YUYV;
    yuyv.stride = 2 * PITCH;
    struct pipe_resource packed = y;
    packed.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    packed.width0 = W / 2, packed.height0 = 540;
    struct pipe_resource *pp = screen.resource_from_handle(&screen, &packed, &yuyv, 0);
    CHECK(pp && !poulsback_resource_texture(pp, &layout) && layout.explicit_pitch &&
          layout.level_pitch[0] == 2 * PITCH);
    CHECK(!plane_words(&screen, pp, &words) && words.form.result == SGX535_FS_RESULT_U8X4);
    screen.resource_destroy(&screen, pp);
    CHECK(plane_closes == 8);
    /* a BO this winsys already holds as a BGRX image (a client's own GBM buffer): a
     * plane import shares its storage, whatever layout the holder has */
    struct pipe_resource whole = y;
    whole.format = PIPE_FORMAT_B8G8R8X8_UNORM;
    whole.width0 = PITCH / 4, whole.height0 = 1632;
    struct winsys_handle hw = hy;
    hw.format = PIPE_FORMAT_B8G8R8X8_UNORM;
    hw.modifier = DRM_FORMAT_MOD_LINEAR;
    struct pipe_resource *holder = screen.resource_from_handle(&screen, &whole, &hw, 0);
    CHECK(holder);
    struct pipe_resource *shared = screen.resource_from_handle(&screen, &uv, &huv, 0);
    CHECK(shared && !plane_words(&screen, shared, &words) &&
          (words.words[2] & ~3u) == GPU_VA + UV && words.form.result == SGX535_FS_RESULT_U88);
    screen.resource_destroy(&screen, shared);
    CHECK(plane_closes == 8);
    screen.resource_destroy(&screen, holder);
    CHECK(plane_closes == 9);
#undef REFUSED
    CHECK(!poulsback_resource_domain_destroy(domain));
    plane_mode = false;
}

/* EXT_EGL_image_storage (mpv >= 0.40's desktop GL interop) and OES_EGL_image take a VA export's
 * lone R8 and GR88 layers through one st/mesa call on GL_TEXTURE_2D: egl_image_target_texture
 * (main/teximage.c) passes tex_storage to st_bind_egl_image for both, the dma-buf's sized format
 * (GL_R8, GL_RG8: dri_get_egl_image) sets the base swizzle (R,0,0,1 and R,G,0,1), and the image's
 * level_override makes st's view level 0 to 0 either way (st_sampler_view.c). TexStorage adds only
 * core Mesa's immutable state (one level) and its errors, so both reach this driver as one import
 * and st's view of it. Checked here: that view samples the imported resource itself (no
 * allocation, no copy) with these unit words; poulsback-extensions checks the name is listed. */
static void egl_image_storage_planes(int fd)
{
    enum { W = 1920, H = 1080, PITCH = 2048, UV = PITCH * 1088 };
    static const struct {
        enum pipe_format format;
        unsigned width, height, offset;
        enum sgx535_fs_result result;
        uint8_t swizzle[4];
    } layers[] = {
        {PIPE_FORMAT_R8_UNORM,
         W,
         H,
         0,
         SGX535_FS_RESULT_U8,
         {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
          SGX535_FS_SWIZZLE_ONE}},
        {PIPE_FORMAT_R8G8_UNORM,
         W / 2,
         H / 2,
         UV,
         SGX535_FS_RESULT_U88,
         {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ONE}},
    };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    plane_mode = true;
    plane_bo_size = (uint64_t)PITCH * 1088 * 3 / 2;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    for (unsigned k = 0; k < ARRAY_SIZE(layers); k++) {
        /* Mesa's dma-buf import of the layer (dri2.c dri_create_image_from_winsys) */
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = layers[k].format,
                                        .width0 = layers[k].width,
                                        .height0 = layers[k].height,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        const struct winsys_handle h = {.type = WINSYS_HANDLE_TYPE_FD,
                                        .handle = (unsigned)fd,
                                        .stride = PITCH,
                                        .offset = layers[k].offset,
                                        .format = layers[k].format,
                                        .modifier = DRM_FORMAT_MOD_LINEAR};
        const unsigned imports_before = plane_imports;
        struct pipe_resource *image =
            screen.resource_from_handle(&screen, &t, &h, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
        CHECK(image && plane_imports == imports_before + 1 &&
              image->bind == PIPE_BIND_SAMPLER_VIEW);
        const unsigned allocations = creates;
        const bool red = layers[k].format == PIPE_FORMAT_R8_UNORM;
        /* st's view of the image: its format and level, the base swizzle */
        const struct pipe_sampler_view view = {.target = PIPE_TEXTURE_2D,
                                               .format = layers[k].format,
                                               .swizzle_r = PIPE_SWIZZLE_X,
                                               .swizzle_g = red ? PIPE_SWIZZLE_0 : PIPE_SWIZZLE_Y,
                                               .swizzle_b = PIPE_SWIZZLE_0,
                                               .swizzle_a = PIPE_SWIZZLE_1};
        struct poulsback_fragment_texture words;
        CHECK(!view_words(&screen, image, &view, &words));
        CHECK(creates == allocations && plane_imports == imports_before + 1);
        CHECK(words.handle == PLANE_HANDLE && words.words[0] >> 31 &&
              (words.words[2] & ~3u) == GPU_VA + layers[k].offset &&
              words.form.result == layers[k].result &&
              !memcmp(words.form.swizzle, layers[k].swizzle, 4));
        screen.resource_destroy(&screen, image);
    }
    CHECK(!poulsback_resource_domain_destroy(domain));
    plane_mode = false;
}

/* The words a fragment unit gets for RESOURCE through a 2D view of FORMAT under WRAP on s and t,
 * nearest or LINEAR: the draw path's capture (poulsback_context_textures_capture); *SHADOW: the
 * capture holds a copy of the resource's, not its own image. */
static int image_words(struct pipe_screen *screen, struct pipe_resource *resource,
                       enum pipe_format format, enum pipe_tex_wrap wrap, bool linear,
                       struct poulsback_fragment_texture *out, bool *shadow)
{
    struct poulsback_context c = {
        .base = {.screen = screen, .sampler_view_destroy = destroy_sampler_view}};
    const unsigned filter = linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    const struct pipe_sampler_state sampler = {.wrap_s = wrap,
                                               .wrap_t = wrap,
                                               .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                               .min_img_filter = filter,
                                               .mag_img_filter = filter,
                                               .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    const struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                                  .format = format,
                                                  .swizzle_r = PIPE_SWIZZLE_X,
                                                  .swizzle_g = PIPE_SWIZZLE_Y,
                                                  .swizzle_b = PIPE_SWIZZLE_Z,
                                                  .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_texture_capture capture = {0};
    const char *why = NULL;
    void *state = NULL;
    int e;
    poulsback_resource_context_init(&c.base);
    poulsback_context_state_init(&c);
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    CHECK(!poulsback_sampler_state_create(c.samplers, &sampler, &state));
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, &state));
    CHECK(!poulsback_sampler_view_create(c.samplers, resource, &description, &view));
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, 0, &view));
    memset(out, 0, sizeof(*out));
    e = poulsback_context_textures_capture(&c, MESA_SHADER_FRAGMENT, 1, 0, out, &why, &capture);
    if (!e) {
        CHECK(capture.count == 1);
        *shadow = capture.shadow[0];
        CHECK(!poulsback_context_texture_capture_release(&capture));
    }
    CHECK(!poulsback_sampler_views_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&view, NULL);
    CHECK(!poulsback_sampler_states_bind(c.samplers, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    CHECK(!poulsback_sampler_state_delete(c.samplers, state));
    poulsback_context_texture_units_release(&c);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    return e;
}

/* The texel the unit fetches at (X, Y) of the stride texture WORDS name out of STORAGE, the bytes
 * at GPU address BASE: DOUTT2 the first texel, DOUTT1 the size and the format, the row pitch the
 * width padded to 32 texels (the stride rule: DOUTT0 names no pitch, bit 31 clear). */
static uint32_t stride_fetch(const uint32_t words[3], const uint8_t *storage, uint64_t base,
                             uint64_t bytes, uint32_t x, uint32_t y)
{
    const uint32_t width = (words[1] >> 12 & 0xfffu) + 1u, height = (words[1] & 0xfffu) + 1u;
    const uint32_t pitch = ((width + 31u) & ~31u) * 4u;
    const uint64_t at = (uint64_t)words[2] - base + (uint64_t)y * pitch + (uint64_t)x * 4u;
    uint32_t texel;
    CHECK(!(words[0] >> 31) && words[1] >> 29 == SGX535_TEXTYPE_STRIDE &&
          (words[1] >> 24 & 31u) == SGX535_TEXFORMAT_B8G8R8A8 && x < width && y < height &&
          words[2] >= base && at + 4u <= bytes);
    memcpy(&texel, storage + at, 4);
    return texel;
}

/* The producer's rows of a padded import, written into the memfd its dma-buf maps: texel (x, y)
 * TAG | y << 16 | x, the padding past the width a sentinel. */
static void padded_rows(uint32_t w, uint32_t h, uint32_t pitch, uint32_t tag)
{
    uint32_t *row = malloc(pitch);
    CHECK(row);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < pitch / 4u; x++)
            row[x] = x < w ? tag | y << 16 | x : 0xdeadbeefu;
        CHECK(pwrite(multi_memory, row, pitch, (off_t)y * pitch) == (ssize_t)pitch);
    }
    free(row);
}

static bool in_box(const struct pipe_box *b, uint32_t x, uint32_t y)
{
    return (int)x >= b->x && (int)x < b->x + b->width && (int)y >= b->y &&
           (int)y < b->y + b->height;
}

/* Every texel of the copy WORDS name, read from the memfd, is the producer's (TAG, or WRITTEN inside
 * the two BOXES, NULL for none) in the bits of MASK (an X8 copy stores its X byte as 255). */
static void copy_matches(const uint32_t words[3], uint32_t w, uint32_t h, uint32_t tag,
                         const struct pipe_box *boxes, uint32_t written, uint32_t mask)
{
    const unsigned i = (words[2] - GPU_VA) / 0x400000u - 1u;
    CHECK(words[2] > GPU_VA && i < multi_next);
    uint8_t *storage = malloc(multi_size[i]);
    CHECK(storage && pread(multi_memory, storage, multi_size[i], (off_t)multi_offset[i]) ==
                         (ssize_t)multi_size[i]);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const bool inside = boxes && (in_box(&boxes[0], x, y) || in_box(&boxes[1], x, y));
            CHECK((stride_fetch(words, storage, GPU_VA + UINT64_C(0x400000) * (1 + i),
                                multi_size[i], x, y) &
                   mask) == (((inside ? written : tag) | y << 16 | x) & mask));
        }
    free(storage);
}

/* A linear BGRA8 or BGRX8 dma-buf whose producer padded its rows past the stride
 * layout's pitch (EGL_DMA_BUF_PLANE0_PITCH_EXT; Mesa's import: SAMPLER_VIEW | RENDER_TARGET) is
 * sampled by an ordinary draw through its copy at that layout's pitch
 * (poulsback_resource_copy_acquire): ordinary words, never an explicit pitch (DOUTT0 bit 31), the
 * same DOUTT0 as an image of our own under the same sampler (so the unit's clamp and filters
 * apply at the edges), and every texel the words address is the producer's, none padding. The
 * copy is rebuilt for another frame; within one it takes only the boxes written through maps. A
 * tightly packed import samples itself; a scanout-only padded import is still accepted; an image
 * too wide to sample is not sampled. */
static void padded_rgb_imports(int fd)
{
    static const struct {
        enum pipe_format format;
        uint32_t width, height, pitch;
        bool natural;
    } cases[] = {
        {PIPE_FORMAT_B8G8R8A8_UNORM, 100, 60, 512, true}, /* the tightly packed control */
        {PIPE_FORMAT_B8G8R8X8_UNORM, 100, 60, 512, true},
        {PIPE_FORMAT_B8G8R8A8_UNORM, 100, 60, 640, false}, /* one 128-byte step past it */
        {PIPE_FORMAT_B8G8R8X8_UNORM, 100, 60, 1024, false},
        {PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 512, false}, /* POT: a 256-byte natural row */
        {PIPE_FORMAT_B8G8R8X8_UNORM, 300, 7, 1536, false},
        {PIPE_FORMAT_B8G8R8A8_UNORM, 1366, 6, 8192, false},
        {PIPE_FORMAT_B8G8R8X8_UNORM, 100, 4, 16384 + 128, false}, /* past what words could carry */
    };
    static const enum pipe_tex_wrap wraps[] = {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_REPEAT,
                                               PIPE_TEX_WRAP_MIRROR_REPEAT,
                                               PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_WRAP_CLAMP};
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-padded-imports", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = plane_mode = true;
    multi_next = multi_live = 0;
    multi_end = 8u << 20; /* the import's pages first: its dma-buf maps the memfd at 0 */
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_context context = {.screen = &screen};
    poulsback_resource_context_init(&context);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const uint32_t w = cases[i].width, h = cases[i].height, pitch = cases[i].pitch;
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = cases[i].format,
                                        .width0 = w,
                                        .height0 = h,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_FD,
                                       .handle = (unsigned)fd,
                                       .stride = pitch,
                                       .format = cases[i].format,
                                       .modifier = DRM_FORMAT_MOD_LINEAR};
        const uint32_t mask =
            cases[i].format == PIPE_FORMAT_B8G8R8X8_UNORM ? 0x00ffffffu : 0xffffffffu;
        padded_rows(w, h, pitch, UINT32_C(0x80000000));
        plane_bo_size = (uint64_t)pitch * h;
        /* our own image of the size: the words an ordinary texture of it gets */
        struct pipe_resource own_t = t;
        own_t.bind = PIPE_BIND_SAMPLER_VIEW;
        struct pipe_resource *own = screen.resource_create(&screen, &own_t);
        struct pipe_resource *r =
            screen.resource_from_handle(&screen, &t, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
        CHECK(own && r);
        /* an import takes no POT or apron shadow: neither does our image here */
        poulsback_resource_shadow_disqualify(own);
        uint32_t stride = 0;
        uint64_t size = 0;
        CHECK(!poulsback_resource_layout(r, &stride, &size) && stride == pitch);
        for (size_t k = 0; k < sizeof(wraps) / sizeof(wraps[0]); k++)
            for (unsigned linear = 0; linear < 2; linear++) {
                struct poulsback_fragment_texture words, ordinary;
                bool shadow = true, own_shadow = true;
                const unsigned before = multi_live;
                CHECK(!image_words(&screen, own, cases[i].format, wraps[k], linear, &ordinary,
                                   &own_shadow) &&
                      !own_shadow);
                CHECK(!image_words(&screen, r, cases[i].format, wraps[k], linear, &words, &shadow));
                CHECK(words.width == w && words.height == h &&
                      words.form.result == SGX535_FS_RESULT_U8X4 && !(words.words[0] >> 31));
                /* the unit's sampler state and the USE form are those of our own image */
                CHECK(words.words[0] == ordinary.words[0] && words.words[1] == ordinary.words[1] &&
                      !memcmp(&words.form, &ordinary.form, sizeof(words.form)));
                if (cases[i].natural) {
                    CHECK(!shadow && words.handle == PLANE_HANDLE && words.words[2] == GPU_VA &&
                          multi_live == before);
                    for (uint32_t y = 0; y < h; y += h - 1u)
                        for (uint32_t x = 0; x < w; x += w - 1u) {
                            uint32_t texel;
                            CHECK(pread(multi_memory, &texel, 4, (off_t)y * pitch + x * 4u) == 4);
                            CHECK(texel == (UINT32_C(0x80000000) | y << 16 | x));
                        }
                } else {
                    CHECK(shadow && words.handle != PLANE_HANDLE);
                    copy_matches(words.words, w, h, UINT32_C(0x80000000), NULL, 0, mask);
                }
            }
        if (!cases[i].natural) {
            /* the producer writes new rows: the copy keeps the frame's until another frame */
            struct sgx535_texture_layout layout;
            struct poulsback_ws_image *image = NULL;
            uint64_t gen = 0;
            uint32_t handle_gpu = 0;
            uint64_t va = 0;
            padded_rows(w, h, pitch, UINT32_C(0x40000000));
            CHECK(!poulsback_resource_copy_acquire(r, 0, &layout, &gen, &image) && image);
            CHECK(layout.type == SGX535_TEXTYPE_STRIDE && !layout.explicit_pitch &&
                  layout.width == w && layout.height == h &&
                  layout.level_pitch[0] == ((w + 31u) & ~31u) * 4u);
            CHECK(!poulsback_ws_image_gpu(image, &handle_gpu, &va));
            const uint32_t copy_words[3] = {0,
                                            (uint32_t)SGX535_TEXTYPE_STRIDE << 29 |
                                                (uint32_t)SGX535_TEXFORMAT_B8G8R8A8 << 24 |
                                                (w - 1u) << 12 | (h - 1u),
                                            (uint32_t)va};
            copy_matches(copy_words, w, h, UINT32_C(0x80000000), NULL, 0, mask);
            CHECK(!poulsback_ws_image_unref(image));
            image = NULL;
            CHECK(!poulsback_resource_copy_acquire(r, 1, &layout, &gen, &image) && image);
            copy_matches(copy_words, w, h, UINT32_C(0x40000000), NULL, 0, mask);
            CHECK(!poulsback_ws_image_unref(image));
            image = NULL;
            /* two boxes apart written through maps within the frame: both are in the copy, and the
             * rest, which the producer rewrote, stays the frame's */
            const struct pipe_box boxes[2] = {
                {.x = 1, .y = 0, .width = 3, .height = 2, .depth = 1},
                {.x = (int)w - 2, .y = (int)h - 1, .width = 2, .height = 1, .depth = 1}};
            padded_rows(w, h, pitch, UINT32_C(0x20000000));
            for (unsigned k = 0; k < 2; k++) {
                uint32_t texels[6];
                for (unsigned n = 0; n < (unsigned)(boxes[k].width * boxes[k].height); n++)
                    texels[n] = UINT32_C(0x20000000) |
                                (uint32_t)(boxes[k].y + (int)n / boxes[k].width) << 16 |
                                (uint32_t)(boxes[k].x + (int)n % boxes[k].width);
                cpu_write(&context, r, 0, &boxes[k], texels);
            }
            CHECK(!poulsback_resource_copy_acquire(r, 1, &layout, &gen, &image) && image);
            copy_matches(copy_words, w, h, UINT32_C(0x40000000), boxes, UINT32_C(0x20000000), mask);
            CHECK(!poulsback_ws_image_unref(image));
        } else {
            struct sgx535_texture_layout layout;
            struct poulsback_ws_image *image = NULL;
            uint64_t gen = 0;
            CHECK(poulsback_resource_copy_acquire(r, 0, &layout, &gen, &image) == -EOPNOTSUPP &&
                  !image);
        }
        screen.resource_destroy(&screen, r);
        screen.resource_destroy(&screen, own);
    }
    /* a scanout-only padded import is accepted as before, and takes no copy until sampled; an
     * import too wide to sample (2560) keeps its pitch and is still not sampled */
    struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                              .width0 = 100,
                              .height0 = 4,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SCANOUT | PIPE_BIND_RENDER_TARGET};
    struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_FD,
                                   .handle = (unsigned)fd,
                                   .stride = 16384u + 128u,
                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                   .modifier = DRM_FORMAT_MOD_LINEAR};
    const unsigned live = multi_live;
    plane_bo_size = (uint64_t)handle.stride * 4u;
    struct pipe_resource *r = screen.resource_from_handle(&screen, &t, &handle, 0);
    CHECK(r && multi_live == live);
    screen.resource_destroy(&screen, r);
    t.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
    t.width0 = 2560;
    handle.stride = 20480u + 128u;
    plane_bo_size = (uint64_t)handle.stride * 4u;
    r = screen.resource_from_handle(&screen, &t, &handle, 0);
    CHECK(r);
    struct poulsback_fragment_texture words;
    bool shadow = false;
    CHECK(image_words(&screen, r, t.format, PIPE_TEX_WRAP_CLAMP_TO_EDGE, false, &words, &shadow) ==
              -EOPNOTSUPP &&
          multi_live == live);
    screen.resource_destroy(&screen, r);
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live);
    multi_bo = plane_mode = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}

/* Such an import as a render target. The frame writer ends a linear frame only at its own pitch, so
 * a target with wider rows is refused before a frame opens, beside a wider depth attachment (a
 * mixed framebuffer) too: its clear is skipped and named, and the context goes on to draw into the
 * next target. */
static void padded_target(int fd)
{
    static const struct {
        uint32_t pitch;
        bool deep, drawn; /* DEEP: with a wider depth attachment */
    } cases[] = {{640, false, false}, {512, false, true}, {640, true, false}, {512, true, true}};
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-padded-target", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    plane_mode = multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 8u << 20; /* the import's pages first */
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    engine_alloc = false;
    struct pipe_resource *depth =
        cpu_make(&screen, PIPE_FORMAT_Z24X8_UNORM, 200, 60, 0, PIPE_BIND_DEPTH_STENCIL);
    engine_alloc = true;
    const struct pipe_framebuffer_state empty = {0};
    const union pipe_color_union grey = {.f = {0.5f, 0.5f, 0.5f, 1.0f}};
    for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = 100,
                                        .height0 = 60,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_FD,
                                       .handle = (unsigned)fd,
                                       .stride = cases[i].pitch,
                                       .format = t.format,
                                       .modifier = DRM_FORMAT_MOD_LINEAR};
        plane_bo_size = (uint64_t)cases[i].pitch * t.height0;
        struct pipe_resource *r =
            screen.resource_from_handle(&screen, &t, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
        CHECK(r);
        struct pipe_framebuffer_state fb = {.width = 100,
                                            .height = 60,
                                            .nr_cbufs = 1,
                                            .cbufs = {{.texture = r, .format = r->format}}};
        if (cases[i].deep)
            fb.zsbuf = (struct pipe_surface){.texture = depth, .format = depth->format};
        const unsigned jobs = frame_submits;
        const uint64_t skipped = c->skipped;
        p->set_framebuffer_state(p, &fb);
        p->clear(p, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &grey, 1.0, 0);
        p->flush(p, NULL, 0);
        CHECK(!c->error && !c->frame && frame_submits - jobs == cases[i].drawn &&
              c->skipped - skipped == !cases[i].drawn);
        CHECK(cases[i].drawn || !strcmp(c->refusal, "a colour target level, size or row pitch "
                                                    "without a form"));
        p->set_framebuffer_state(p, &empty);
        pipe_resource_reference(&r, NULL);
    }
    /* one over 2048 is drawn through its stage, whose copies take the rows as they are */
    const struct pipe_resource wide = {.target = PIPE_TEXTURE_2D,
                                       .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                       .width0 = 3000,
                                       .height0 = 60,
                                       .depth0 = 1,
                                       .array_size = 1,
                                       .bind = PIPE_BIND_RENDER_TARGET};
    struct winsys_handle rows = {.type = WINSYS_HANDLE_TYPE_FD,
                                 .handle = (unsigned)fd,
                                 .stride = 16256,
                                 .format = wide.format,
                                 .modifier = DRM_FORMAT_MOD_LINEAR};
    plane_bo_size = (uint64_t)rows.stride * wide.height0;
    struct pipe_resource *window =
        screen.resource_from_handle(&screen, &wide, &rows, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    const struct pipe_framebuffer_state fb = {
        .width = 3000,
        .height = 60,
        .nr_cbufs = 1,
        .cbufs = {{.texture = window, .format = wide.format}}};
    CHECK(window && !poulsback_context_level_target(c, window, 0, 0));
    engine_alloc = false; /* the stage is an image of the 2D class */
    p->set_framebuffer_state(p, &fb);
    engine_alloc = true;
    CHECK(!c->error && c->wide.active && poulsback_context_target_supported(c));
    p->set_framebuffer_state(p, &empty);
    pipe_resource_reference(&window, NULL);
    pipe_resource_reference(&depth, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live &&
          !context_live && !indices_live);
    plane_mode = multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}

/* A compositor's GBM device on its KMS fd asks for each plane's KMS handle of a client's NV12
 * dma-buf to make a framebuffer of it (Weston's overlay views). Mesa's GBM import and its EGL import
 * (the GL renderer's) both reach resource_from_handle of one screen, since EGL on a GBM device takes
 * GBM's screen (platform_drm.c), so the two NV12 imports here are those two paths: one image, one
 * PRIME import into the KMS fd, closed at the image's last reference whichever import goes first. */
static void video_plane_kms(int fd)
{
    enum { W = 1920, H = 1080, PITCH = 2048, UV = PITCH * 1088 };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource y = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_R8_UNORM,
                              .width0 = W,
                              .height0 = H,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource uv = y;
    uv.format = PIPE_FORMAT_R8G8_UNORM;
    uv.width0 = W / 2;
    uv.height0 = H / 2;
    struct winsys_handle hy = {.type = WINSYS_HANDLE_TYPE_FD,
                               .handle = (unsigned)fd,
                               .stride = PITCH,
                               .format = PIPE_FORMAT_NV12,
                               .modifier = DRM_FORMAT_MOD_INVALID};
    struct winsys_handle huv = hy;
    huv.plane = 1;
    huv.offset = UV;
    const unsigned usage = PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE;
    struct winsys_handle h;
    char said[256];
    plane_mode = video_kms = true;
    kms_primary_fd = -1;
    kms_video_source = PLANE_HANDLE;
    plane_bo_size = (uint64_t)PITCH * 1088 * 3 / 2;
    plane_imports = plane_closes = kms_video_imports = kms_video_closes = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain) && kms_primary_fd >= 0);
#define NV12(out)                                                                                  \
    do {                                                                                           \
        struct pipe_resource *second = screen.resource_from_handle(&screen, &uv, &huv, 0);         \
        y.next = second;                                                                           \
        out = second ? screen.resource_from_handle(&screen, &y, &hy, 0) : NULL;                    \
        y.next = NULL;                                                                             \
        CHECK(out && out->next == second);                                                         \
    } while (0)
#define KMS(resource, index)                                                                       \
    (h = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS, .handle = 77, .plane = index},     \
     screen.resource_get_handle(&screen, NULL, resource, &h, usage))
    struct pipe_resource *gbm, *egl;
    NV12(gbm);
    /* a mapped plane refuses, reported, before any import */
    struct poulsback_ws_image *image;
    uint32_t offset;
    void *cpu;
    uint64_t bytes;
    CHECK(!poulsback_resource_image_acquire_at(gbm, &image, &offset) &&
          !poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_READ_WRITE, &cpu, &bytes));
    err_begin();
    const bool mapped_given = KMS(gbm, 0);
    err_end(said, sizeof(said));
    CHECK(!mapped_given && h.handle == 77 && strstr(said, "refused (-16)") && !kms_video_imports);
    poulsback_ws_image_cpu_end(image);
    CHECK(!poulsback_ws_image_unref(image));
    /* both planes: the one handle, each plane's own pitch and offset, LINEAR; nothing on stderr */
    uint64_t value = 0;
    err_begin();
    CHECK(KMS(gbm, 1));
    const struct winsys_handle chroma = h;
    CHECK(KMS(gbm, 0));
    CHECK(screen.resource_get_param(&screen, NULL, gbm, 0, 0, 0,
                                    PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS, usage, &value));
    err_end(said, sizeof(said));
    CHECK(!said[0] && kms_video_imports == 1 && value == VIDEO_KMS_HANDLE);
    CHECK(h.handle == VIDEO_KMS_HANDLE && h.stride == PITCH && !h.offset &&
          h.modifier == DRM_FORMAT_MOD_LINEAR && h.format == PIPE_FORMAT_R8_UNORM &&
          h.size == plane_bo_size);
    CHECK(chroma.handle == VIDEO_KMS_HANDLE && chroma.stride == PITCH && chroma.offset == UV &&
          chroma.modifier == DRM_FORMAT_MOD_LINEAR && chroma.format == PIPE_FORMAT_R8G8_UNORM);
    /* the chroma resource is its own plane 0; past the last plane, an FD of a plane and a layer
     * refuse */
    CHECK(KMS(gbm->next, 0) && h.handle == VIDEO_KMS_HANDLE && h.offset == UV);
    err_begin();
    CHECK(!KMS(gbm, 2) && h.handle == 77 && !KMS(gbm->next, 1) && h.handle == 77);
    h = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS, .handle = 77, .layer = 1};
    CHECK(!screen.resource_get_handle(&screen, NULL, gbm, &h, usage) && h.handle == 77);
    h = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_FD, .handle = 77};
    CHECK(!screen.resource_get_handle(&screen, NULL, gbm, &h, usage) && h.handle == 77);
    err_end(said, sizeof(said));
    CHECK(kms_video_imports == 1);
    /* EGL's import of the same dma-buf shares the image and its handle; dropping GBM's keeps it */
    NV12(egl);
    CHECK(plane_imports == 4 && KMS(egl, 1) && h.handle == VIDEO_KMS_HANDLE &&
          kms_video_imports == 1);
    pipe_resource_reference(&gbm, NULL);
    CHECK(!kms_video_closes && !plane_closes);
    CHECK(KMS(egl, 0) && h.handle == VIDEO_KMS_HANDLE && kms_video_imports == 1);
    pipe_resource_reference(&egl, NULL);
    CHECK(kms_video_closes == 1 && plane_closes == 1);
    /* a VA export's separate layers (two resources): dropping plane 1, then plane 0, closes the
     * handle once, at the last */
    struct winsys_handle ylayer = hy, uvlayer = huv;
    ylayer.format = PIPE_FORMAT_R8_UNORM, uvlayer.format = PIPE_FORMAT_R8G8_UNORM;
    ylayer.modifier = uvlayer.modifier = DRM_FORMAT_MOD_LINEAR;
    uvlayer.plane = 0;
    struct pipe_resource *luma = screen.resource_from_handle(&screen, &y, &ylayer, 0);
    struct pipe_resource *chroma_layer = screen.resource_from_handle(&screen, &uv, &uvlayer, 0);
    CHECK(luma && chroma_layer && KMS(chroma_layer, 0) && h.offset == UV && KMS(luma, 0) &&
          h.handle == VIDEO_KMS_HANDLE && kms_video_imports == 2);
    screen.resource_destroy(&screen, chroma_layer);
    CHECK(kms_video_closes == 1);
    screen.resource_destroy(&screen, luma);
    CHECK(kms_video_closes == 2 && plane_closes == 2);
    /* a failed export or import: reported, no handle, no descriptor left; the next request
     * imports */
    NV12(gbm);
    const unsigned fds = open_fds();
    kms_video_export_fail = true;
    err_begin();
    CHECK(!KMS(gbm, 0) && h.handle == 77);
    err_end(said, sizeof(said));
    kms_video_export_fail = false;
    CHECK(strstr(said, "refused (-5)") && open_fds() == fds && kms_video_imports == 2);
    kms_video_import_fail = true;
    err_begin();
    CHECK(!KMS(gbm, 1) && h.handle == 77);
    err_end(said, sizeof(said));
    kms_video_import_fail = false;
    CHECK(strstr(said, "refused (-5)") && open_fds() == fds && kms_video_imports == 2);
    CHECK(KMS(gbm, 1) && h.handle == VIDEO_KMS_HANDLE && kms_video_imports == 3 &&
          open_fds() == fds);
    pipe_resource_reference(&gbm, NULL);
    CHECK(kms_video_closes == 3 && !poulsback_resource_domain_destroy(domain));
    /* Mesa asks resource_get_param first, with a planar image's plane index (dri2_query_image):
     * each plane's handle, pitch, offset and modifier, and the plane count, come from there with
     * nothing on stderr and no domain error; past the last plane refuses */
    kms_primary_fd = -1; /* the destroyed domain left the screen bare */
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain) && kms_primary_fd >= 0);
    NV12(gbm);
#define PARAM(index, param)                                                                        \
    (value = 77, screen.resource_get_param(&screen, NULL, gbm, index, 0, 0,                        \
                                           PIPE_RESOURCE_PARAM_##param, usage, &value))
    err_begin();
    CHECK(PARAM(1, HANDLE_TYPE_KMS) && value == VIDEO_KMS_HANDLE);
    CHECK(PARAM(1, STRIDE) && value == PITCH && PARAM(1, OFFSET) && value == UV);
    CHECK(PARAM(1, MODIFIER) && value == DRM_FORMAT_MOD_LINEAR);
    CHECK(PARAM(0, STRIDE) && value == PITCH && PARAM(0, OFFSET) && value == 0);
    CHECK(PARAM(0, NPLANES) && value == 2 && PARAM(1, NPLANES) && value == 2);
    CHECK(screen.resource_get_param(&screen, NULL, gbm->next, 0, 0, 0, PIPE_RESOURCE_PARAM_NPLANES,
                                    usage, &value) &&
          value == 1);
    err_end(said, sizeof(said));
    CHECK(!said[0] && !poulsback_resource_domain_error(domain) && kms_video_imports == 4);
    err_begin();
    CHECK(!PARAM(2, HANDLE_TYPE_KMS) && value == 77 && !PARAM(2, STRIDE) && value == 77);
    err_end(said, sizeof(said));
    CHECK(poulsback_resource_domain_error(domain));
#undef PARAM
    pipe_resource_reference(&gbm, NULL);
    CHECK(kms_video_closes == 4 && !poulsback_resource_domain_destroy(domain));
    /* a client's window buffer (BGRX, one plane) imported on the KMS fd: write-combined (a Wayland
     * EGL window's, a SCANOUT one too), its framebuffer's handle (Weston's overlay or primary view
     * of a game); write-back, unsupported, answered with nothing on stderr */
    {
        struct pipe_resource win = y;
        win.format = PIPE_FORMAT_B8G8R8X8_UNORM;
        win.width0 = 640, win.height0 = 480;
        struct winsys_handle hw = {.type = WINSYS_HANDLE_TYPE_FD,
                                   .handle = (unsigned)fd,
                                   .stride = 2560,
                                   .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                                   .modifier = DRM_FORMAT_MOD_LINEAR};
        const unsigned imports = kms_video_imports, closes = kms_video_closes;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        plane_bo_class = POULSBACK_BO_CLASS_2D;
        struct pipe_resource *wb = screen.resource_from_handle(&screen, &win, &hw, 0);
        err_begin();
        const bool wb_given = wb && KMS(wb, 0);
        err_end(said, sizeof(said));
        CHECK(wb && !wb_given && h.handle == 77 && !said[0] && kms_video_imports == imports);
        pipe_resource_reference(&wb, NULL);
        plane_bo_flags = POULSBACK_BO_CPU_WC;
        struct pipe_resource *wc = screen.resource_from_handle(&screen, &win, &hw, 0);
        CHECK(wc && KMS(wc, 0) && h.handle == VIDEO_KMS_HANDLE && h.stride == 2560 && !h.offset &&
              kms_video_imports == imports + 1);
        pipe_resource_reference(&wc, NULL);
        plane_bo_flags = 0, plane_bo_class = POULSBACK_BO_CLASS_GENERAL;
        CHECK(kms_video_closes == closes + 1 && !poulsback_resource_domain_destroy(domain));
    }
    /* a render node (no KMS fd): unsupported, answered with nothing on stderr */
    video_kms = false;
    struct pipe_screen node = {0};
    CHECK(!poulsback_resource_domain_create(&node, fd, &domain));
    struct pipe_resource *second = node.resource_from_handle(&node, &uv, &huv, 0);
    y.next = second;
    gbm = second ? node.resource_from_handle(&node, &y, &hy, 0) : NULL;
    y.next = NULL;
    CHECK(gbm);
    h = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS, .handle = 77};
    err_begin();
    const bool node_given = node.resource_get_handle(&node, NULL, gbm, &h, usage);
    err_end(said, sizeof(said));
    CHECK(!node_given && h.handle == 77 && !said[0] && kms_video_imports == 5);
    /* its layout is stored: pitch, offset and modifier of each plane are answered all the same */
#define NODE_PARAM(index, param)                                                                   \
    (value = 77, node.resource_get_param(&node, NULL, gbm, index, 0, 0,                            \
                                         PIPE_RESOURCE_PARAM_##param, usage, &value))
    err_begin();
    CHECK(NODE_PARAM(0, STRIDE) && value == PITCH && NODE_PARAM(0, OFFSET) && value == 0);
    CHECK(NODE_PARAM(1, STRIDE) && value == PITCH && NODE_PARAM(1, OFFSET) && value == UV);
    CHECK(NODE_PARAM(1, MODIFIER) && value == DRM_FORMAT_MOD_LINEAR);
    CHECK(!NODE_PARAM(0, HANDLE_TYPE_KMS) && value == 77 && !NODE_PARAM(2, STRIDE) && value == 77);
    err_end(said, sizeof(said));
    CHECK(!said[0] && kms_video_imports == 5);
#undef NODE_PARAM
    pipe_resource_reference(&gbm, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain));
#undef KMS
#undef NV12
    plane_mode = false;
    kms_primary_fd = -1;
    kms_video_source = 0;
    syncs = 0;
}

/* A storage image's KMS handle checks the jobs that use it first, as a scanout image's does: a
 * held render refuses with no import and keeps its hold; a running job does not refuse (KMS waits
 * on the BO's fences), and the handle is closed at the image's last reference. */
static void video_kms_jobs(int fd)
{
    struct poulsback_ws *ws = NULL;
    struct poulsback_ws_render *render = NULL;
    struct poulsback_ws_image *dst = NULL, *src = NULL;
    const struct poulsback_ws_copy_view to = {
        .offset = 8, .stride = 128, .width = 1, .height = 1, .span = 4};
    const struct poulsback_ws_copy_view from = {
        .stride = 128, .width = 1, .height = 1, .span = 128};
    struct poulsback_ws_storage_info dst_storage, src_storage;
    struct pipe_fence_handle *fence = NULL;
    enum poulsback_publication publication;
    uint32_t handle = 77;
    multi_memory = memfd_create("poulsback-video-kms", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = video_kms = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    kms_primary_fd = -1;
    kms_video_imports = kms_video_closes = 0;
    CHECK(!poulsback_ws_create(fd, &ws) && kms_primary_fd >= 0);
    CHECK(!poulsback_ws_image_create_storage(ws, 128, POULSBACK_WS_PLACEMENT_WB, &dst));
    CHECK(!poulsback_ws_image_create_storage(ws, 128, POULSBACK_WS_PLACEMENT_WB, &src));
    CHECK(!poulsback_ws_image_storage_info(dst, &dst_storage));
    CHECK(!poulsback_ws_image_storage_info(src, &src_storage));
    copy_view_dst = dst_storage.handle;
    copy_view_src = kms_video_source = src_storage.handle;
    copy_view_check = true;
    depth_sampling = engine_alloc = frame_addresses = true;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_ws_render_create(ws, NULL, NULL, &render));
    CHECK(!poulsback_ws_render_copy_views(render, dst, &to, src, &from, &fence, &publication) &&
          fence && publication == POULSBACK_PUBLICATION_CONFIRMED);
    const pid_t held = fork();
    CHECK(held >= 0);
    if (!held) {
        struct poulsback_lost_view view;
        poulsback_lost_view_init(&view);
        kms_fence_status = -EIO;
        CHECK(poulsback_ws_image_kms_handle(src, &handle) == -EIO && handle == 77);
        CHECK(poulsback_lost_status(&view) == PIPE_UNKNOWN_CONTEXT_RESET);
        CHECK(poulsback_ws_render_error(render) == -EIO && poulsback_ws_image_gpu_busy(src) &&
              !kms_video_imports);
        _exit(0);
    }
    int status;
    CHECK(waitpid(held, &status, 0) == held && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!poulsback_ws_image_kms_handle(src, &handle) && handle == VIDEO_KMS_HANDLE &&
          poulsback_ws_image_gpu_busy(src) && kms_video_imports == 1);
    poulsback_fence_reference(&fence, NULL);
    CHECK(!poulsback_ws_render_reap(render) && !poulsback_ws_render_destroy(render));
    CHECK(!poulsback_ws_image_unref(src) && kms_video_closes == 1);
    CHECK(!poulsback_ws_image_unref(dst) && kms_video_closes == 1);
    CHECK(!poulsback_ws_destroy(ws) && !multi_live && !engine_live && !indices_live);
    copy_view_check = depth_sampling = engine_alloc = frame_addresses = multi_bo = video_kms =
        false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    kms_primary_fd = -1;
    kms_video_source = 0;
    syncs = 0;
}

static void scanout_kms_fixture(int fd)
{
    struct pipe_screen screen = {.fence_finish = kms_job_finish};
    struct poulsback_resource_domain *d = NULL;
    struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_B8G8R8X8_UNORM,
                              .width0 = 64,
                              .height0 = 64,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SCANOUT | PIPE_BIND_RENDER_TARGET};
    struct winsys_handle h = {.type = WINSYS_HANDLE_TYPE_KMS};
    uint64_t value = 0;
    kms_fixture_mode = true;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &d));
    struct pipe_resource *r = screen.resource_create(&screen, &t);
    CHECK(r && kms_create_count == 1);
    CHECK(screen.resource_get_handle(&screen, NULL, r, &h, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE));
    CHECK(h.handle == 51 && h.stride == 256 && h.modifier == POULSBACK_IMAGE_MOD_LINEAR);
    CHECK(screen.resource_get_param(&screen, NULL, r, 0, 0, 0, PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS,
                                    PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE, &value) &&
          value == 51);
    struct poulsback_ws_image *mapped = NULL;
    void *cpu;
    uint64_t bytes;
    CHECK(!poulsback_resource_image_acquire(r, &mapped));
    CHECK(!poulsback_ws_image_cpu_begin(mapped, POULSBACK_WS_CPU_READ_WRITE, &cpu, &bytes));
    h.handle = 77;
    CHECK(!screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 77);
    poulsback_ws_image_cpu_end(mapped);
    CHECK(!poulsback_ws_image_unref(mapped));
    CHECK(screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 51);
    CHECK(!kms_primary_closes && !kms_private_closes);
    struct winsys_handle foreign = {.type = WINSYS_HANDLE_TYPE_FD,
                                    .handle = (uint32_t)fd,
                                    .stride = 256,
                                    .modifier = POULSBACK_IMAGE_MOD_LINEAR};
    struct pipe_resource *alias = screen.resource_from_handle(&screen, &t, &foreign, 0);
    CHECK(alias);
    struct winsys_handle alias_kms = {.type = WINSYS_HANDLE_TYPE_KMS};
    CHECK(screen.resource_get_handle(&screen, NULL, alias, &alias_kms, 0) &&
          alias_kms.handle == 51);
    struct poulsback_ws_image *busy_image = NULL;
    struct poulsback_ws_render *render = NULL;
    struct pipe_fence_handle *fence = NULL;
    enum poulsback_publication publication;
    const struct poulsback_engine_copy copy = {
        .x = 3, .y = 4, .width = 7, .height = 8, .src_x = 1, .src_y = 2};
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    depth_sampling = engine_alloc = frame_addresses = true;
    CHECK(!poulsback_resource_image_acquire(r, &busy_image));
    CHECK(!poulsback_resource_render_create(&screen, &render));
    slot_pending = true;
    CHECK(!poulsback_ws_render_copy(render, busy_image, busy_image, &copy, &fence, &publication));
    CHECK(publication == POULSBACK_PUBLICATION_CONFIRMED && fence &&
          poulsback_ws_image_gpu_busy(busy_image));
    h.handle = 77;
    CHECK(screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 51);
    CHECK(poulsback_ws_image_cpu_begin(busy_image, POULSBACK_WS_CPU_READ_WRITE, &cpu, &bytes) ==
          -EBUSY);
    kms_fence_query_error = EINTR;
    h.handle = 77;
    CHECK(!screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 77 &&
          !poulsback_ws_render_error(render));
    kms_fence_query_error = 0;
    const pid_t failed = fork();
    CHECK(failed >= 0);
    if (!failed) {
        kms_fence_status = -EIO;
        h.handle = 77;
        CHECK(!screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 77);
        CHECK(poulsback_ws_render_error(render) == -EIO);
        CHECK(poulsback_ws_image_gpu_busy(busy_image));
        /* an FD export of the held image waits once, learns the failure and refuses */
        struct winsys_handle held_fd = {.type = WINSYS_HANDLE_TYPE_FD, .handle = 77};
        CHECK(!screen.resource_get_handle(&screen, NULL, r, &held_fd, 0) && held_fd.handle == 77 &&
              kms_job_waits == 1);
        CHECK(poulsback_ws_image_gpu_busy(busy_image));
        _exit(0);
    }
    int failed_status;
    CHECK(waitpid(failed, &failed_status, 0) == failed && WIFEXITED(failed_status) &&
          !WEXITSTATUS(failed_status));
    const pid_t unknown = fork();
    CHECK(unknown >= 0);
    if (!unknown) {
        kms_fence_query_error = EBADF;
        h.handle = 77;
        CHECK(!screen.resource_get_handle(&screen, NULL, r, &h, 0) && h.handle == 77);
        CHECK(poulsback_ws_render_error(render) == -EBADF);
        CHECK(poulsback_ws_image_gpu_busy(busy_image));
        _exit(0);
    }
    int unknown_status;
    CHECK(waitpid(unknown, &unknown_status, 0) == unknown && WIFEXITED(unknown_status) &&
          !WEXITSTATUS(unknown_status));
    /* An FD export waits for the image's job instead of refusing: one wait on the BO's
     * fence, then the dma-buf of the idle image. */
    struct winsys_handle busy_fd = {.type = WINSYS_HANDLE_TYPE_FD, .handle = 77};
    CHECK(screen.resource_get_handle(&screen, NULL, r, &busy_fd, 0) && kms_job_waits == 1 &&
          !poulsback_ws_image_gpu_busy(busy_image));
    CHECK(busy_fd.stride == 256 && busy_fd.modifier == POULSBACK_IMAGE_MOD_LINEAR &&
          !close((int)busy_fd.handle));
    poulsback_fence_reference(&fence, NULL);
    CHECK(!poulsback_ws_render_reap(render));
    CHECK(!poulsback_ws_render_destroy(render) && !engine_live && !context_live && !indices_live);
    CHECK(!poulsback_ws_image_unref(busy_image));
    depth_sampling = engine_alloc = frame_addresses = false;
    screen.resource_destroy(&screen, r);
    CHECK(!kms_primary_closes && !kms_private_closes);
    screen.resource_destroy(&screen, alias);
    CHECK(kms_primary_closes == 1 && kms_private_closes == 1);
    kms_prime_export_fail = true;
    CHECK(!screen.resource_create(&screen, &t));
    kms_prime_export_fail = false;
    CHECK(kms_primary_closes == 2 && kms_private_closes == 1);
    kms_prime_import_fail = true;
    CHECK(!screen.resource_create(&screen, &t));
    kms_prime_import_fail = false;
    CHECK(kms_primary_closes == 3 && kms_private_closes == 1);
    kms_bad_bo_size = true;
    CHECK(!screen.resource_create(&screen, &t));
    kms_bad_bo_size = false;
    CHECK(kms_primary_closes == 4 && kms_private_closes == 1);
    r = screen.resource_create(&screen, &t);
    CHECK(r);
    struct poulsback_ws_image *retained = NULL;
    CHECK(!poulsback_resource_image_acquire(r, &retained));
    screen.resource_destroy(&screen, r);
    kms_primary_close_fail = true;
    CHECK(poulsback_ws_image_unref(retained) == -EIO);
    CHECK(kms_primary_closes == 5 && kms_private_closes == 2);
    uint32_t closed_handle = 77;
    uint64_t closed_va = 77;
    struct poulsback_ws_storage_info closed_storage = {77, 77};
    int closed_fd = -1;
    CHECK(poulsback_ws_image_ref(retained) == -EIO);
    CHECK(poulsback_ws_image_gpu(retained, &closed_handle, &closed_va) == -EIO &&
          closed_handle == 77 && closed_va == 77);
    CHECK(poulsback_ws_image_storage_info(retained, &closed_storage) == -EIO &&
          closed_storage.handle == 77 && closed_storage.bytes == 77);
    CHECK(poulsback_ws_image_kms_handle(retained, &closed_handle) == -EIO && closed_handle == 77);
    CHECK(poulsback_ws_image_export(retained, &closed_fd) == -EIO && closed_fd == -1);
    CHECK(poulsback_ws_image_cpu_begin(retained, POULSBACK_WS_CPU_READ_WRITE, &cpu, &bytes) ==
          -EIO);
    CHECK(poulsback_resource_domain_destroy(d) == -EBUSY);
    kms_primary_close_fail = false;
    CHECK(!poulsback_ws_image_unref(retained));
    CHECK(kms_primary_closes == 6 && kms_private_closes == 2);
    alias = screen.resource_from_handle(&screen, &t, &foreign, 0);
    CHECK(alias);
    alias_kms = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS, .handle = 77};
    /* refused without a stderr line: GBM and wlroots probe every buffer this way */
    char probe_said[256];
    err_begin();
    const bool probe_given = screen.resource_get_handle(&screen, NULL, alias, &alias_kms, 0);
    err_end(probe_said, sizeof(probe_said));
    CHECK(!probe_given && alias_kms.handle == 77 && !probe_said[0]);
    /* a live image without a KMS handle refuses the request as unsupported, not invalid */
    struct poulsback_ws_image *plain = NULL;
    closed_handle = 77;
    CHECK(!poulsback_resource_image_acquire(alias, &plain) &&
          poulsback_ws_image_kms_handle(plain, &closed_handle) == -EOPNOTSUPP &&
          closed_handle == 77 && !poulsback_ws_image_unref(plain));
    screen.resource_destroy(&screen, alias);
    CHECK(kms_primary_closes == 6 && kms_private_closes == 3);
    /* A SHARED image of the mode's layout (a Wayland back buffer its compositor may show without
     * asking for SCANOUT use) is a SCANOUT image too, BGRA as BGRX. */
    const pid_t shared = fork();
    CHECK(shared >= 0);
    if (!shared) {
        const unsigned made = kms_create_count;
        struct pipe_resource s = t;
        s.bind = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
        s.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        CHECK(screen.resource_create(&screen, &s) && kms_create_count == made + 1);
        /* Only the mode's layout: a SHARED image of another size keeps write-back storage
         * (the plain 2D BO mock refuses a SCANOUT flag and any other than expected_flags). */
        s.width0 = t.width0 / 2;
        expected_bytes = 8192, live_bytes = 0;
        struct pipe_resource *half = screen.resource_create(&screen, &s);
        CHECK(half && kms_create_count == made + 1);
        screen.resource_destroy(&screen, half);
        /* A failed SCANOUT creation of a SHARED image keeps it write-back;
         * one bound for scanout still fails. */
        s.width0 = t.width0;
        expected_bytes = 16384;
        kms_scanout_create_errno = ENOMEM;
        CHECK(screen.resource_create(&screen, &s) && kms_create_count == made + 1 &&
              live_bytes == 16384 && !kms_scanout_create_errno);
        kms_scanout_create_errno = ENOMEM;
        CHECK(!screen.resource_create(&screen, &t) && !kms_scanout_create_errno);
        _exit(0);
    }
    int shared_status;
    CHECK(waitpid(shared, &shared_status, 0) == shared && WIFEXITED(shared_status) &&
          !WEXITSTATUS(shared_status));
    /* A window image a Wayland compositor shows (SHARED with PIPE_BIND_CUSTOM, the vendor patch's
     * mark: a Wayland EGL window's, bound for scanout by a scanout tranche or not, or an Xwayland
     * window's DRI3 back buffer, always bound for scanout) is a WC image at any size but the
     * mode's, where it is a SCANOUT one, and its refused SCANOUT creation retries WC. A GBM buffer
     * (no mark), an X11 DRI3 back buffer on Xorg (bound for scanout, no mark) and the mark without
     * SHARED stay write-back. */
    const pid_t back = fork();
    CHECK(back >= 0);
    if (!back) {
        const unsigned made = kms_create_count;
        const unsigned window =
            PIPE_BIND_SHARED | PIPE_BIND_CUSTOM | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
        const struct {
            unsigned bind;
            uint32_t flags;
        } binds[] = {
            {window, POULSBACK_BO_CPU_WC},
            {window & ~PIPE_BIND_CUSTOM, 0},
            {window | PIPE_BIND_SCANOUT, POULSBACK_BO_CPU_WC},
            {(window & ~PIPE_BIND_CUSTOM) | PIPE_BIND_SCANOUT, 0},
            {window & ~PIPE_BIND_SHARED, 0},
        };
        struct pipe_resource b = t;
        b.width0 = t.width0 / 2;
        expected_bytes = 8192;
        for (unsigned i = 0; i < sizeof(binds) / sizeof(binds[0]); i++) {
            b.bind = binds[i].bind;
            expected_flags = binds[i].flags, live_bytes = 0;
            struct pipe_resource *made_r = screen.resource_create(&screen, &b);
            CHECK(made_r && live_bytes == 8192 && kms_create_count == made);
            screen.resource_destroy(&screen, made_r);
        }
        b.bind = window;
        b.width0 = t.width0;
        struct pipe_resource *made_r = screen.resource_create(&screen, &b);
        CHECK(made_r && kms_create_count == made + 1);
        screen.resource_destroy(&screen, made_r);
        expected_bytes = 16384, live_bytes = 0, expected_flags = POULSBACK_BO_CPU_WC;
        kms_scanout_create_errno = ENOMEM;
        char said[256];
        err_begin();
        made_r = screen.resource_create(&screen, &b);
        err_end(said, sizeof(said));
        CHECK(made_r && kms_create_count == made + 1 && live_bytes == 16384 &&
              !kms_scanout_create_errno);
        CHECK(strstr(said, "SCANOUT image 64x64 refused") && strstr(said, "), write-combined\n"));
        screen.resource_destroy(&screen, made_r);
        _exit(0);
    }
    int back_status;
    CHECK(waitpid(back, &back_status, 0) == back && WIFEXITED(back_status) &&
          !WEXITSTATUS(back_status));
    /* wlroots' output primaries and cursors come from an empty lease (its allocator fd): bound for
     * scanout, they are SCANOUT images at any size, lit or dark. Sway's
     * output off leaves DISPLAY_INFO all zero, and the re-enable's new primaries were
     * write-back, which ADDFB2 refuses (measured on a device). */
    const pid_t lease = fork();
    CHECK(lease >= 0);
    if (!lease) {
        struct pipe_resource p = t; /* 128 x 32: one row past the cursor, the fixture's 16 KiB */
        p.width0 = 128, p.height0 = 32;
        p.bind = PIPE_BIND_SCANOUT | PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
        struct poulsback_resource_domain *ld = NULL;
        struct pipe_screen ls = {.fence_finish = kms_job_finish};
        kms_display_dark = true;
        kms_lease_objects = 0;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        const unsigned made = kms_create_count;
        struct pipe_resource *primary = ls.resource_create(&ls, &p);
        struct winsys_handle ph = {.type = WINSYS_HANDLE_TYPE_KMS};
        CHECK(primary && kms_create_count == made + 1);
        CHECK(
            ls.resource_get_handle(&ls, NULL, primary, &ph, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) &&
            ph.handle == 51 && ph.stride == 512);
        ls.resource_destroy(&ls, primary);
        /* lit at another mode (sway's mode change): the same */
        kms_display_dark = false;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 2);
        ls.resource_destroy(&ls, primary);
        kms_display_dark = true;
        /* the cursor plane's size is one too (wlroots' hardware cursor): a SCANOUT
         * image with a KMS handle, which ADDFB2 and the cursor plane take */
        struct pipe_resource *cursor = ls.resource_create(&ls, &t);
        ph = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS};
        CHECK(cursor && kms_create_count == made + 3);
        CHECK(ls.resource_get_handle(&ls, NULL, cursor, &ph, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) &&
              ph.handle == 51 && ph.stride == 256);
        ls.resource_destroy(&ls, cursor);
        /* as wlroots asks for it: BGRA, SCANOUT | SHARED */
        struct pipe_resource argb = t;
        argb.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        argb.bind = PIPE_BIND_SCANOUT | PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
        cursor = ls.resource_create(&ls, &argb);
        CHECK(cursor && kms_create_count == made + 4);
        ls.resource_destroy(&ls, cursor);
        /* its failed SCANOUT creation fails: a write-back cursor is refused at ADDFB2, and
         * wlroots then hides an engaged pointer instead of keeping its last image */
        kms_scanout_create_errno = ENOMEM;
        CHECK(!ls.resource_create(&ls, &t) && !kms_scanout_create_errno &&
              kms_create_count == made + 4);
        /* a primary's failed SCANOUT creation keeps the write-back image */
        kms_scanout_create_errno = ENOMEM;
        expected_bytes = 16384, live_bytes = 0;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 4 && !kms_scanout_create_errno &&
              live_bytes == 16384);
        ls.resource_destroy(&ls, primary);
        /* SHARED alone is not asked for scanout, at a primary's or the cursor's size */
        p.bind = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
        expected_bytes = 16384, live_bytes = 0;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 4);
        ls.resource_destroy(&ls, primary);
        struct pipe_resource c = t;
        c.bind = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
        expected_bytes = 16384, live_bytes = 0;
        cursor = ls.resource_create(&ls, &c);
        CHECK(cursor && kms_create_count == made + 4);
        ls.resource_destroy(&ls, cursor);
        CHECK(!poulsback_resource_domain_destroy(ld));
        /* A master's fd (GET_LEASE lists its objects) keeps the mode rule: the glamor and kmscube
         * pixmaps stay out of the display reserve. */
        p.bind = PIPE_BIND_SCANOUT | PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
        kms_lease_objects = 3;
        ld = NULL;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        expected_bytes = 16384, live_bytes = 0;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 4);
        ls.resource_destroy(&ls, primary);
        CHECK(!poulsback_resource_domain_destroy(ld));
        /* KWin 5 makes its pointer's images on that file: at the cursor plane's size, bound for
         * scanout, eight at a time are SCANOUT images with a KMS handle; the ninth is write-back
         * without a line, and a destroyed one's place is taken again */
        const unsigned before_cursors = kms_create_count;
        struct pipe_resource *cursors[POULSBACK_WS_CURSORS], *over;
        kms_pool = true;
        ld = NULL;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        for (unsigned i = 0; i < POULSBACK_WS_CURSORS; i++) {
            cursors[i] = ls.resource_create(&ls, &argb);
            ph = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS};
            CHECK(cursors[i] && kms_create_count == before_cursors + i + 1);
            CHECK(ls.resource_get_handle(&ls, NULL, cursors[i], &ph,
                                         PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) &&
                  ph.handle == 51 && ph.stride == 256);
        }
        char cursor_said[256];
        for (unsigned i = 0; i < 2; i++) {
            expected_bytes = 16384, live_bytes = 0;
            err_begin();
            over = ls.resource_create(&ls, &argb);
            err_end(cursor_said, sizeof(cursor_said));
            CHECK(over && live_bytes == 16384 && !cursor_said[0] &&
                  kms_create_count == before_cursors + POULSBACK_WS_CURSORS + i);
            ls.resource_destroy(&ls, over);
            ls.resource_destroy(&ls, cursors[i]);
            cursors[i] = ls.resource_create(&ls, &argb);
            CHECK(cursors[i] && kms_create_count == before_cursors + POULSBACK_WS_CURSORS + i + 1);
        }
        /* a refusal, for room too, and a creation that fails after its BO was made: write-back,
         * and no place is lost: the free one is still there after more of them than places */
        ls.resource_destroy(&ls, cursors[0]);
        for (unsigned i = 0; i < 4 * (POULSBACK_WS_CURSORS + 1); i++) {
            kms_scanout_create_errno = i % 4 == 0 ? ENOSPC : i % 4 == 1 ? ENOMEM : 0;
            kms_prime_export_fail = i % 4 == 2;
            kms_bad_bo_size = i % 4 == 3;
            expected_bytes = 16384, live_bytes = 0;
            over = ls.resource_create(&ls, &argb);
            CHECK(over && live_bytes == 16384 && !kms_scanout_create_errno);
            ls.resource_destroy(&ls, over);
        }
        kms_prime_export_fail = kms_bad_bo_size = false;
        const unsigned before_last = kms_create_count;
        cursors[0] = ls.resource_create(&ls, &argb);
        CHECK(cursors[0] && kms_create_count == before_last + 1);
        for (unsigned i = 0; i < POULSBACK_WS_CURSORS; i++)
            ls.resource_destroy(&ls, cursors[i]);
        /* SHARED alone is no pointer image */
        expected_bytes = 16384, live_bytes = 0;
        over = ls.resource_create(&ls, &c);
        CHECK(over && live_bytes == 16384 && kms_create_count == before_last + 1);
        ls.resource_destroy(&ls, over);
        CHECK(!poulsback_resource_domain_destroy(ld));
        kms_pool = false;
        kms_create_count = before_cursors; /* the counts below go on from there */
        /* Weston on the master's fd makes its output's primaries before its first modeset, while
         * DISPLAY_INFO names another mode or none: bound for scanout at the
         * size of a mode a connected connector lists, they are SCANOUT images with a KMS handle
         * there. The list is read without a probe (the mock refuses count_modes 0). */
        kms_lease_objects = 3;
        kms_listed_width = 128, kms_listed_height = 32;
        ld = NULL;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        for (int dark = 0; dark < 2; dark++) {
            kms_display_dark = dark;
            primary = ls.resource_create(&ls, &p);
            ph = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS};
            CHECK(primary && kms_create_count == made + 5 + (unsigned)dark);
            CHECK(ls.resource_get_handle(&ls, NULL, primary, &ph,
                                         PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) &&
                  ph.handle == 51 && ph.stride == 512);
            ls.resource_destroy(&ls, primary);
        }
        /* the list grew between the count and the fetch: fetched again with room for it */
        kms_modes_grow = 2;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 7 && !kms_modes_grow);
        ls.resource_destroy(&ls, primary);
        /* still growing after three fetches: not listed, write-back */
        kms_modes_grow = 3;
        expected_bytes = 16384, live_bytes = 0;
        primary = ls.resource_create(&ls, &p);
        CHECK(primary && kms_create_count == made + 7 && !kms_modes_grow);
        ls.resource_destroy(&ls, primary);
        /* its failed SCANOUT creation fails, as one at the lit mode's layout does */
        kms_scanout_create_errno = ENOMEM;
        CHECK(!ls.resource_create(&ls, &p) && !kms_scanout_create_errno &&
              kms_create_count == made + 7);
        /* write-back: SHARED alone (not bound for scanout: its KMS probe is answered quietly), and
         * bound for scanout at a size no connector lists (the listed mode's width, another
         * height), or with that connector disconnected (its stale modes do not count); the first
         * KMS refusal of a screen is one stderr line: GBM would hand out handle 0 */
        for (int c = 0; c < 3; c++) {
            struct pipe_resource w = p;
            uint32_t bytes = 16384;
            if (c == 0)
                w.bind = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET;
            if (c == 1)
                w.height0 = 64, bytes = 32768;
            kms_connector_off = c == 2;
            const unsigned queries = kms_connector_queries;
            expected_bytes = bytes, live_bytes = 0;
            struct pipe_resource *wb = ls.resource_create(&ls, &w);
            CHECK(wb && kms_create_count == made + 7);
            /* SHARED alone asks no connector */
            CHECK((kms_connector_queries == queries) == (c == 0));
            char said[256];
            ph = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS};
            err_begin();
            CHECK(!ls.resource_get_handle(&ls, NULL, wb, &ph, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE));
            err_end(said, sizeof(said));
            if (c != 1)
                CHECK(!said[0]);
            else
                CHECK(!strncmp(said, "poulsback: resource export (type 1 ", 35) &&
                      strstr(said, ") refused (-95)\n") == said + strlen(said) - 16 &&
                      !strchr(said, '\n')[1]);
            ls.resource_destroy(&ls, wb);
        }
        kms_connector_off = false;
        CHECK(!poulsback_resource_domain_destroy(ld));
        /* KWin allocates on a second open of the card, no master (GET_LEASE: EACCES), and hands
         * the buffer to the master's fd: bound for scanout, an image of a listed mode's or the
         * cursor plane's size is SCANOUT there; of any other size, or SHARED alone, write-back. */
        kms_lease_objects = -1;
        ld = NULL;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        const struct {
            uint32_t width, height;
            bool bound, scanout;
        } sizes[] = {{128, 32, true, true}, {64, 64, true, true},    {128, 64, true, false},
                     {64, 32, true, false}, {128, 32, false, false}, {64, 64, false, false}};
        unsigned scanouts = made + 7;
        for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
            struct pipe_resource w = p;
            w.width0 = sizes[i].width, w.height0 = sizes[i].height;
            w.bind = PIPE_BIND_SHARED | PIPE_BIND_RENDER_TARGET |
                     (sizes[i].bound ? PIPE_BIND_SCANOUT : 0);
            expected_bytes = w.width0 * w.height0 * 4, live_bytes = 0;
            struct pipe_resource *made_w = ls.resource_create(&ls, &w);
            scanouts += sizes[i].scanout;
            CHECK(made_w && kms_create_count == scanouts);
            ls.resource_destroy(&ls, made_w);
        }
        /* a cursor's failed SCANOUT creation fails: ADDFB2 would refuse a write-back one */
        kms_scanout_create_errno = ENOMEM;
        CHECK(!ls.resource_create(&ls, &t) && !kms_scanout_create_errno &&
              kms_create_count == scanouts);
        /* another error says nothing about the master: neither size is taken */
        kms_lease_errno = EOPNOTSUPP;
        for (unsigned i = 0; i < 2; i++) {
            struct pipe_resource w = p;
            w.width0 = sizes[i].width, w.height0 = sizes[i].height;
            expected_bytes = 16384, live_bytes = 0;
            struct pipe_resource *plain = ls.resource_create(&ls, &w);
            CHECK(plain && kms_create_count == scanouts);
            ls.resource_destroy(&ls, plain);
        }
        kms_lease_errno = EACCES;
        CHECK(!poulsback_resource_domain_destroy(ld));
        /* on a render node (Xwayland's glamor asks every pixmap for scanout) the same KMS
         * refusal stays quiet: no KMS fd, no framebuffer to make */
        kms_fixture_mode = false;
        ld = NULL;
        CHECK(!poulsback_resource_domain_create(&ls, fd, &ld));
        expected_bytes = 16384, live_bytes = 0;
        struct pipe_resource *node = ls.resource_create(&ls, &p);
        CHECK(node && kms_create_count == scanouts);
        char node_said[256];
        ph = (struct winsys_handle){.type = WINSYS_HANDLE_TYPE_KMS};
        err_begin();
        CHECK(!ls.resource_get_handle(&ls, NULL, node, &ph, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE));
        err_end(node_said, sizeof(node_said));
        CHECK(!node_said[0]);
        ls.resource_destroy(&ls, node);
        CHECK(!poulsback_resource_domain_destroy(ld));
        kms_listed_width = kms_listed_height = 0;
        _exit(0);
    }
    int lease_status;
    CHECK(waitpid(lease, &lease_status, 0) == lease && WIFEXITED(lease_status) &&
          !WEXITSTATUS(lease_status));
    const pid_t failed_cleanup = fork();
    CHECK(failed_cleanup >= 0);
    if (!failed_cleanup) {
        kms_prime_import_fail = true;
        kms_primary_close_fail = true;
        CHECK(!screen.resource_create(&screen, &t));
        CHECK(poulsback_resource_domain_destroy(d) == -EBUSY);
        _exit(0);
    }
    int status;
    CHECK(waitpid(failed_cleanup, &status, 0) == failed_cleanup && WIFEXITED(status) &&
          !WEXITSTATUS(status));
    CHECK(!poulsback_resource_domain_destroy(d));
    kms_fixture_mode = false;
    syncs = 0;
}
/* A laid-out texture past the shared-image bound (16 MiB) takes private storage up to the
 * winsys budget whatever its format and target (float, cube, 3D, one level too), and
 * can_create_resource (st's proxy and glTexImage size check) answers as creation does.
 * The DXT chains' layouts end on a multiple of 64 bytes; storage takes multiples of 128. */
static void private_storage_forms(int fd)
{
    static const struct {
        enum pipe_texture_target target;
        enum pipe_format format;
        unsigned width, height, depth, last_level;
        bool fits;
    } forms[] = {
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_R16G16B16A16_FLOAT, 512, 512, 1, 9, true},   /* 16.0 MiB+ */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R16G16B16A16_FLOAT, 2048, 2048, 1, 0, true},   /* 32 MiB */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R32G32B32A32_FLOAT, 1024, 1024, 1, 10, true},  /* 21.3 MiB */
        {PIPE_TEXTURE_3D, PIPE_FORMAT_R16G16B16A16_FLOAT, 128, 128, 128, 7, true},   /* 18.3 MiB */
        {PIPE_TEXTURE_CUBE, PIPE_FORMAT_R32G32B32A32_FLOAT, 512, 512, 1, 9, true},   /* 32 MiB */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_R32G32B32A32_FLOAT, 2048, 2048, 1, 11, false}, /* 85 MiB */
        {PIPE_TEXTURE_2D, PIPE_FORMAT_DXT1_RGB, 2048, 1536, 1, 11, true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_DXT3_RGBA, 2048, 1536, 1, 11, true},
        {PIPE_TEXTURE_2D, PIPE_FORMAT_DXT5_RGBA, 2048, 1536, 1, 11, true},
    };
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-private-storage", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 128 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    for (unsigned i = 0; i < sizeof(forms) / sizeof(*forms); i++) {
        const struct pipe_resource t = {.target = forms[i].target,
                                        .format = forms[i].format,
                                        .width0 = forms[i].width,
                                        .height0 = forms[i].height,
                                        .depth0 = forms[i].depth,
                                        .array_size = forms[i].target == PIPE_TEXTURE_CUBE ? 6 : 1,
                                        .last_level = forms[i].last_level,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        struct pipe_resource *r = screen.resource_create(&screen, &t);
        CHECK(!r == !forms[i].fits);
        CHECK(screen.can_create_resource &&
              screen.can_create_resource(&screen, &t) == forms[i].fits);
        pipe_resource_reference(&r, NULL);
    }
    CHECK(!poulsback_resource_domain_destroy(domain));
    /* st's read of a compressed texture as GL_ALPHA asks for a STAGING target of that form, which
     * is not made, and decodes on the CPU, so nothing is said. That goes by the creation's own
     * error: the line for a staging texture without memory comes after it and stays away after a
     * refused KMS handle, the domain's first error. The same form asked for otherwise is named. */
    for (unsigned kms = 0; kms < 2; kms++) {
        const struct {
            enum pipe_format format;
            enum pipe_resource_usage usage;
            bool no_memory;
            const char *line; /* NULL: none */
        } asked[] = {
            {PIPE_FORMAT_A8_UNORM, PIPE_USAGE_STAGING, false, NULL},
            {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_USAGE_STAGING, true, "error -12 "},
            {PIPE_FORMAT_A8_UNORM, PIPE_USAGE_STAGING, false, NULL},
            {PIPE_FORMAT_A8_UNORM, PIPE_USAGE_DEFAULT, false, "error -22 "},
        };
        struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                  .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                  .width0 = 79,
                                  .height0 = 15,
                                  .depth0 = 1,
                                  .array_size = 1,
                                  .bind = PIPE_BIND_RENDER_TARGET};
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        if (kms) {
            struct pipe_resource *r = screen.resource_create(&screen, &t);
            struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_KMS};
            CHECK(r && !screen.resource_get_handle(&screen, NULL, r, &handle, 0) &&
                  poulsback_resource_domain_error(domain) == -EOPNOTSUPP);
            pipe_resource_reference(&r, NULL);
        }
        for (unsigned i = 0; i < ARRAY_SIZE(asked); i++) {
            char said[256];
            t.format = asked[i].format;
            t.usage = asked[i].usage;
            multi_create_refusals = asked[i].no_memory;
            err_begin();
            struct pipe_resource *r = screen.resource_create(&screen, &t);
            err_end(said, sizeof(said));
            CHECK(!r && !multi_create_refusals);
            CHECK(asked[i].line ? strstr(said, asked[i].line) != NULL : !said[0]);
        }
        CHECK(!poulsback_resource_domain_destroy(domain));
    }
}
/* Another thread's open map of a texture's storage (a shared context's glTexSubImage or
 * glGetTexImage) makes a GPU use of it wait until the unmap, not fail with -EBUSY, which stopped
 * the drawing context; the drawing thread's own open map stays -EBUSY (a refusal). */
struct transfer_holder {
    struct pipe_context *p;
    struct pipe_resource *r;
    atomic_int state; /* 1 mapped, 2 unmapping */
};
static void *transfer_holder_run(void *arg)
{
    struct transfer_holder *h = arg;
    const struct pipe_box box = {.width = 4, .height = 4, .depth = 1};
    struct pipe_transfer *t = NULL;
    CHECK(h->p->texture_map(h->p, h->r, 0, PIPE_MAP_READ, &box, &t) && t);
    atomic_store(&h->state, 1);
    usleep(50000);
    atomic_store(&h->state, 2);
    h->p->texture_unmap(h->p, t);
    return NULL;
}
static void transfer_waits(int fd)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-transfer-waits", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 16 << 20));
    multi_bo = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    struct pipe_context other = {.screen = &screen};
    poulsback_resource_context_init(&other);
    struct pipe_resource *r =
        cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0, PIPE_BIND_SAMPLER_VIEW);
    struct transfer_holder h = {.p = &other, .r = r};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, transfer_holder_run, &h));
    while (atomic_load(&h.state) < 1)
        usleep(1000);
    struct poulsback_ws_image *image = NULL;
    CHECK(!poulsback_resource_image_acquire(r, &image) && image && atomic_load(&h.state) == 2);
    CHECK(!pthread_join(thread, NULL) && !poulsback_ws_image_unref(image));
    /* also while this thread has a buffer mapped that names its writes, as Mesa's glBegin buffer
     * stays; beside any other map of its own it does not wait */
    const struct pipe_resource bytes = {.target = PIPE_BUFFER,
                                        .format = PIPE_FORMAT_R8_UNORM,
                                        .width0 = 4096,
                                        .height0 = 1,
                                        .depth0 = 1,
                                        .array_size = 1};
    struct pipe_resource *buffer = screen.resource_create(&screen, &bytes);
    const struct pipe_box whole = {.width = 4096, .height = 1, .depth = 1};
    struct pipe_transfer *t = NULL;
    CHECK(buffer);
    for (unsigned named = 0; named < 2; named++) {
        CHECK(other.buffer_map(&other, buffer, 0,
                               PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED |
                                   (named ? PIPE_MAP_FLUSH_EXPLICIT : PIPE_MAP_DISCARD_RANGE),
                               &whole, &t) &&
              t);
        atomic_store(&h.state, 0);
        CHECK(!pthread_create(&thread, NULL, transfer_holder_run, &h));
        while (atomic_load(&h.state) < 1)
            usleep(1000);
        image = NULL;
        CHECK(poulsback_resource_image_acquire(r, &image) == (named ? 0 : -EBUSY) &&
              !image == !named);
        CHECK(!named || atomic_load(&h.state) == 2);
        CHECK(!pthread_join(thread, NULL) && (!image || !poulsback_ws_image_unref(image)));
        other.buffer_unmap(&other, t);
    }
    pipe_resource_reference(&buffer, NULL);
    const struct pipe_box box = {.width = 4, .height = 4, .depth = 1};
    t = NULL;
    CHECK(other.texture_map(&other, r, 0, PIPE_MAP_READ, &box, &t) && t);
    image = NULL;
    CHECK(poulsback_resource_image_acquire(r, &image) == -EBUSY && !image);
    other.texture_unmap(&other, t);
    pipe_resource_reference(&r, NULL);
    CHECK(!poulsback_resource_domain_destroy(domain));
}
/* Two contexts sample one NPOT chain while a job writes it: one asks for the container (levels
 * unscaled), the other for the resampled shadow, and the second one's whole acquire runs while the
 * first waits for the job. Both kinds use one storage, so the first asks again after its wait:
 * after the shadow the container is refused (its caller then takes the shadow), and after the
 * container the shadow is made anew. */
static struct {
    struct pipe_resource *r;
    bool container;
    struct poulsback_ws_image *image;
} kind_race;
static int kind_acquire(struct pipe_resource *r, bool container, struct poulsback_ws_image **image)
{
    struct sgx535_texture_layout layout;
    uint64_t gen;
    return container ? poulsback_resource_container_acquire(r, &layout, &gen, image)
                     : poulsback_resource_pot_acquire(r, &layout, &gen, image);
}
static bool kind_race_finish(struct pipe_screen *screen, struct pipe_context *context,
                             struct pipe_fence_handle *fence, uint64_t timeout)
{
    struct pipe_resource *r = kind_race.r;
    jobs_finish();
    kind_race.r = NULL;
    if (r)
        CHECK(!kind_acquire(r, kind_race.container, &kind_race.image) && kind_race.image);
    return pipeline_fence_finish(screen, context, fence, timeout);
}
static void shadow_kind_race(int fd, bool container)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = kind_race_finish,
                                 .is_format_supported = mip_format_supported};
    struct poulsback_resource_domain *domain;
    const unsigned previous = frame_submits;
    multi_memory = memfd_create("poulsback-kind-race", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 256 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    engine_alloc = false;
    struct pipe_resource *r = cpu_make(&screen, PIPE_FORMAT_B8G8R8A8_UNORM, 63, 39, 5,
                                       PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    CHECK(r);
    engine_alloc = jobs_run = true;
    CHECK(p->generate_mipmap(p, r, r->format, 0, 5, 0, 0));
    p->flush(p, NULL, 0);
    engine_alloc = false;
    kind_race.r = r;
    kind_race.container = !container;
    struct poulsback_ws_image *image = NULL, *again = NULL;
    const int ret = kind_acquire(r, container, &image);
    CHECK(!kind_race.r && kind_race.image); /* the wait came, and the other acquire in it */
    CHECK(container ? ret == -EOPNOTSUPP && !image : !ret && image && image != kind_race.image);
    /* the storage stays resampled */
    CHECK(kind_acquire(r, true, &again) == -EOPNOTSUPP && !again);
    CHECK(!kind_acquire(r, false, &again) && again == (container ? kind_race.image : image));
    jobs_run = false;
    CHECK(!poulsback_ws_image_unref(again) && !poulsback_ws_image_unref(kind_race.image) &&
          (!image || !poulsback_ws_image_unref(image)));
    kind_race.image = NULL;
    pipe_resource_reference(&r, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
    frame_submits = previous;
}
/* Another thread's open map of a buffer (glBufferSubData in a shared context) makes a draw's reads
 * of it wait until the unmap, also of bytes the map does not touch: the drawing context got -EBUSY
 * and stopped. The map is open before the read starts, and its thread keeps it for 50 ms. The
 * drawing thread's own map refuses at once, and a map that stays open refuses after the wait's
 * limit. */
struct buffer_holder {
    struct pipe_context *p;
    struct pipe_resource *r;
    atomic_int state; /* 1 mapped, 2 unmapping */
    atomic_bool stay; /* open until cleared */
};
static void *buffer_holder_run(void *arg)
{
    struct buffer_holder *h = arg;
    const struct pipe_box box = {.x = 32, .width = 16, .height = 1, .depth = 1};
    struct pipe_transfer *t = NULL;
    uint32_t *map =
        h->p->buffer_map(h->p, h->r, 0, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &t);
    CHECK(map && t);
    atomic_store(&h->state, 1);
    usleep(50000);
    while (atomic_load(&h->stay))
        usleep(1000);
    map[0] = 99;
    atomic_store(&h->state, 2);
    h->p->buffer_unmap(h->p, t);
    return NULL;
}
static pthread_t buffer_hold(struct buffer_holder *h)
{
    pthread_t thread;
    atomic_store(&h->state, 0);
    CHECK(!pthread_create(&thread, NULL, buffer_holder_run, h));
    while (atomic_load(&h->state) < 1)
        usleep(1000);
    return thread;
}
static double seconds(const struct timespec *from, const struct timespec *to)
{
    return (double)(to->tv_sec - from->tv_sec) + 1e-9 * (double)(to->tv_nsec - from->tv_nsec);
}
static void buffer_waits(int fd)
{
    struct pipe_screen screen = {.fence_reference = pipeline_fence_reference,
                                 .fence_finish = pipeline_fence_finish};
    struct poulsback_resource_domain *domain;
    multi_memory = memfd_create("poulsback-buffer-waits", MFD_CLOEXEC);
    CHECK(multi_memory >= 0 && !ftruncate(multi_memory, 64 << 20));
    multi_bo = depth_sampling = engine_alloc = frame_addresses = true;
    multi_next = multi_live = 0;
    multi_end = 0;
    const uint64_t starts[] = {0x60000000u, 0x20000000u, 0x40000000u,
                               0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(frame_va, starts, sizeof(frame_va));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);
    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    struct poulsback_context *c = ctx(p);
    struct pipe_context other = {.screen = &screen};
    poulsback_resource_context_init(&other);
    const struct pipe_resource t = {.target = PIPE_BUFFER,
                                    .format = PIPE_FORMAT_R8_UNORM,
                                    .width0 = 64,
                                    .height0 = 1,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_VERTEX_BUFFER};
    struct pipe_resource *r = screen.resource_create(&screen, &t);
    const uint32_t words[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(r);
    p->buffer_subdata(p, r, 0, 0, sizeof(words), words);
    struct buffer_holder h = {.p = &other, .r = r};
    pthread_t thread;
    /* a vertex fetch, an index read on the GPU, one on the CPU */
    for (unsigned reader = 0; reader < 3; reader++) {
        struct poulsback_resource_gpu gpu = {0};
        const void *cpu = NULL;
        size_t bytes = 0;
        thread = buffer_hold(&h);
        CHECK(!(reader == 0   ? poulsback_resource_buffer_fetch(r, 0, 0, 16, &gpu)
                : reader == 1 ? poulsback_resource_buffer_read(r, 0, 0, 16, &gpu)
                              : poulsback_resource_buffer_borrow(r, &cpu, &bytes)));
        CHECK(atomic_load(&h.state) == 2);
        cpu = reader == 2 ? cpu : gpu.cpu;
        /* the storage of after the wait, with the other thread's word */
        CHECK(cpu && ((const uint32_t *)cpu)[8] == 99);
        CHECK(!pthread_join(thread, NULL));
    }
    /* this thread's own map: refused at once, not after the wait's 2 s, whatever another
     * thread's does */
    const struct pipe_box box = {.width = 16, .height = 1, .depth = 1};
    struct pipe_transfer *mine = NULL;
    struct poulsback_resource_gpu gpu;
    struct timespec from, to;
    CHECK(p->buffer_map(p, r, 0, PIPE_MAP_READ, &box, &mine) && mine);
    clock_gettime(CLOCK_MONOTONIC, &from);
    CHECK(poulsback_resource_buffer_read(r, 0, 0, 16, &gpu) == -EBUSY);
    clock_gettime(CLOCK_MONOTONIC, &to);
    CHECK(seconds(&from, &to) < 1.5);
    atomic_store(&h.stay, true);
    thread = buffer_hold(&h);
    clock_gettime(CLOCK_MONOTONIC, &from);
    CHECK(poulsback_resource_buffer_read(r, 0, 0, 16, &gpu) == -EBUSY);
    clock_gettime(CLOCK_MONOTONIC, &to);
    CHECK(seconds(&from, &to) < 1.5);
    p->buffer_unmap(p, mine);
    /* a map of another thread that does not end */
    clock_gettime(CLOCK_MONOTONIC, &from);
    CHECK(poulsback_resource_buffer_read(r, 0, 0, 16, &gpu) == -EBUSY);
    clock_gettime(CLOCK_MONOTONIC, &to);
    CHECK(atomic_load(&h.state) == 1 && to.tv_sec - from.tv_sec >= 1 &&
          to.tv_sec - from.tv_sec <= 10);
    atomic_store(&h.stay, false);
    CHECK(!pthread_join(thread, NULL) && !c->error);
    pipe_resource_reference(&r, NULL);
    p->destroy(p);
    glsl_type_singleton_decref();
    CHECK(!poulsback_resource_domain_destroy(domain) && !multi_live && !engine_live);
    multi_bo = depth_sampling = engine_alloc = frame_addresses = false;
    CHECK(!close(multi_memory));
    multi_memory = -1;
}
int main(void)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                              .width0 = 2048,
                              .height0 = 2048,
                              .depth0 = 1,
                              .array_size = 1,
                              .last_level = 11,
                              .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY,
                              .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    const uint64_t linear = POULSBACK_IMAGE_MOD_LINEAR;
    struct winsys_handle wh = {.type = WINSYS_HANDLE_TYPE_FD, .handle = 31, .stride = 8192};
    int fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    scanout_kms_fixture(fd);
    plane_imports_fixture(fd);
    egl_image_storage_planes(fd);
    padded_rgb_imports(fd);
    padded_target(fd);
    video_plane_kms(fd);
    video_kms_jobs(fd);
    generic_limits(fd);
    depth_resources(fd);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    no_space = true;
    CHECK(!screen.resource_create(&screen, &t));
    /* ENOSPC: the first attempt asked the kernel for no wait, the one retry after Mesa's kept storage
     * is released did not */
    CHECK(poulsback_resource_domain_error(domain) == -ENOSPC && creates == 2 &&
          nowait_creates == 1 && !infos && !closes && !live_bytes);
    CHECK(!poulsback_resource_domain_destroy(domain));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    no_space = false;
    bad_info = true;
    CHECK(!screen.resource_create(&screen, &t));
    CHECK(poulsback_resource_domain_error(domain) == -EPROTO && creates == 3 && infos == 1 &&
          closes == 1 && !live_bytes);
    /* its close failing too: the handle is retained and closed again by the winsys's destroy,
     * which stays busy while that fails */
    const unsigned creates_before = creates, infos_before = infos;
    bad_close = true;
    CHECK(!screen.resource_create(&screen, &t) && closes == 2 && live_bytes);
    CHECK(poulsback_resource_domain_destroy(domain) == -EBUSY && closes == 3 && live_bytes);
    bad_close = false;
    CHECK(!poulsback_resource_domain_destroy(domain) && closes == 4 && !live_bytes);
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
    creates = creates_before, infos = infos_before, closes = 1; /* the counts the rest expect */
    bad_info = false;
    CHECK(!screen.resource_create_with_modifiers(&screen, &t, &linear, 1));
    CHECK(!screen.resource_from_handle(&screen, &t, &wh, 0));
    private_x8_chain(&screen, &t);
    private_srgb_chain(&screen, &t);
    damage_region(&screen, &t);
    user_swizzle_forms(&screen);
    t.bind |= PIPE_BIND_SHARED;
    CHECK(!screen.resource_create(&screen, &t));
    t.bind &= ~(unsigned)PIPE_BIND_SHARED;
    const struct pipe_resource oversized_buffer = {.target = PIPE_BUFFER,
                                                   .format = PIPE_FORMAT_R8_UNORM,
                                                   .width0 = POULSBACK_BUFFER_MAX_BYTES + 1,
                                                   .height0 = 1,
                                                   .depth0 = 1,
                                                   .array_size = 1};
    CHECK(!screen.resource_create(&screen, &oversized_buffer));
    CHECK(creates == 3);
    struct pipe_resource *resource = screen.resource_create(&screen, &t);
    CHECK(resource && creates == 4 && infos == 2 && closes == 1 && live_bytes == BO_BYTES);
    offsets(resource);

    uint64_t param = UINT64_MAX;
    CHECK(!screen.resource_get_handle(&screen, NULL, resource, &wh, 0));
    CHECK(wh.handle == 31 && wh.stride == 8192 && !primes);
    /* nor a KMS handle, reported (only a probe of a non-texture or a video plane is not) */
    struct winsys_handle texture_kms = {.type = WINSYS_HANDLE_TYPE_KMS, .handle = 31};
    char texture_said[256];
    err_begin();
    const bool texture_given = screen.resource_get_handle(&screen, NULL, resource, &texture_kms, 0);
    err_end(texture_said, sizeof(texture_said));
    CHECK(!texture_given && texture_kms.handle == 31 && strstr(texture_said, "refused (-95)"));
    const enum pipe_resource_param metadata[] = {
        PIPE_RESOURCE_PARAM_NPLANES, PIPE_RESOURCE_PARAM_STRIDE, PIPE_RESOURCE_PARAM_OFFSET,
        PIPE_RESOURCE_PARAM_MODIFIER, PIPE_RESOURCE_PARAM_HANDLE_TYPE_FD};
    for (unsigned i = 0; i < sizeof(metadata) / sizeof(*metadata); i++)
        CHECK(
            !screen.resource_get_param(&screen, NULL, resource, 0, 0, 0, metadata[i], 0, &param) &&
            param == UINT64_MAX);
    struct poulsback_ws_image *image;
    CHECK(!poulsback_resource_image_acquire(resource, &image));
    int exported = -31;
    struct poulsback_ws_storage_info storage;
    CHECK(!poulsback_ws_image_storage_info(image, &storage) && storage.handle == HANDLE &&
          storage.bytes == BO_BYTES);
    struct poulsback_image_info absent, original;
    memset(&absent, 0xa5, sizeof(absent));
    original = absent;
    CHECK(poulsback_ws_image_info(image, &absent) == -EOPNOTSUPP &&
          !memcmp(&absent, &original, sizeof(absent)));
    CHECK(poulsback_ws_image_export(image, &exported) == -EOPNOTSUPP && exported == -31 && !primes);
    void *mapping;
    uint64_t size;
    const unsigned fds_before = open_fds();
    CHECK(!poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_READ_WRITE, &mapping, &size));
    /* an own image that no job uses: no dma-buf, so no descriptor; the mapping is the image's until
     * its last unref and the next map reuses it */
    CHECK(size == BO_BYTES && !primes && !syncs && open_fds() == fds_before);
    ((unsigned char *)mapping)[22369616] = 0x5a;
    poulsback_ws_image_cpu_end(image);
    void *again;
    CHECK(!poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_READ_WRITE, &again, &size));
    CHECK(again == mapping && ((unsigned char *)again)[22369616] == 0x5a);
    poulsback_ws_image_cpu_end(image);
    CHECK(!primes && !syncs && open_fds() == fds_before);

    screen.resource_destroy(&screen, resource);
    bad_close = true;
    CHECK(poulsback_ws_image_unref(image) == -EIO && closes == 2 && live_bytes == BO_BYTES);
    CHECK(poulsback_resource_domain_destroy(domain) == -EBUSY);
    bad_close = false;
    CHECK(!poulsback_ws_image_unref(image) && closes == 3 && !live_bytes);
    CHECK(!poulsback_resource_domain_destroy(domain));
    CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));

    /* The same base dimensions alone still make a public 16 MiB LINEAR BO. */
    t.last_level = 0;
    expected_bytes = POULSBACK_IMAGE_MAX_BYTES;
    resource = screen.resource_create_with_modifiers(&screen, &t, &linear, 1);
    CHECK(resource && creates == 5 && live_bytes == POULSBACK_IMAGE_MAX_BYTES);
    CHECK(screen.resource_get_param(&screen, NULL, resource, 0, 0, 0, PIPE_RESOURCE_PARAM_STRIDE, 0,
                                    &param) &&
          param == 8192);
    struct poulsback_resource_view normal;
    CHECK(!poulsback_resource_view_get(resource, 0, 0, &normal) && normal.width == 2048 &&
          normal.height == 2048 && normal.pitch == 8192 &&
          normal.span == POULSBACK_IMAGE_MAX_BYTES && normal.layout == SGX535_TEXTYPE_STRIDE &&
          !normal.offset && normal.planes == 1);
    CHECK(screen.resource_get_handle(&screen, NULL, resource, &wh, 0));
    CHECK(primes == 1);
    struct pipe_resource *alias = screen.resource_from_handle(&screen, &t, &wh, 0);
    CHECK(alias && imports == 1 && closes == 3);
    struct poulsback_ws_image *alias_image = NULL, *base_image = NULL;
    CHECK(!poulsback_resource_image_acquire(alias, &alias_image) &&
          !poulsback_resource_image_acquire(resource, &base_image) && alias_image == base_image);
    CHECK(!poulsback_ws_image_unref(alias_image) && !poulsback_ws_image_unref(base_image));
    screen.resource_destroy(&screen, alias);
    CHECK(closes == 3 && live_bytes == POULSBACK_IMAGE_MAX_BYTES && !close((int)wh.handle));
    screen.resource_destroy(&screen, resource);
    CHECK(closes == 4 && !live_bytes);

    /* Smaller byte backing keeps bare-FD permission without a fabricated image descriptor. */
    t.width0 = t.height0 = 64;
    t.last_level = 6;
    expected_bytes = 24576;
    resource = screen.resource_create(&screen, &t);
    CHECK(resource && creates == 6 && live_bytes == expected_bytes);
    CHECK(!poulsback_resource_image_acquire(resource, &image));
    CHECK(!poulsback_ws_image_storage_info(image, &storage) && storage.bytes == expected_bytes);
    CHECK(poulsback_ws_image_info(image, &absent) == -EOPNOTSUPP &&
          !memcmp(&absent, &original, sizeof(absent)));
    struct winsys_handle old_handle = wh;
    CHECK(!screen.resource_get_handle(&screen, NULL, resource, &wh, 0) &&
          !memcmp(&wh, &old_handle, sizeof(wh)) && primes == 1);
    param = UINT64_MAX;
    CHECK(!screen.resource_get_param(&screen, NULL, resource, 0, 0, 0, PIPE_RESOURCE_PARAM_STRIDE,
                                     0, &param) &&
          param == UINT64_MAX);
    uint32_t no_pitch = UINT32_MAX;
    uint64_t no_geometry = UINT64_MAX;
    CHECK(poulsback_resource_layout(resource, &no_pitch, &no_geometry) == -EINVAL &&
          no_pitch == UINT32_MAX && no_geometry == UINT64_MAX);
    struct poulsback_resource_view small;
    CHECK(!poulsback_resource_view_get(resource, 3, 0, &small) && small.width == 8 &&
          small.height == 8 && small.span == 256 && small.offset == 21504 && !small.pitch);
    CHECK(!poulsback_ws_image_export(image, &exported) && exported >= 0 && primes == 2);
    CHECK(!close(exported) && !poulsback_ws_image_unref(image));
    screen.resource_destroy(&screen, resource);
    CHECK(closes == 5 && !live_bytes && !poulsback_resource_domain_destroy(domain));
    view_forms(fd);
    twin_views(fd);
    vertex_views(fd);
    vertex_depth_views(fd);
    texture_bytes();
    lod_bias_clamp(fd);
    texture_words_key(fd);
    color_lod_views(fd);
    clamped_lod_reads(fd);
    srgb_decode_words(fd);
    unsubmitted_flush_fence(fd);
    colour_copy_cases(fd);
    npot_mipmap_jobs(fd);
    x8_mipmap_jobs(fd);
    cover_copy_jobs(fd);
    own_image_jobs(fd);
    frame_use_glue(fd);
    pending_clears(fd);
    depth_entry_parts(fd, PIPE_FORMAT_Z24X8_UNORM);
    depth_entry_parts(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT);
    window_zs_discard(fd, true);
    window_zs_discard(fd, false);
    kept_frame_destroy(fd, 0);
    for (unsigned published = 1; published <= 6; published++)
        kept_frame_destroy(fd, published);
    slice_frame_unended(fd);
    fence_syscalls(fd);
    for (unsigned reader = 0; reader < LOSS_READERS; reader++) {
        const pid_t loss = fork();
        CHECK(loss >= 0);
        if (!loss) {
            reaped_loss(fd, (enum loss_reader)reader);
            _exit(0);
        }
        int loss_status;
        CHECK(waitpid(loss, &loss_status, 0) == loss && WIFEXITED(loss_status) &&
              !WEXITSTATUS(loss_status));
    }
    zfree_depth_map(fd, 0);
    for (unsigned hold = 1; hold <= 2; hold++) {
        const pid_t zfree_held = fork();
        CHECK(zfree_held >= 0);
        if (!zfree_held) {
            zfree_depth_map(fd, hold);
            _exit(0);
        }
        int zfree_status;
        CHECK(waitpid(zfree_held, &zfree_status, 0) == zfree_held && WIFEXITED(zfree_status) &&
              !WEXITSTATUS(zfree_status));
    }
    stride_mip_linear_capture(fd);
    fractional_max_lod_levels(fd);
    npot_pot_resample_unit(fd);
    npot_container_unit();
    private_npot_x8(fd);
    apron_shadow(fd);
    level0_samplers(fd);
    npot_mono_bias(fd);
    plane_import_bias(fd);
    rgb5_alias(fd);
    contiguous_targets(fd);
    padded_cube_targets(fd);
    target_channels(fd);
    frame_extents(fd);
    modifier_lists(fd);
    volume_border_capture(fd);
    padded_volume_capture(fd);
    padded_volume_mixed_capture(fd);
    padded_volume_mip_capture(fd);
    padded_volume_baselevels(fd);
    float_filter_capture(fd);
    u8_last_level_capture(fd);
    stipple_capture(fd);
    staging_hint_resources(fd);
    concurrent_levels(fd);
    slice_owner_fixture(fd);
    depth_filter_views(fd);
    wide_depth(fd);
    packed_depth_stencil_gettex(fd);
    packed_depth_chains(fd, 0, false);
    packed_depth_chains(fd, 1, false);
    packed_depth_chains(fd, 2, false);
    packed_depth_chains(fd, 2, true);
    cpu_blits(fd);
    sampled_write_rename(fd);
    dxt_chain_shadow(fd);
    rendered_chain_no_shadow(fd, false);
    rendered_chain_no_shadow(fd, true);
    sampled_shadow_fresh(fd);
    refused_copy_again(fd);
    sampled_shadow_retire(fd);
    shadow_box_refresh(fd);
    shadow_boxes_apart(fd);
    shadow_spares(fd);
    bounded_copy_views(fd);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z16_UNORM, false, false, false, 0);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, false, true, false, 0);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, false, true, false, 0);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, false, false, false, 8);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, false, false, true, 0);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, false, false, true, 8);
    /* Z16 and Z24X8 levels with a colour attachment stage as Z24S8's do (Z16's values are exact
     * in 16 bits, which is what its staging carries), and so does a Z24X8 1D level */
    depth_mip_pipeline(fd, PIPE_FORMAT_Z16_UNORM, false, false, false, 8);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, false, true, false, 8);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, false, false, true, 0);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, false, false, true, 8);
    /* a colour narrower than the depth level: a mixed framebuffer, the level staged whole */
    depth_mip_pipeline(fd, PIPE_FORMAT_Z16_UNORM, false, false, false, 6);
    depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, false, false, false, 6);
    mixed_laid_out(fd);
    const pid_t held = fork();
    CHECK(held >= 0);
    if (!held) {
        depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, true, false, false, 0);
        _exit(0);
    }
    int held_status;
    CHECK(waitpid(held, &held_status, 0) == held && WIFEXITED(held_status) &&
          !WEXITSTATUS(held_status));
    const pid_t stencil_held = fork();
    CHECK(stencil_held >= 0);
    if (!stencil_held) {
        depth_mip_pipeline(fd, PIPE_FORMAT_Z24_UNORM_S8_UINT, true, false, false, 8);
        _exit(0);
    }
    int stencil_status;
    CHECK(waitpid(stencil_held, &stencil_status, 0) == stencil_held && WIFEXITED(stencil_status) &&
          !WEXITSTATUS(stencil_status));
    const pid_t refused = fork();
    CHECK(refused >= 0);
    if (!refused) {
        depth_mip_refused = true;
        depth_mip_pipeline(fd, PIPE_FORMAT_Z24X8_UNORM, false, true, false, 0);
        _exit(0);
    }
    int refused_status;
    CHECK(waitpid(refused, &refused_status, 0) == refused && WIFEXITED(refused_status) &&
          !WEXITSTATUS(refused_status));
    /* ... */
    slice_pipeline_fixture(fd);
    tiled_window_zs(fd);
    tiled_pins(fd);
    tiled_kept(fd);
    {
        /* Per-plane ZLS validity (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL): clearing
         * depth alone keeps stencil valid and clearing stencil alone keeps depth valid. */
        struct pipe_screen screen = {0};
        struct poulsback_resource_domain *domain = NULL;
        CHECK(!poulsback_resource_domain_create(&screen, fd, &domain));
        const struct pipe_resource td = {.target = PIPE_TEXTURE_2D,
                                         .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                         .width0 = 32,
                                         .height0 = 32,
                                         .depth0 = 1,
                                         .array_size = 1,
                                         .bind = PIPE_BIND_DEPTH_STENCIL};
        expected_bytes = poulsback_frame_depth_bytes(td.width0, td.height0);
        struct pipe_resource *zs = screen.resource_create(&screen, &td);
        CHECK(zs);
        CHECK(!poulsback_resource_zs_valid_mask(zs));
        poulsback_resource_zs_update_valid(zs, 0u,
                                           POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL);
        CHECK(poulsback_resource_zs_is_valid(zs));
        CHECK(poulsback_resource_zs_valid_mask(zs) ==
              (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL));
        poulsback_resource_zs_update_valid(zs, POULSBACK_ZS_VALID_DEPTH, 0u);
        CHECK(!poulsback_resource_zs_is_valid(zs));
        CHECK(poulsback_resource_zs_valid_mask(zs) == POULSBACK_ZS_VALID_STENCIL);
        poulsback_resource_zs_update_valid(zs, 0u, POULSBACK_ZS_VALID_DEPTH);
        CHECK(poulsback_resource_zs_valid_mask(zs) ==
              (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL));
        poulsback_resource_zs_update_valid(zs, POULSBACK_ZS_VALID_STENCIL, 0u);
        CHECK(!poulsback_resource_zs_is_valid(zs));
        CHECK(poulsback_resource_zs_valid_mask(zs) == POULSBACK_ZS_VALID_DEPTH);
        poulsback_resource_zs_update_valid(zs, POULSBACK_ZS_VALID_DEPTH, 0u);
        CHECK(!poulsback_resource_zs_valid_mask(zs));
        pipe_resource_reference(&zs, NULL);
        CHECK(!live_bytes && !poulsback_resource_domain_destroy(domain));
    }
    /* staged reads in a child: the BO and PRIME counts main checks stay its own */
    const pid_t staged = fork();
    CHECK(staged >= 0);
    if (!staged) {
        staged_read_release(fd);
        staged_reads(fd);
        _exit(0);
    }
    int staged_status;
    CHECK(waitpid(staged, &staged_status, 0) == staged && WIFEXITED(staged_status) &&
          !WEXITSTATUS(staged_status));
    const pid_t waits = fork();
    CHECK(waits >= 0);
    if (!waits) {
        transfer_waits(fd);
        buffer_waits(fd);
        shadow_kind_race(fd, true);
        shadow_kind_race(fd, false);
        private_storage_forms(fd);
        _exit(0);
    }
    int waits_status;
    CHECK(waitpid(waits, &waits_status, 0) == waits && WIFEXITED(waits_status) &&
          !WEXITSTATUS(waits_status));
    engine_callbacks(fd, false);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        engine_callbacks(fd, true);
        exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(fd));
    puts("poulsback-private-mip: offsets, bounded allocation, PRIME privacy and cleanup passed");
    return 0;
}
