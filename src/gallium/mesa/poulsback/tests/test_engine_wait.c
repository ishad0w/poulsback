// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The engine's slot and copy waits (poulsback_engine.c) on a modelled
 * syncobj and sync-file: a job that outlasts any deadline is waited for and
 * frees its owner when it signals; a job whose fence completes with -EIO
 * keeps its owner and marks the loss; a finished job needs no blocking wait.
 * Its vertex scratch areas, on fake frame buffers: one a stride and frame, shared by
 * the draws with that stride, at most four, the table started over by the next frame and
 * by a discard.
 * The sizes its BOs are asked at: a code BO's power of two, the other classes' pages, a size no
 * class allows passed on, and the depth scratch's growth.
 * Its two rings: utility frames (the context's one-draw passes) take the small slots and never
 * wait behind the frame slots' running jobs; a preparation that does not fit one opens a frame
 * slot; the ring is made at the first pass, and without it frames take frame slots.
 * What a submit hands the writer's frame end: the scratch of a Z-free part, the attachment of one
 * the scratch is short of, the region only for a job that loads no depth, and a split's chain;
 * and what it reports of them for the caller's counters (poulsback_engine_outcome).
 * Its truncation witnesses: a slot's own BO, made at its first witness, holds one dword per
 * program of the frame, each inside the BO and zeroed once when first handed out; the 17th
 * program shares the 16th's, its report saying so; the slot's jobs list the BO as written (before
 * the query BO), and refuse past SUBMIT's places; the dwords are read when the frame's jobs have
 * ended (the slot's next frame, the engine's end, and the context's flush and waits),
 * never while the frame is open, and report without a callback to nothing.
 * The test option POULSBACK_NO_CONTINUATION: a frame opens with its slot's continuation, and
 * without one in an engine that withholds it; only a self-check build reads the option.
 * Its shader code: a submit first has the kernel write each buffer whose code changed, once and
 * whole; a failed write submits nothing and leaves the change to be written.
 * A copy without a draw: a frame of its own, sent as a raster-only job.
 * drmIoctl and ioctl are wrapped; no DRM node or GPU. So are poulsback_frame_extent and
 * poulsback_frame_end: a submitted frame is 1280 x 800 and its end records its buffers;
 * poulsback_frame_end_copy, which records the target; and
 * poulsback_frame_continuation, which records what it binds.
 *
 * usage: poulsback-engine-wait */
#include "poulsback_engine.c"
#include "test_code_write_model.h"
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdarg.h>
#include <stdio.h>

static unsigned checks, waits, blocking_waits;
static int job_status;   /* the sync-file's status: 0 running, 1 or a negative errno */
static int job_final;    /* its status once a wait outlasts the job */
static int submit_errno; /* SUBMIT_2D's and SUBMIT's refusal */
static struct poulsback_submit_2d last_2d;
static struct poulsback_2d_op last_2d_ops[POULSBACK_ENGINE_FILLS];
/* SYNCOBJ_HANDLE_TO_FD's next EMFILE refusals */
static unsigned export_failures;
static unsigned submits, last_bo_count;
static struct poulsback_submit_bo last_bos[POULSBACK_SUBMIT_MAX_BOS]; /* the last SUBMIT's list */
static uint32_t last_query_bo;                                        /* and its query_bo */
static uint32_t last_flags, last_mask_bo, last_mask_stencil; /* the last SUBMIT's mask words */
/* CONTEXT_STATUS's answer, its refusal, and how often it was asked; the exports asked */
static struct poulsback_context_status answer;
static int answer_errno;
static unsigned wait_ends; /* the jobs that a wait without a deadline adds to DONE_3D */
static unsigned asks, exports;
static int syncobj_errno;      /* SYNCOBJ_CREATE's refusal */
static uint32_t freed_syncobj; /* the last SYNCOBJ_DESTROY's */
static uint32_t submitted[4];  /* the last SUBMITs' out_syncobjs, by submits modulo 4 */
static uint64_t created_bytes; /* the last BO_CREATE's size, which the model refuses */
static uint32_t created_flags; /* and its flags */
static unsigned bo_creates;    /* BO_CREATEs asked */
static int create_errno;       /* BO_CREATE's refusal (0: ENOMEM) */
/* BO_CODE_WRITE: the requests with the SUBMITs before each, its refusal, two buffers' contents */
static struct poulsback_bo_code_write code_written[8];
static unsigned code_writes, code_after[8];
static int code_errno;
static struct {
    uint32_t handle;
    uint8_t bytes[4096];
} code_bo[2];
static unsigned syncobjs_made, syncobjs_freed; /* SYNCOBJ_CREATE (accepted) and _DESTROY */
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

int __real_drmIoctl(int fd, unsigned long request, void *arg);
int __wrap_drmIoctl(int fd, unsigned long request, void *arg);
int __real_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...);
int __wrap_poulsback_frame_extent(const struct poulsback_frame_writer *, uint32_t *width,
                                  uint32_t *height, uint64_t *depth_bytes);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *);
int __wrap_poulsback_frame_end_copy(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_copy *,
                                    const struct poulsback_frame_buffer *target,
                                    struct poulsback_frame_job *);

/* The last frame end's target and depth, and the depth's chain (STORE and LOAD its roles). */
static struct {
    struct poulsback_frame_buffer target, depth;
    bool store, load;
} ended;
/* The wrapped frame end on request: it fails with end_error, or declines the region it is handed
 * and ends at the whole extent as the writer's does for a frame that admits none. */
static int end_error;
static bool end_declines;
/* The last continuation the engine bound (code and object), NULL until one is */
static const struct poulsback_frame_bo *bound_cont[2];
void __real_poulsback_frame_continuation(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_bo *code,
                                         const struct poulsback_frame_bo *object);
void __wrap_poulsback_frame_continuation(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_bo *code,
                                         const struct poulsback_frame_bo *object);
void __wrap_poulsback_frame_continuation(struct poulsback_frame_writer *w,
                                         const struct poulsback_frame_bo *code,
                                         const struct poulsback_frame_bo *object)
{
    bound_cont[0] = code, bound_cont[1] = object;
    __real_poulsback_frame_continuation(w, code, object);
}
int __wrap_poulsback_frame_extent(const struct poulsback_frame_writer *w, uint32_t *width,
                                  uint32_t *height, uint64_t *depth_bytes)
{
    (void)w;
    *width = 1280, *height = 800, *depth_bytes = 1280u * 800u * 4u;
    return 0;
}
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *job)
{
    (void)w;
    ended.target = *target, ended.depth = *depth;
    ended.store = depth->chain && depth->chain->store_scratch;
    ended.load = depth->chain && depth->chain->load_scratch;
    if (end_error)
        return end_error;
    /* a region it is handed is the job's extent, as the writer's that admits one */
    const bool region = target->region_width && !end_declines;
    *job = (struct poulsback_frame_job){.width = region ? target->region_width : 8,
                                        .height = region ? target->region_height : 8,
                                        .bo_count = 1,
                                        .zs_pitch = region ? target->region_width : 8};
    return 0;
}
int __wrap_poulsback_frame_end_copy(struct poulsback_frame_writer *w,
                                    const struct poulsback_frame_copy *copy,
                                    const struct poulsback_frame_buffer *target,
                                    struct poulsback_frame_job *job)
{
    CHECK(poulsback_frame_open(w) && !poulsback_frame_draws(w));
    poulsback_frame_abort(w);
    ended.target = *target;
    if (end_error)
        return end_error;
    *job = (struct poulsback_frame_job){.width = copy->width,
                                        .height = copy->height,
                                        .bos = {{copy->source, 0}},
                                        .bo_count = 1,
                                        .zs_pitch = 32,
                                        .raster_only = true};
    return 0;
}

/* The job runs longer than any finite deadline (a long frame queued behind
 * other clients): only a wait without one sees it end. */
int __wrap_drmIoctl(int fd, unsigned long request, void *arg)
{
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        created_bytes = ((const struct poulsback_bo_create *)arg)->size;
        created_flags = ((const struct poulsback_bo_create *)arg)->flags;
        bo_creates++;
        errno = create_errno ? create_errno : ENOMEM;
        return -1;
    }
    if (request == DRM_IOCTL_PB_CONTEXT_STATUS) {
        struct poulsback_context_status *s = arg;
        CHECK(s->abi == POULSBACK_EXEC_ABI && s->context == 5 && !s->error && !s->reserved &&
              !s->done_3d && !s->done_2d);
        asks++;
        s->error = answer.error, s->done_3d = answer.done_3d, s->done_2d = answer.done_2d;
        errno = answer_errno;
        return answer_errno ? -1 : 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_CREATE) {
        if (syncobj_errno) {
            errno = syncobj_errno;
            return -1;
        }
        ((struct drm_syncobj_create *)arg)->handle = ++syncobjs_made;
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_DESTROY) {
        syncobjs_freed++;
        freed_syncobj = ((const struct drm_syncobj_destroy *)arg)->handle;
        return 0;
    }
    if (request == DRM_IOCTL_PB_SUBMIT_2D) {
        const struct poulsback_submit_2d *j = arg;
        if (j) { /* the job's shape, for test_copy_fills */
            last_2d = *j;
            memcpy(last_2d_ops, (const void *)(uintptr_t)j->ops,
                   MIN2(j->op_count, POULSBACK_ENGINE_FILLS) * sizeof(last_2d_ops[0]));
        }
        errno = submit_errno;
        return submit_errno ? -1 : 0;
    }
    if (request == DRM_IOCTL_PB_BO_CODE_WRITE) {
        struct poulsback_bo_code_write *w = arg;
        CHECK(code_writes < 8);
        code_written[code_writes] = *w;
        code_after[code_writes++] = submits;
        if (code_errno) {
            errno = code_errno;
            return -1;
        }
        for (unsigned i = 0; i < 2; i++)
            if (code_bo[i].handle == w->handle)
                return code_write_model(&poulsback_code_sgx535, w, code_bo[i].bytes,
                                        sizeof(code_bo[i].bytes));
        errno = ENOENT;
        return -1;
    }
    if (request == DRM_IOCTL_PB_SUBMIT) {
        const struct poulsback_submit *j = arg;
        submits++;
        last_bo_count = j->bo_count;
        last_query_bo = j->query_bo;
        if (j->bo_count <= POULSBACK_SUBMIT_MAX_BOS)
            memcpy(last_bos, (const void *)(uintptr_t)j->bos, j->bo_count * sizeof(*last_bos));
        last_flags = j->flags, last_mask_bo = j->mask_bo, last_mask_stencil = j->mask_stencil;
        submitted[submits % 4u] = j->out_syncobj;
        if (submit_errno) {
            errno = submit_errno;
            return -1;
        }
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
        struct drm_syncobj_handle *h = arg;
        exports++;
        if (export_failures) { /* the process at its fd limit */
            export_failures--;
            errno = EMFILE;
            return -1;
        }
        h->fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        return h->fd < 0 ? -1 : 0;
    }
    if (request != DRM_IOCTL_SYNCOBJ_WAIT)
        return __real_drmIoctl(fd, request, arg);
    const struct drm_syncobj_wait *w = arg;
    CHECK(w->count_handles == 1);
    waits++;
    if (job_status) /* signalled: any wait returns at once */
        return 0;
    if (w->timeout_nsec) {
        blocking_waits++;
        if (w->timeout_nsec == INT64_MAX) {
            job_status = job_final;
            answer.done_3d += wait_ends;
            return 0;
        }
    }
    errno = ETIME;
    return -1;
}
int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    void *arg;
    va_start(args, request);
    arg = va_arg(args, void *);
    va_end(args);
    if (request != SYNC_IOC_FILE_INFO)
        return __real_ioctl(fd, request, arg);
    struct sync_file_info *info = arg;
    memset(info, 0, sizeof(*info));
    info->num_fences = 1;
    info->status = job_status;
    return 0;
}

/* An owner in flight with its completion fence, as publish_current leaves it. */
static void in_flight(enum ownership *used, struct pipe_fence_handle **completion)
{
    static struct poulsback_jobs jobs = {.drm = 3};
    *completion = NULL;
    CHECK(!poulsback_fence_prepare_native(completion));
    poulsback_fence_bind_job(*completion, &jobs, false, 7);
    *used = OWNER_IN_FLIGHT;
}
static bool lost_now(void)
{
    struct poulsback_lost_view fresh = {0};
    return poulsback_lost_status(&fresh) == PIPE_UNKNOWN_CONTEXT_RESET;
}

/* A frame's buffers: zeroed memory at made-up addresses, 64 KiB apart. */
static uint64_t fake_next = 0x10000000u;
static int fake_alloc(void *data, uint32_t bo_class, uint64_t bytes, struct poulsback_frame_bo *out)
{
    (void)data, (void)bo_class;
    *out = (struct poulsback_frame_bo){.handle = (uint32_t)(fake_next >> 16),
                                       .gpu_va = fake_next,
                                       .size = bytes,
                                       .map = calloc(1, (size_t)bytes)};
    fake_next += (bytes + 0xffffu) & ~UINT64_C(0xffff);
    return out->map ? 0 : -ENOMEM;
}
static void fake_free(void *data, struct poulsback_frame_bo *bo)
{
    (void)data;
    free(bo->map);
    *bo = (struct poulsback_frame_bo){0};
}
static int fake_idle(void *data)
{
    (void)data;
    return 0;
}

static void test_local_areas(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    /* strides and their areas (sgx535_use_local_area_bytes: 127 strides, the farthest access of
     * the last and 16 bytes of slack); a fifth stride */
    const uint32_t stride[] = {176, 44, 1020, 4}, bytes[] = {22636, 5680, 130592, 540}, extra = 28;
    uint64_t address[4], again, next, fragment;
    struct poulsback_engine e = {.frames = SLOTS};
    void *cpu;
    uint32_t handle;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &e.writer));
    for (unsigned s = 0; s < SLOTS; s++)
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            CHECK(!fake_alloc(NULL, slot_class[b], slot_bytes[0][b], &e.slots[s].bo[b]));
    /* no frame yet: it would be a new one, whatever the table says */
    e.local_count = POULSBACK_ENGINE_LOCAL_AREAS;
    CHECK(!poulsback_frame_open(e.writer) && poulsback_engine_local_fits(&e, 12345, 54321));
    e.local_count = 0;
    /* the first area opens the frame and takes 16-aligned stream space; the same stride is
     * the same area and takes none */
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, stride[0], bytes[0], &address[0]));
    CHECK(poulsback_frame_open(e.writer) && !(address[0] & 15u));
    CHECK(address[0] >= e.slots[0].bo[VERTICES].gpu_va &&
          address[0] + bytes[0] <= e.slots[0].bo[VERTICES].gpu_va + e.slots[0].bo[VERTICES].size);
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, stride[0], bytes[0], &again) &&
          again == address[0]);
    CHECK(!poulsback_engine_stream(&e, 16, 16, &cpu, &next, &handle) &&
          next == ((address[0] + bytes[0] + 15u) & ~UINT64_C(15)));
    /* other strides have areas of their own, apart from every other */
    for (unsigned k = 1; k < 4; k++) {
        CHECK(poulsback_engine_local_fits(&e, stride[k], 0));
        CHECK(
            !poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, stride[k], bytes[k], &address[k]));
        CHECK(!(address[k] & 15u));
        for (unsigned j = 0; j < k; j++)
            CHECK(address[k] >= address[j] + bytes[j] || address[j] >= address[k] + bytes[k]);
    }
    /* the table is full: a fifth stride does not fit, those it holds do, in this frame */
    CHECK(e.local_count == POULSBACK_ENGINE_LOCAL_AREAS);
    CHECK(!poulsback_engine_local_fits(&e, extra, 0) &&
          poulsback_engine_local_fits(&e, stride[2], 0));
    CHECK(poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, extra, 1000, &again) == -ENOSPC);
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, stride[1], bytes[1], &again) &&
          again == address[1]);
    /* the fragment stage's areas are its own, whatever the stride: a stride the vertex stage has
     * is no fragment area, so the full table refuses it; and with nothing for a stage (0) a draw
     * needs one area less */
    CHECK(!poulsback_engine_local_fits(&e, stride[1], stride[1]) &&
          !poulsback_engine_local_fits(&e, 0, stride[1]) &&
          poulsback_engine_local_fits(&e, stride[1], 0) && poulsback_engine_local_fits(&e, 0, 0));
    CHECK(poulsback_engine_local(&e, POULSBACK_LOCAL_FRAGMENT, stride[1], bytes[1], &again) ==
          -ENOSPC);
    /* a discard rewinds the stream: the table starts over with it */
    poulsback_engine_discard(&e);
    CHECK(e.local_count == 0 && poulsback_engine_local_fits(&e, extra, extra));
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, extra, 1000, &again) &&
          e.local_count == 1 && again == address[0]);
    /* the fragment stage's area of the same stride is another, beside the first and apart from
     * it; a second draw of either stage's shares it */
    CHECK(poulsback_engine_local_fits(&e, extra, extra));
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_FRAGMENT, extra, 1000, &fragment) &&
          e.local_count == 2 && fragment == ((again + 1000u + 15u) & ~UINT64_C(15)));
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_FRAGMENT, extra, 1000, &next) &&
          next == fragment && e.local_count == 2);
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, extra, 1000, &next) &&
          next == again && e.local_count == 2);
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, stride[3], bytes[3], &next) &&
          e.local_count == 3 && next == ((fragment + 1000u + 15u) & ~UINT64_C(15)));
    /* a draw with a new area in each stage needs two places: one is left, so it does not fit,
     * and one new in a stage does, as does the pair that is there */
    CHECK(!poulsback_engine_local_fits(&e, stride[1], stride[2]) &&
          poulsback_engine_local_fits(&e, stride[1], extra) &&
          poulsback_engine_local_fits(&e, extra, stride[2]) &&
          poulsback_engine_local_fits(&e, extra, extra));
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_FRAGMENT, stride[2], bytes[2], &next) &&
          e.local_count == 4);
    /* a frame that ends starts it over too */
    poulsback_engine_abort(&e);
    CHECK(!poulsback_frame_open(e.writer) && poulsback_engine_local_fits(&e, 12345, 54321));
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_FRAGMENT, stride[2], bytes[2], &again) &&
          e.local_count == 1 && poulsback_frame_open(e.writer));
    /* a stream that cannot hold the area leaves the table as it was */
    CHECK(poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, 8, UINT32_MAX, &again) == -E2BIG &&
          e.local_count == 1);
    poulsback_frame_writer_destroy(e.writer);
    for (unsigned s = 0; s < SLOTS; s++)
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            fake_free(NULL, &e.slots[s].bo[b]);
}

/* A split chain: the engine's scratch holds the attachment's depth between a split job and the
 * next. The chain a job belongs to follows from SPLIT and what the previous job left; only a published
 * job moves the state; a refusal for capacity keeps its role for the resubmission; a frame given up
 * ends the chain; the scratch grows only while no chain holds it, and not past the DEPTH class's BO. */
static uint64_t asked(uint32_t bo_class, uint64_t bytes)
{
    struct poulsback_engine e = {.fd = 3};
    struct poulsback_frame_bo bo;
    created_bytes = 0;
    CHECK(bo_alloc(&e, bo_class, bytes, 0, &bo) < 0);
    return created_bytes;
}
static void test_bo_sizes(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    CHECK(asked(POULSBACK_BO_CLASS_CODE, 1) == 4096 &&
          asked(POULSBACK_BO_CLASS_CODE, 4097) == 8192);
    CHECK(asked(POULSBACK_BO_CLASS_CODE, 40000) == 65536);
    CHECK(asked(POULSBACK_BO_CLASS_GENERAL, 0) == 4096 &&
          asked(POULSBACK_BO_CLASS_PDS, 4097) == 4097);
    CHECK(asked(POULSBACK_BO_CLASS_DEPTH, 9u << 20) == 9u << 20);
    CHECK(asked(POULSBACK_BO_CLASS_PARAMETER, 12288) == 12288);
    /* a size no class allows: no endless doubling, the kernel refuses it */
    CHECK(asked(POULSBACK_BO_CLASS_CODE, UINT64_MAX) == UINT64_MAX);
    CHECK(asked(POULSBACK_BO_CLASS_GENERAL, UINT64_MAX) == UINT64_MAX);
    /* the depth scratch: exact at first, then at least twice its size within 20 MiB */
    CHECK(grow_depth(&r, 5u << 20, false) < 0 && created_bytes == 5u << 20);
    r.depth.size = 5u << 20;
    CHECK(grow_depth(&r, (5u << 20) + 4096, false) < 0 && created_bytes == 10u << 20);
    r.depth.size = 10u << 20;
    CHECK(grow_depth(&r, (10u << 20) + 4096, false) < 0 && created_bytes == 20u << 20);
    r.depth.size = 12u << 20;
    CHECK(grow_depth(&r, 17u << 20, false) < 0 && created_bytes == 20u << 20);
    r.depth.size = 10u << 20;
    CHECK(grow_depth(&r, 21u << 20, false) < 0 && created_bytes == 21u << 20);
    r.depth.size = 4u << 20;
    CHECK(grow_depth(&r, 9u << 20, false) < 0 && created_bytes == 9u << 20);
    created_bytes = 0;
    r.depth.size = 4u << 20;
    CHECK(!grow_depth(&r, 4u << 20, false) && !created_bytes);
}

/* Lets go of the completions of R's slots, as poulsback_engine_destroy does. */
static void completions_dropped(struct poulsback_engine *r)
{
    poulsback_fence_reference(&r->prepared_frame, NULL);
    poulsback_fence_reference(&r->prepared_copy, NULL);
    poulsback_fence_reference(&r->copy_completion, NULL);
    for (unsigned s = 0; s < ALL_SLOTS; s++)
        poulsback_fence_reference(&r->slots[s].completion, NULL);
}

static void test_split_chain(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    struct poulsback_frame_depth_chain chain;
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct poulsback_engine_buffer target = {0};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    r.slots[0].syncobj = 7;
    r.depth = (struct poulsback_frame_bo){.handle = 11, .size = 1u << 20};
    r.chain_stencil = true;
    r.chain_pitch = 1280, r.chain_rows = 800;
    /* the role of a job: an ordinary one has no chain, the first of a split stores the scratch, a middle
     * one loads and stores it, the last loads it */
    CHECK(!job_chain(&r, false, &chain));
    CHECK(job_chain(&r, true, &chain) == &chain && !chain.load_scratch && chain.store_scratch);
    CHECK(chain.scratch_handle == 11 && chain.scratch_size == (1u << 20) && chain.stencil);
    /* the planes' geometry is the attachment's, the same for every job of the chain */
    CHECK(chain.pitch == 1280 && chain.rows == 800);
    r.depth_in_scratch = true;
    CHECK(job_chain(&r, true, &chain) && chain.load_scratch && chain.store_scratch);
    CHECK(job_chain(&r, false, &chain) && chain.load_scratch && !chain.store_scratch);
    r.chain_stencil = false;
    CHECK(job_chain(&r, false, &chain) && !chain.stencil);
    r.depth_in_scratch = false;
    /* a frame without a depth attachment, which draws into the scratch itself, is no chain job (SPLIT
     * is ignored for it: the context asks for the split of every frame it divides) and no chain is
     * open across it */
    CHECK(chain_split(true, true) && !chain_split(true, false));
    CHECK(!chain_split(false, true) && !chain_split(false, false));
    CHECK(!chain_forbidden(&r, true) && !chain_forbidden(&r, false));
    r.depth_in_scratch = true;
    CHECK(chain_forbidden(&r, false) && !chain_forbidden(&r, true));
    r.depth_in_scratch = false;
    /* published jobs move the state: a split job leaves the depth in the scratch, the next one takes
     * it, and a job that is not published changes nothing */
    submit_errno = 0;
    CHECK(!submit_job(&r, &r.slots[r.next], &job, true, &out, &publication) && out);
    CHECK(r.depth_in_scratch);
    poulsback_fence_reference(&out, NULL);
    r.query_mask = 0;
    submit_errno = EINVAL;
    publication = POULSBACK_PUBLICATION_NOT; /* poulsback_engine_submit starts every call so */
    CHECK(submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) == -EINVAL);
    CHECK(r.depth_in_scratch && publication == POULSBACK_PUBLICATION_NOT);
    submit_errno = 0;
    CHECK(!submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) && out);
    CHECK(!r.depth_in_scratch);
    poulsback_fence_reference(&out, NULL);
    /* a capacity refusal keeps the job and its role: the resubmission through poulsback_engine_submit
     * (which does not look at its arguments then) publishes it as the split it was */
    submit_errno = ENOSPC;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit_job(&r, &r.slots[r.next], &job, true, &out, &publication) == -ENOSPC);
    CHECK(!r.depth_in_scratch && r.pending_valid && r.pending_split);
    submit_errno = 0;
    CHECK(!poulsback_engine_submit(&r, &target, NULL, &out, &publication) && out);
    CHECK(r.depth_in_scratch && !r.pending_valid);
    poulsback_fence_reference(&out, NULL);
    /* a frame given up ends the chain */
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &r.writer));
    poulsback_engine_discard(&r);
    CHECK(!r.depth_in_scratch);
    r.depth_in_scratch = true;
    poulsback_engine_abort(&r);
    CHECK(!r.depth_in_scratch);
    poulsback_frame_writer_destroy(r.writer);
    r.writer = NULL;
    /* the scratch: enough for the frame, nothing to make, the stencil form recorded; none made
     * beyond the DEPTH class's BO, nor while a chain holds it (it would free the chain's depth) or
     * for another form of attachment */
    r.depth.size = 4u << 20;
    r.chain_stencil = false;
    CHECK(chain_bytes(300, 300, 0, false) == 320u * 320u * 4u);
    CHECK(chain_bytes(300, 300, 0, true) == 2u * 320u * 320u * 4u);
    CHECK(chain_bytes(300, 300, 1280, false) == chain_bytes(300, 300, 0, false));
    CHECK(chain_bytes(300, 300, 2048, true) == 2u * 512u * 320u * 4u);
    CHECK(!chain_ready(&r, 300, 300, 0, true) && r.chain_stencil);
    /* the limit, the kernel DEPTH class's 20 MiB: 8 bytes a pixel stop just under 1620 x 1620,
     * so a 1536 x 1536 or 1920 x 1200 depth+stencil frame splits and a 2048 x 2048 one
     * does not */
    CHECK(POULSBACK_BO_DEPTH_MAX_BYTES == 20u << 20);
    CHECK(chain_bytes(1600, 1600, 0, true) <= POULSBACK_BO_DEPTH_MAX_BYTES);
    CHECK(chain_bytes(1920, 1200, 0, true) <= POULSBACK_BO_DEPTH_MAX_BYTES);
    CHECK(chain_ready(&r, 1536, 1536, 0, true) != -E2BIG);
    r.depth.size = 4u << 20;
    CHECK(chain_ready(&r, 1632, 1632, 0, true) == -E2BIG && r.depth.size == (4u << 20));
    CHECK(chain_ready(&r, 2048, 2048, 0, true) == -E2BIG && r.depth.size == (4u << 20));
    /* exactly the BO is allowed (the kernel refuses only a size over it); one row more is not */
    CHECK(chain_bytes(1280, 2048, 0, true) == POULSBACK_BO_DEPTH_MAX_BYTES);
    CHECK(chain_ready(&r, 1280, 2048, 0, true) != -E2BIG);
    r.depth.size = 4u << 20;
    CHECK(chain_ready(&r, 1280, 2049, 0, true) == -E2BIG && r.depth.size == (4u << 20));
    r.depth_in_scratch = true;
    CHECK(!chain_ready(&r, 300, 300, 0, true));
    CHECK(chain_ready(&r, 300, 300, 0, false) == -EINVAL); /* the chain's form is the stencil one */
    CHECK(chain_ready(&r, 1000, 1000, 0, true) == -EINVAL && r.depth.size == (4u << 20));
    /* nor for another geometry of attachment: the chain's planes are its attachment's */
    CHECK(r.chain_pitch == 320 && r.chain_rows == 300);
    CHECK(chain_ready(&r, 300, 200, 0, true) == -EINVAL);
    CHECK(chain_ready(&r, 300, 300, 2048, true) == -EINVAL);
    r.depth_in_scratch = false;
    /* growing waits for the slots and makes a BO: without a device here the wait fails, and the scratch
     * and the chain's form stay as they were (a BO that cannot be made after the old one was freed
     * leaves no scratch, as for a frame without a depth attachment; the next frame tries again) */
    r.depth.size = 4096;
    r.chain_stencil = true;
    CHECK(chain_ready(&r, 300, 300, 0, false) < 0 && r.depth.size == 4096 && r.chain_stencil);
    completions_dropped(&r);
}

/* The draw-mask scratch: a job whose draws cut the mask names it (SUBMIT's mask_bo, its stencil plane
 * after the F32Z depth plane at the job's depth pitch) when it holds the job's planes in its depth's
 * 256 MiB window, else DRAW_MASK_CUT alone, keeping its continuation: the kernel refuses such a job
 * when it can split (ENOSPC), never admits it unsplittable. A raster-only job has
 * neither. The largest frame's scratch (2048 x 2048, 20 MiB) is asked for; a refused size is not
 * asked again in that frame, and a new frame asks again; none is asked for a new job while a kept
 * one waits, whose resubmission asks itself (test_mask_pending). */
#define CONT (3u | 1u << 24) /* a continuation background on BO 3 */
static void test_mask_scratch(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    struct poulsback_frame_job job = {
        .width = 1280, .height = 800, .bo_count = 3, .zs_pitch = 1280, .continuation = CONT};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    CHECK(mask_depth_bytes(300, 300) == 320u * 320u * 4u &&
          mask_bytes(300, 300) == 320u * 320u * 5u && mask_bytes(2048, 2048) == 20u << 20);
    /* no scratch: the cut job keeps its continuation, so the kernel refuses it */
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && !job.mask_bo && !job.mask_stencil && job.bo_count == 3 &&
          job.continuation == CONT);
    r.mask = (struct poulsback_frame_bo){
        .handle = 12, .gpu_va = 0x50400000u, .size = mask_bytes(1280, 800)};
    mask_job(&r, &job, 0x50000000u, false);
    CHECK(!job.mask_cut && !job.mask_bo && job.bo_count == 3 && job.continuation == CONT);
    /* a depth pitch wider than the frame sizes the planes */
    job.zs_pitch = 2048;
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && !job.mask_bo && job.bo_count == 3 && job.continuation == CONT);
    job.zs_pitch = 1280;
    mask_job(&r, &job, 0x40000000u, true); /* another ZLS window */
    CHECK(job.mask_cut && !job.mask_bo && job.bo_count == 3 && job.continuation == CONT);
    job.continuation = 0;
    job.raster_only = true;
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(!job.mask_cut && !job.mask_bo);
    job.raster_only = false;
    job.continuation = CONT;
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && job.mask_bo == 4 && job.mask_stencil == 1280u * 800u * 4u &&
          job.bo_count == 4 && job.bos[3].handle == 12 &&
          job.bos[3].flags == POULSBACK_SUBMIT_BO_WRITE && job.continuation == CONT);
    r.slots[0].syncobj = 7;
    submit_errno = 0;
    CHECK(!submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) && out);
    CHECK(last_flags == (POULSBACK_SUBMIT_DRAW_MASK_CUT | POULSBACK_SUBMIT_TA_NO_TEXTURES) &&
          last_mask_bo == 4 && last_mask_stencil == 1280u * 800u * 4u);
    poulsback_fence_reference(&out, NULL);
    /* the place the context keeps for a cut job (POULSBACK_ENGINE_MASK_BOS): a full frame with its
     * continuation's two (125 BOs) still takes the scratch and leaves the query's and the
     * witnesses' places */
    job.bo_count = POULSBACK_SUBMIT_MAX_BOS - POULSBACK_ENGINE_MASK_BOS - 2u;
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && job.mask_bo == POULSBACK_SUBMIT_MAX_BOS - 2u &&
          job.bo_count == POULSBACK_SUBMIT_MAX_BOS - 2u && job.continuation == CONT);
    /* past those places: no scratch, the kernel refuses the job (its frame dropped) */
    job.bo_count = POULSBACK_SUBMIT_MAX_BOS - 2u;
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && !job.mask_bo && job.bo_count == POULSBACK_SUBMIT_MAX_BOS - 2u &&
          job.continuation == CONT);
    /* making it: enough already, nothing asked; the 2048 x 2048 frame's 20 MiB asked; refused once,
     * not again in that frame; with a kept job, not asked */
    const int status = job_status;
    job_status = 1; /* the submitted job has finished: growing waits for it */
    created_bytes = 0;
    CHECK(!poulsback_engine_mask_ready(&r, 1280, 800) && !created_bytes);
    r.mask = (struct poulsback_frame_bo){0};
    CHECK(poulsback_engine_mask_ready(&r, 2048, 2048) == POULSBACK_ENGINE_MASK_NONE &&
          created_bytes == (20u << 20) && r.mask_failed == (20u << 20) && !r.mask.handle);
    created_bytes = 0;
    CHECK(poulsback_engine_mask_ready(&r, 1280, 800) == POULSBACK_ENGINE_MASK_NONE &&
          !created_bytes);
    r.mask_failed = 0;
    r.pending_valid = true;
    CHECK(poulsback_engine_mask_ready(&r, 300, 300) == POULSBACK_ENGINE_MASK_NONE &&
          !created_bytes);
    CHECK(poulsback_engine_mask_ready(NULL, 300, 300) == -EINVAL);
    /* a refused growth keeps the scratch it had: a later frame it holds still names it
     * (the old scratch was freed before the allocation) */
    r.pending_valid = false;
    r.mask = (struct poulsback_frame_bo){
        .handle = 12, .gpu_va = 0x50400000u, .size = mask_bytes(512, 512)};
    create_errno = ENOSPC;
    CHECK(poulsback_engine_mask_ready(&r, 1024, 768) == POULSBACK_ENGINE_MASK_NONE &&
          created_bytes == mask_bytes(1024, 768) && r.mask_failed == mask_bytes(1024, 768));
    CHECK(r.mask.handle == 12 && r.mask.size == mask_bytes(512, 512));
    create_errno = 0;
    created_bytes = 0;
    CHECK(!poulsback_engine_mask_ready(&r, 512, 512) && !created_bytes && r.mask.handle == 12);
    job = (struct poulsback_frame_job){
        .width = 512, .height = 512, .bo_count = 3, .zs_pitch = 512, .continuation = CONT};
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && job.mask_bo == 4 && job.bos[3].handle == 12 && job.continuation == CONT);
    /* the 2048 x 2048 frame with its 20 MiB scratch: named, so the job splits keeping its mask */
    r.mask = (struct poulsback_frame_bo){
        .handle = 13, .gpu_va = 0x51000000u, .size = mask_bytes(2048, 2048)};
    job = (struct poulsback_frame_job){
        .width = 2048, .height = 2048, .bo_count = 3, .zs_pitch = 2048, .continuation = CONT};
    CHECK(!poulsback_engine_mask_ready(&r, 2048, 2048));
    mask_job(&r, &job, 0x50000000u, true);
    CHECK(job.mask_cut && job.mask_bo == 4 && job.bos[3].handle == 13 &&
          job.mask_stencil == 2048u * 2048u * 4u && job.continuation == CONT);
    r.mask = (struct poulsback_frame_bo){0};
    job_status = status;
}

/* A cut job that SUBMIT refused goes again with the scratch, whose caller has reclaimed: one made
 * by then is named, one still too small is asked for, whatever the frame's earlier refusal, and
 * without it the job goes as it was. A scratch that the job names is neither asked for nor
 * replaced. */
static void test_mask_pending(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    struct poulsback_frame_job job = {
        .width = 1280, .height = 800, .bo_count = 3, .zs_pitch = 1280, .continuation = CONT};
    struct poulsback_engine_buffer target = {0};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    const uint64_t bytes = mask_bytes(1280, 800);
    r.slots[0].syncobj = 7;
    r.pending_depth_va = 0x50000000u;
    mask_job(&r, &job, r.pending_depth_va, true);
    submit_errno = ENOSPC;
    CHECK(submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) == -ENOSPC &&
          r.pending_valid && last_flags & POULSBACK_SUBMIT_DRAW_MASK_CUT && !last_mask_bo);
    /* no room yet: asked for once with each resubmission, and the job goes without it */
    r.mask_failed = bytes;
    for (unsigned i = 0; i < 2; i++) {
        const unsigned asked = bo_creates, sent = submits;
        CHECK(poulsback_engine_submit(&r, &target, NULL, &out, &publication) == -ENOSPC &&
              bo_creates == asked + 1u && created_bytes == bytes && submits == sent + 1u &&
              last_bo_count == 3 && !last_mask_bo && r.pending_valid);
    }
    /* it is there: named, in the kept job too, so that a further refusal asks for none */
    r.mask = (struct poulsback_frame_bo){.handle = 12, .gpu_va = 0x50400000u, .size = bytes};
    const unsigned asked = bo_creates;
    CHECK(poulsback_engine_submit(&r, &target, NULL, &out, &publication) == -ENOSPC &&
          last_bo_count == 4 && last_mask_bo == 4 && last_bos[3].handle == 12 &&
          last_mask_stencil == 1280u * 800u * 4u && r.pending.mask_bo == 4);
    r.mask.size = 4096;
    submit_errno = 0;
    CHECK(!poulsback_engine_submit(&r, &target, NULL, &out, &publication) && out &&
          last_bo_count == 4 && last_mask_bo == 4 && !r.pending_valid && bo_creates == asked);
    poulsback_fence_reference(&out, NULL);
    /* a job that cuts nothing asks for nothing */
    r.mask = (struct poulsback_frame_bo){0};
    mask_job(&r, &job, r.pending_depth_va, false);
    submit_errno = ENOSPC;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) == -ENOSPC);
    submit_errno = 0;
    CHECK(!poulsback_engine_submit(&r, &target, NULL, &out, &publication) && out &&
          bo_creates == asked && last_bo_count == 3 && !last_mask_bo);
    poulsback_fence_reference(&out, NULL);
    completions_dropped(&r);
}

/* The resubmission of a cut job without its scratch waits for every slot's job before it asks for
 * one. After a failed one it returns that job's error, and nothing is asked for or sent. */
static void test_mask_pending_lost(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    struct poulsback_frame_job job = {
        .width = 1280, .height = 800, .bo_count = 3, .zs_pitch = 1280, .continuation = CONT};
    struct poulsback_engine_buffer target = {0};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    const int status = job_status;
    r.slots[0].syncobj = 7;
    r.pending_depth_va = 0x50000000u;
    mask_job(&r, &job, r.pending_depth_va, true);
    submit_errno = ENOSPC;
    CHECK(submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) == -ENOSPC &&
          r.pending_valid);
    submit_errno = 0;
    r.slots[1].syncobj = 8;
    in_flight(&r.slots[1].used, &r.slots[1].completion);
    job_status = -EIO;
    const unsigned asked = bo_creates, sent = submits;
    CHECK(poulsback_engine_submit(&r, &target, NULL, &out, &publication) == -EIO && !out &&
          publication == POULSBACK_PUBLICATION_NOT && bo_creates == asked && submits == sent);
    completions_dropped(&r);
    job_status = status;
}

/* A copy without a draw takes the next slot, goes as a raster-only job without a mask or a depth
 * buffer, and leaves no frame open. The writer's refusal sends nothing. The kernel's for want of
 * room keeps the job until the caller gives it up, and another copy is refused meanwhile, as it is
 * beside an open frame. */
static void test_copy_job(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_engine e = {.fd = 3, .frames = SLOTS};
    const struct poulsback_frame_copy copy = {.source = 77, .width = 300, .height = 200};
    const struct poulsback_engine_buffer target = {
        .handle = 78, .stride = 8192, .gpu_va = 0x1004u, .size = 1u << 24};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_MAY;
    const int status = job_status;
    uint64_t address;
    job_status = 1;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &e.writer));
    for (unsigned s = 0; s < SLOTS; s++) {
        e.slots[s].syncobj = 20u + s;
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            CHECK(!fake_alloc(NULL, slot_class[b], slot_bytes[0][b], &e.slots[s].bo[b]));
    }
    for (unsigned i = 0; i < 2; i++) {
        const unsigned sent = submits;
        CHECK(!poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) && out &&
              publication == POULSBACK_PUBLICATION_CONFIRMED);
        CHECK(submits == sent + 1u && submitted[submits % 4u] == 20u + i && last_bo_count == 1 &&
              last_bos[0].handle == 77 && !last_mask_bo);
        CHECK(last_flags == POULSBACK_SUBMIT_RASTER_ONLY);
        CHECK(ended.target.handle == 78 && ended.target.stride == 8192 &&
              ended.target.gpu_va == 0x1004u && ended.target.size == 1u << 24);
        CHECK(!poulsback_frame_open(e.writer) && !e.pending_valid && !e.busy);
        poulsback_fence_reference(&out, NULL);
    }
    const unsigned sent = submits;
    end_error = -EINVAL;
    CHECK(poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) == -EINVAL && !out &&
          publication == POULSBACK_PUBLICATION_NOT && submits == sent && !e.busy);
    end_error = 0;
    submit_errno = ENOSPC;
    CHECK(poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) == -ENOSPC && !out &&
          publication == POULSBACK_PUBLICATION_NOT && submits == sent + 1u &&
          poulsback_engine_resubmittable(&e));
    submit_errno = 0;
    CHECK(poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) == -EINVAL);
    poulsback_engine_abort(&e);
    CHECK(!e.busy);
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, 16, 64, &address));
    CHECK(poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) == -EINVAL &&
          submits == sent + 1u);
    poulsback_engine_abort(&e);
    CHECK(!poulsback_engine_submit_copy(&e, &copy, &target, &out, &publication) && out);
    poulsback_fence_reference(&out, NULL);
    completions_dropped(&e);
    poulsback_frame_writer_destroy(e.writer);
    for (unsigned s = 0; s < SLOTS; s++)
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            fake_free(NULL, &e.slots[s].bo[b]);
    job_status = status;
}

/* A refused mask scratch is asked again in the next frame (one transient refusal does not
 * last the process). */
static void test_mask_retry(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_engine e = {.fd = 3, .frames = SLOTS};
    uint64_t address;
    const int status = job_status;
    job_status = 1;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &e.writer));
    for (unsigned s = 0; s < SLOTS; s++)
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            CHECK(!fake_alloc(NULL, slot_class[b], slot_bytes[0][b], &e.slots[s].bo[b]));
    created_bytes = 0;
    CHECK(poulsback_engine_mask_ready(&e, 1280, 800) == POULSBACK_ENGINE_MASK_NONE &&
          created_bytes == mask_bytes(1280, 800) && e.mask_failed == mask_bytes(1280, 800));
    created_bytes = 0;
    CHECK(poulsback_engine_mask_ready(&e, 1280, 800) == POULSBACK_ENGINE_MASK_NONE &&
          !created_bytes); /* not again in this frame */
    /* the next frame opens */
    CHECK(!poulsback_engine_local(&e, POULSBACK_LOCAL_VERTEX, 176, 22636, &address));
    CHECK(poulsback_frame_open(e.writer) && !e.mask_failed);
    CHECK(poulsback_engine_mask_ready(&e, 1280, 800) == POULSBACK_ENGINE_MASK_NONE &&
          created_bytes == mask_bytes(1280, 800));
    poulsback_frame_writer_destroy(e.writer);
    for (unsigned s = 0; s < SLOTS; s++)
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            fake_free(NULL, &e.slots[s].bo[b]);
    job_status = status;
}

/* A frame with a depth attachment sizes the scratch for a Z-free end (docs/internals/mesa/frames.md#z-free-frames)
 * at its first operation only, to the size a Z-free part last missed, never while a chain holds it,
 * and a failed allocation is no refusal and is not asked again for that size; a depth-less frame's
 * still is. */
static void test_zfree_scratch(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    struct poulsback_frame_shape shape = {0};
    shape.width = 1280, shape.height = 800;
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &r.writer));
    created_bytes = 0;
    /* a frame with a depth attachment grows it only to a size a Z-free part missed */
    CHECK(!scratch_depth(&r, &shape) && !created_bytes);
    r.zfree_need = 4096000u;
    r.depth_in_scratch = true;
    CHECK(!scratch_depth(&r, &shape) && !created_bytes);
    r.depth_in_scratch = false;
    CHECK(!scratch_depth(&r, &shape) && created_bytes == 4096000u && !r.depth.size);
    CHECK(r.zfree_failed == 4096000u);
    created_bytes = 0;
    CHECK(!scratch_depth(&r, &shape) && !created_bytes);
    shape.no_depth = true;
    CHECK(scratch_depth(&r, &shape) < 0 && created_bytes == 4096000u);
    /* a refused optional growth keeps the scratch it had; a refused required one, which cannot use
     * the smaller scratch, gives it back before the context reclaims and asks again */
    r.depth = (struct poulsback_frame_bo){.handle = 21, .gpu_va = 0x50000000u, .size = 1u << 20};
    r.zfree_failed = 0;
    shape.no_depth = false;
    CHECK(!scratch_depth(&r, &shape) && created_bytes == 4096000u && r.depth.handle == 21 &&
          r.depth.size == 1u << 20 && r.zfree_failed == 4096000u);
    shape.no_depth = true;
    CHECK(scratch_depth(&r, &shape) < 0 && !r.depth.handle && !r.depth.size);
    poulsback_frame_writer_destroy(r.writer);
}
/* A Z-free frame (docs/internals/mesa/frames.md#z-free-frames): the scratch in the attachment's place, unloaded
 * and stored, at the attachment's pitch, only outside a chain and when sized for the frame and that
 * pitch; else the attachment's form. */
static void test_zfree(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    const struct poulsback_engine_buffer attachment = {21,
                                                       0,
                                                       0x40000000u,
                                                       4096000u,
                                                       .no_depth_load = false,
                                                       .zfree = true,
                                                       .stencil_at = 4096000u};
    struct poulsback_engine_buffer out;
    r.depth = (struct poulsback_frame_bo){.handle = 11, .gpu_va = 0x30000000u, .size = 4096000u};
    CHECK(zfree_depth(&r, &attachment, 800, 4096000u, &out));
    CHECK(out.handle == 11 && out.gpu_va == 0x30000000u && out.size == 4096000u &&
          out.stride == 0 && out.no_depth_load && out.zfree && !out.stencil_at);
    /* a chain holds the scratch; a scratch short of the frame or of the attachment's pitch */
    r.depth_in_scratch = true;
    CHECK(!zfree_depth(&r, &attachment, 800, 4096000u, &out));
    r.depth_in_scratch = false;
    CHECK(!zfree_depth(&r, &attachment, 800, 4096001u, &out));
    struct poulsback_engine_buffer pitched = attachment;
    pitched.stride = 8192;
    CHECK(!zfree_depth(&r, &pitched, 800, 4096000u, &out));
    CHECK(zfree_depth(&r, &pitched, 480, 4096000u, &out) && out.stride == 8192);
    r.depth = (struct poulsback_frame_bo){0};
    CHECK(!zfree_depth(&r, &attachment, 1, 0, &out));
}

/* A region renders as one only for a job that loads no depth or stencil, decided after the Z-free
 * choice (docs/internals/mesa/frames.md#region-frames): a Z-free part's scratch, or an invalid window entry's
 * unloaded attachment; not a part that asked Z-free and kept its attachment (a valid entry, the
 * scratch never sized), nor a split or the part after one. */
static void test_region_rule(void)
{
    struct poulsback_engine r = {.fd = 3, .frames = SLOTS};
    const struct poulsback_engine_buffer target = {
        7, 5120, 0x50000000u, 4096000u, .region_width = 512, .region_height = 512};
    const struct poulsback_engine_buffer attachment = {
        21, 0, 0x40000000u, 4096000u, .no_depth_load = false, .zfree = true};
    struct poulsback_engine_buffer zfree, unloaded = attachment;
    unloaded.no_depth_load = true;
    CHECK(!zfree_depth(&r, &attachment, 800, 4096000u, &zfree));
    CHECK(!region_taken(&r, &target, &attachment, false));
    r.depth = (struct poulsback_frame_bo){.handle = 11, .gpu_va = 0x30000000u, .size = 4096000u};
    CHECK(zfree_depth(&r, &attachment, 800, 4096000u, &zfree) &&
          region_taken(&r, &target, &zfree, false));
    CHECK(region_taken(&r, &target, &unloaded, false));
    r.depth_in_scratch = true;
    CHECK(!region_taken(&r, &target, &unloaded, false));
    r.depth_in_scratch = false;
    const struct poulsback_engine_buffer whole = {7, 5120, 0x50000000u, 4096000u};
    CHECK(!region_taken(&r, &whole, &zfree, false));
    /* a split stores the chain's scratch, which the next part loads: whole */
    CHECK(!region_taken(&r, &target, &zfree, true) && !region_taken(&r, &target, &unloaded, true));
}

/* One frame of RING (true: utility) published with a running job: the open is what is checked. */
static void ring_frame(struct poulsback_engine *e, bool utility)
{
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    CHECK(!frame_open(e, utility) && (e->open >= SLOTS) == utility);
    CHECK(!submit_job(e, &e->slots[e->open], &job, false, &out, &publication) && out);
    poulsback_fence_reference(&out, NULL);
    poulsback_frame_abort(e->writer);
}
/* An engine with both rings on fake buffers, syncobj N for slot N - 1. */
static const struct poulsback_frame_bo_ops ring_ops = {NULL, fake_alloc, fake_free, fake_idle};
static void ring_engine(struct poulsback_engine *e)
{
    *e = (struct poulsback_engine){.fd = 3, .ring = RING_MADE, .frames = SLOTS};
    CHECK(!poulsback_frame_writer_create(&ring_ops, SGX_USE_SGX535, &e->writer));
    for (unsigned s = 0; s < ALL_SLOTS; s++) {
        e->slots[s].syncobj = s + 1u;
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            CHECK(!fake_alloc(NULL, slot_class[b], slot_bytes[s >= SLOTS][b], &e->slots[s].bo[b]));
    }
}
static void ring_engine_free(struct poulsback_engine *e)
{
    poulsback_frame_writer_destroy(e->writer);
    completions_dropped(e);
    for (unsigned s = 0; s < ALL_SLOTS; s++) {
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            fake_free(NULL, &e->slots[s].bo[b]);
    }
}
/* A submit of the open frame's slot, or of the kept frame again: its result. */
static int code_submit(struct poulsback_engine *e)
{
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    code_writes = 0;
    if (!e->pending_valid)
        CHECK(!frame_open(e, false));
    const int ret = submit_job(e, &e->slots[e->open], e->pending_valid ? &e->pending : &job, false,
                               &out, &publication);
    CHECK((publication == POULSBACK_PUBLICATION_NOT) == (ret != 0));
    poulsback_fence_reference(&out, NULL);
    if (!e->pending_valid)
        poulsback_frame_abort(e->writer);
    return ret;
}
static void test_code_write(void)
{
    static const uint32_t nops[8] = {1, 0xfc000000u, 2, 0xfc000000u,
                                     3, 0xfc000000u, 4, 0xfc000000u};
    static const uint32_t bad[2] = {0x1234u, 0xf8000001u};
    static struct poulsback_engine e;
    struct poulsback_frame_bo *bo[2];
    const int status = job_status;
    unsigned before;
    job_status = 1;
    ring_engine(&e);
    for (unsigned i = 0; i < 2; i++) {
        bo[i] = &e.slots[i].bo[LOAD_CODE];
        bo[i]->code = calloc(1, sizeof(*bo[i]->code));
        CHECK(bo[i]->code);
        *bo[i]->code =
            (struct poulsback_code){.list = &e.code, .handle = bo[i]->handle, .map = bo[i]->map};
        code_bo[i].handle = bo[i]->handle;
    }
    CHECK(!code_submit(&e) && !code_writes);
    /* two writes into one buffer, the second through a copy of its poulsback_frame_bo, and one into
     * another: a request a buffer, over all its changes, before the SUBMIT */
    const struct poulsback_frame_bo copy = *bo[0];
    poulsback_frame_put(bo[0], 64, nops, 16);
    poulsback_frame_put(&copy, 32, nops, 8);
    poulsback_frame_put(bo[1], 4088, nops, 8);
    before = submits;
    CHECK(!code_submit(&e) && code_writes == 2 && submits == before + 1u);
    CHECK(code_written[0].handle == bo[1]->handle && code_written[0].offset == 4088 &&
          code_written[0].size == 8 && code_after[0] == before);
    CHECK(code_written[1].handle == bo[0]->handle && code_written[1].offset == 32 &&
          code_written[1].size == 48 && code_after[1] == before);
    CHECK(!memcmp(code_bo[0].bytes, bo[0]->map, 4096) &&
          !memcmp(code_bo[1].bytes, bo[1]->map, 4096));
    /* the same bytes again change nothing */
    poulsback_frame_put(bo[0], 64, nops, 16);
    CHECK(!e.code && !code_submit(&e) && !code_writes);
    /* a frame given up after its write: the next submit still has the bytes written, once */
    CHECK(!frame_open(&e, false));
    poulsback_frame_put(bo[0], 128, nops, 32);
    poulsback_frame_abort(e.writer);
    poulsback_frame_put(bo[0], 128, nops, 32);
    CHECK(!code_submit(&e) && code_writes == 1 && code_written[0].offset == 128 &&
          code_written[0].size == 32 && !memcmp(code_bo[0].bytes, bo[0]->map, 4096));
    CHECK(!code_submit(&e) && !code_writes);
    /* no memory in the kernel: the frame and the change are kept for the resubmission */
    poulsback_frame_put(bo[0], 256, nops, 8);
    code_errno = ENOMEM, before = submits;
    CHECK(code_submit(&e) == -ENOMEM && code_writes == 1 && submits == before);
    CHECK(poulsback_engine_resubmittable(&e) && e.code == bo[0]->code);
    code_errno = 0;
    CHECK(!code_submit(&e) && code_writes == 1 && submits == before + 1u && !e.code);
    CHECK(!poulsback_engine_resubmittable(&e) && !memcmp(code_bo[0].bytes, bo[0]->map, 4096));
    /* any other failure submits nothing, keeps no frame and is no refusal of the client's */
    static const int fatal[] = {EFAULT, ENOENT, EINVAL, EIO};
    poulsback_frame_put(bo[0], 512, nops, 8);
    for (unsigned i = 0; i < ARRAY_SIZE(fatal); i++) {
        struct poulsback_lost_view view = {0};
        poulsback_lost_view_init(&view);
        code_errno = fatal[i], before = submits;
        CHECK(code_submit(&e) == -fatal[i] && submits == before && e.code == bo[0]->code);
        CHECK(!poulsback_engine_resubmittable(&e) && !poulsback_engine_rejected(&e));
        CHECK((poulsback_lost_status(&view) == PIPE_UNKNOWN_CONTEXT_RESET) == (fatal[i] == EIO));
    }
    code_errno = 0;
    CHECK(!code_submit(&e) && code_writes == 1);
    /* a refused instruction is named by its program, here one of the writer's own */
    char *text = NULL;
    size_t length = 0;
    FILE *const err = stderr, *const capture = open_memstream(&text, &length);
    CHECK(capture);
    poulsback_frame_put(bo[0], 520, bad, 8);
    stderr = capture;
    const int refused = code_submit(&e);
    fclose(stderr);
    stderr = err;
    CHECK(refused == -EINVAL && !poulsback_engine_rejected(&e) && e.code == bo[0]->code);
    CHECK(strstr(text, "program 0, instruction 65, words 0x00001234 0xf8000001"));
    free(text);
    /* a buffer that goes takes its change with it */
    poulsback_frame_put(bo[1], 0, nops, 8);
    CHECK(e.code == bo[1]->code);
    for (unsigned i = 0; i < 2; i++) {
        code_free(bo[i]->code);
        bo[i]->code = NULL;
        CHECK((e.code != NULL) == !i);
    }
    ring_engine_free(&e);
    job_status = status;
}
/* The programs the witnesses reported, the last one's name */
static unsigned witness_reports;
static char witness_reported[128];
static void witness_report(const char *program)
{
    witness_reports++;
    snprintf(witness_reported, sizeof(witness_reported), "%s", program);
}
/* A witness BO as poulsback_bo_create would map it: page memory munmap frees. */
static void witness_bo(struct poulsback_frame_bo *bo, uint32_t handle, uint64_t gpu_va)
{
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED);
    memset(map, 0xa5, 4096); /* stale words: a handout zeroes its own */
    *bo = (struct poulsback_frame_bo){
        .handle = handle, .gpu_va = gpu_va, .size = POULSBACK_ENGINE_WITNESSES * 4u, .map = map};
}
static void test_witnesses(void)
{
    struct poulsback_engine e;
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    const int status = job_status;
    uint32_t at[POULSBACK_ENGINE_WITNESSES + 2u], again;
    char name[32];
    ring_engine(&e);
    job_status = 1;
    submit_errno = 0;
    /* a slot's BO is made at its first witness, asked once a frame: refused, the draw goes on
     * with the query BO's sink dword (1), unreported, and the frame's jobs list the query BO
     * written once, with or without queries */
    e.query = (struct poulsback_frame_bo){.handle = 98, .gpu_va = 0x1000000u};
    create_errno = ENOSPC;
    unsigned creates = bo_creates;
    CHECK(!frame_open(&e, false));
    struct slot *sink = &e.slots[e.open];
    CHECK(poulsback_engine_witness(&e, "p0", &at[0]) == 1 &&
          at[0] == 0x1000000u + POULSBACK_ENGINE_QUERY_SLOTS * 32u && sink->sunk &&
          !sink->witnesses && !sink->witness_bo.handle && bo_creates == creates + 1u);
    CHECK(poulsback_engine_witness(&e, "p1", &at[1]) == 1 && at[1] == at[0] &&
          bo_creates == creates + 1u);
    create_errno = 0;
    for (unsigned queries = 0; queries < 2; queries++) {
        struct poulsback_frame_job sunk = job;
        e.query_mask = (uint8_t)queries;
        publication = POULSBACK_PUBLICATION_NOT;
        CHECK(!submit(&e, sink, &sunk, &out, &publication) && out);
        CHECK(last_bo_count == 2u && last_bos[1].handle == 98 &&
              last_bos[1].flags == POULSBACK_SUBMIT_BO_WRITE &&
              last_query_bo == (queries ? 2u : 0u));
        poulsback_fence_reference(&out, NULL);
    }
    e.query_mask = 0;
    poulsback_frame_abort(e.writer);
    poulsback_engine_witnesses_done(&e);
    CHECK(!witness_reports);
    /* the slot's next frame asks again */
    CHECK(!frame_open(&e, false) && &e.slots[e.open] == sink && !sink->sunk &&
          !sink->witness_refused);
    poulsback_frame_abort(e.writer);
    for (unsigned k = 0; k < ALL_SLOTS; k++)
        witness_bo(&e.slots[k].witness_bo, 200u + k, 0x20000000u + k * 0x10000u);
    poulsback_engine_witness_report(&e, witness_report);
    /* sixteen programs: a dword each, inside the slot's BO, zeroed when handed out; the same name
     * again is the same dword, not zeroed again (an earlier job of the frame may have written
     * it) */
    CHECK(!frame_open(&e, false));
    struct slot *s = &e.slots[e.open];
    uint32_t *word = (uint32_t *)s->witness_bo.map;
    for (unsigned k = 0; k < POULSBACK_ENGINE_WITNESSES; k++) {
        snprintf(name, sizeof(name), "p%u", k);
        CHECK(!poulsback_engine_witness(&e, name, &at[k]));
        CHECK(at[k] == s->witness_bo.gpu_va + 4u * k && !(at[k] & 3u) &&
              at[k] + 4u <= s->witness_bo.gpu_va + s->witness_bo.size && !word[k]);
    }
    word[3] = 7;
    CHECK(!poulsback_engine_witness(&e, "p3", &again) && again == at[3] && word[3] == 7);
    word[3] = 0;
    /* the 17th and 18th share the last dword, which is not zeroed again */
    word[15] = 9;
    CHECK(!poulsback_engine_witness(&e, "p16", &at[16]) && at[16] == at[15] && word[15] == 9);
    CHECK(!poulsback_engine_witness(&e, "p17", &at[17]) && at[17] == at[15]);
    CHECK(s->witnesses == POULSBACK_ENGINE_WITNESSES && s->shared);
    word[15] = 0;
    /* the slot's jobs list its BO written, before the query BO, which stays the query's */
    e.query = (struct poulsback_frame_bo){.handle = 99};
    e.query_mask = 1;
    CHECK(!submit_job(&e, s, &job, false, &out, &publication) && out);
    CHECK(last_bo_count == 3u && last_bos[1].handle == s->witness_bo.handle &&
          last_bos[1].flags == POULSBACK_SUBMIT_BO_WRITE && last_bos[2].handle == 99 &&
          last_query_bo == 3u);
    poulsback_fence_reference(&out, NULL);
    /* a job with every place taken is refused, as the kernel would */
    struct poulsback_frame_job full = job;
    full.bo_count = POULSBACK_SUBMIT_MAX_BOS;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit(&e, s, &full, &out, &publication) == -EINVAL && !out);
    e.query_mask = 0;
    /* the frame is open: its dwords are not read, even when its jobs have ended */
    word[2] = 1;
    poulsback_engine_witnesses_done(&e);
    CHECK(!witness_reports && s->witnesses == POULSBACK_ENGINE_WITNESSES);
    /* closed and its job ended: the written dwords report, the shared one saying so */
    word[15] = 1;
    poulsback_frame_abort(e.writer);
    poulsback_engine_witnesses_done(&e);
    CHECK(witness_reports == 2u && !s->witnesses && !s->shared &&
          !strcmp(witness_reported, "p15 or a later program of the frame"));
    /* a frame whose job still runs is not read; once the engine's idle has waited for it, it is
     * (the context's wait for its jobs) */
    witness_reports = 0;
    CHECK(!frame_open(&e, false));
    s = &e.slots[e.open];
    word = (uint32_t *)s->witness_bo.map;
    CHECK(!poulsback_engine_witness(&e, "q", &at[0]) && !word[0]);
    job_status = 0, job_final = 1;
    CHECK(!submit_job(&e, s, &job, false, &out, &publication) && out);
    poulsback_fence_reference(&out, NULL);
    poulsback_frame_abort(e.writer);
    word[0] = 3;
    poulsback_engine_witnesses_done(&e);
    CHECK(!witness_reports && s->witnesses == 1u);
    CHECK(!poulsback_engine_idle(&e) && !witness_reports);
    poulsback_engine_witnesses_done(&e);
    CHECK(witness_reports == 1u && !strcmp(witness_reported, "q"));
    /* the slot's next frame reads what its last one left (a frame given up reopens its slot) */
    job_status = 1;
    witness_reports = 0;
    CHECK(!frame_open(&e, false));
    s = &e.slots[e.open];
    CHECK(!poulsback_engine_witness(&e, "r", &at[0]));
    ((uint32_t *)s->witness_bo.map)[0] = 1;
    poulsback_frame_abort(e.writer);
    CHECK(!frame_open(&e, false) && &e.slots[e.open] == s && !s->witnesses);
    CHECK(witness_reports == 1u && !strcmp(witness_reported, "r"));
    poulsback_frame_abort(e.writer);
    witness_reports = 0;
    /* a frame its SUBMIT refused for capacity is kept for one resubmission (the context retires
     * its earlier jobs, which reads ended frames, in between): its dwords stay unread, and the
     * resubmitted job lists its BO written again */
    s = &e.slots[e.open];
    CHECK(!frame_open(&e, false) && &e.slots[e.open] == s &&
          !poulsback_engine_witness(&e, "k", &at[0]));
    submit_errno = ENOSPC;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit_job(&e, s, &job, false, &out, &publication) == -ENOSPC && !out &&
          poulsback_engine_resubmittable(&e));
    submit_errno = 0;
    poulsback_frame_abort(e.writer);
    ((uint32_t *)s->witness_bo.map)[0] = 1;
    poulsback_engine_witnesses_done(&e);
    CHECK(!witness_reports && s->witnesses == 1u);
    CHECK(!submit_job(&e, s, &e.pending, false, &out, &publication) && out);
    CHECK(last_bo_count == 2u && last_bos[1].handle == s->witness_bo.handle &&
          last_bos[1].flags == POULSBACK_SUBMIT_BO_WRITE);
    poulsback_fence_reference(&out, NULL);
    poulsback_engine_witnesses_done(&e);
    CHECK(witness_reports == 1u && !strcmp(witness_reported, "k") && !s->witnesses);
    witness_reports = 0;
    /* without a callback, read and dropped */
    s = &e.slots[e.open];
    CHECK(!frame_open(&e, false) && !poulsback_engine_witness(&e, "t", &at[0]));
    ((uint32_t *)s->witness_bo.map)[0] = 1;
    poulsback_frame_abort(e.writer);
    poulsback_engine_witness_report(&e, NULL);
    poulsback_engine_witnesses_done(&e);
    CHECK(!witness_reports && !s->witnesses);
    /* the engine's end reads every slot's */
    poulsback_engine_witness_report(&e, witness_report);
    struct poulsback_engine *end = calloc(1, sizeof(*end));
    CHECK(end);
    end->fd = -1, end->frames = 1, end->truncated = witness_report;
    witness_bo(&end->slots[2].witness_bo, 300, 0x21000000u);
    end->slots[2].witnesses = 1;
    snprintf(end->slots[2].witness[0], sizeof(end->slots[2].witness[0]), "%s", "u");
    ((uint32_t *)end->slots[2].witness_bo.map)[0] = 1;
    int destroyed = 0;
    CHECK(!poulsback_engine_destroy(end, &destroyed) && destroyed == 1);
    CHECK(witness_reports == 1u && !strcmp(witness_reported, "u"));
    for (unsigned k = 0; k < ALL_SLOTS; k++) {
        munmap(e.slots[k].witness_bo.map, 4096);
        e.slots[k].witness_bo = (struct poulsback_frame_bo){0};
    }
    ring_engine_free(&e);
    job_status = status;
}

/* One part of a 1280 x 800 frame submitted into TARGET and DEPTH (SPLIT: as a split), published:
 * `ended` holds what its frame end was given. */
static void end_part(struct poulsback_engine *e, const struct poulsback_engine_buffer *target,
                     const struct poulsback_engine_buffer *depth, bool split)
{
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    CHECK(!frame_open(e, false));
    CHECK(!(split ? poulsback_engine_submit_split : poulsback_engine_submit)(e, target, depth, &out,
                                                                             &publication) &&
          out);
    poulsback_fence_reference(&out, NULL);
    poulsback_frame_abort(e->writer);
}
static bool ended_region(void)
{
    return ended.target.region_width == 512 && ended.target.region_height == 512;
}
/* The outcome bits of a part that asked for its region and did not get it, and of one that
 * asked Z-free and kept its attachment. */
#define REGION_WHOLE (POULSBACK_ENGINE_REGION | POULSBACK_ENGINE_REGION_WHOLE)
#define ZFREE_KEPT (POULSBACK_ENGINE_ZFREE | POULSBACK_ENGINE_ZFREE_KEPT)
/* A submit's Z-free and region choices as its frame end receives them (docs/internals/mesa/frames.md#z-free-frames,
 * #region-frames): a part that asks Z-free and a 512 x 512 region of a window whose depth and
 * stencil need a load otherwise. */
static void test_submit_ends(void)
{
    const uint64_t bytes = 1280u * 800u * 4u;
    const struct poulsback_engine_buffer target = {
        7, 5120, 0x50000000u, bytes, .region_width = 512, .region_height = 512};
    const struct poulsback_engine_buffer attachment = {21, 0, 0x40000000u, bytes, .zfree = true};
    struct poulsback_engine_buffer unloaded = attachment;
    struct poulsback_engine e;
    const int status = job_status;
    ring_engine(&e);
    job_status = 1;
    submit_errno = 0;
    /* a scratch short of the frame: the attachment, loaded, at the whole extent, and the size the
     * part missed is kept for the next frame's scratch */
    e.depth = (struct poulsback_frame_bo){.handle = 11, .gpu_va = 0x30000000u, .size = bytes - 1u};
    end_part(&e, &target, &attachment, false);
    CHECK(ended.depth.handle == 21 && ended.depth.gpu_va == 0x40000000u &&
          !ended.depth.no_depth_load && !ended.depth.chain && !ended.target.region_width &&
          !ended.target.region_height && e.zfree_need == bytes);
    CHECK(poulsback_engine_outcome(&e) == (REGION_WHOLE | ZFREE_KEPT));
    /* a scratch that holds it: the scratch in the attachment's place, unloaded, and the region */
    e.depth.size = bytes, e.zfree_need = 0;
    end_part(&e, &target, &attachment, false);
    CHECK(ended.depth.handle == 11 && ended.depth.gpu_va == 0x30000000u &&
          ended.depth.size == bytes && ended.depth.no_depth_load && !ended.depth.chain &&
          ended_region() && !e.zfree_need);
    CHECK(ended.target.handle == 7 && ended.target.stride == 5120);
    CHECK(poulsback_engine_outcome(&e) == (POULSBACK_ENGINE_REGION | POULSBACK_ENGINE_ZFREE));
    /* a part that does not ask Z-free: its attachment, and the region when that needs no load */
    unloaded.zfree = false;
    end_part(&e, &target, &unloaded, false);
    CHECK(ended.depth.handle == 21 && !ended.depth.no_depth_load && !ended.target.region_width);
    CHECK(poulsback_engine_outcome(&e) == REGION_WHOLE);
    unloaded.no_depth_load = true;
    end_part(&e, &target, &unloaded, false);
    CHECK(ended.depth.handle == 21 && ended.depth.no_depth_load && ended_region());
    CHECK(poulsback_engine_outcome(&e) == POULSBACK_ENGINE_REGION);
    /* a frame without depth: the scratch stands in, loads nothing, and the region is taken */
    end_part(&e, &target, NULL, false);
    CHECK(ended.depth.handle == 11 && !ended.depth.stride && ended.depth.no_depth_load &&
          !ended.depth.chain && ended_region());
    CHECK(poulsback_engine_outcome(&e) == POULSBACK_ENGINE_REGION);
    /* a split is neither: it stores the chain's scratch from the attachment, whole; nor is the
     * part after it, which loads that scratch and misses no scratch size */
    end_part(&e, &target, &attachment, true);
    CHECK(ended.depth.handle == 21 && !ended.depth.no_depth_load && ended.store && !ended.load &&
          !ended.target.region_width && e.depth_in_scratch);
    /* a split asks nothing Z-free; the part after it does, and the chain holds the scratch */
    CHECK(poulsback_engine_outcome(&e) == REGION_WHOLE);
    end_part(&e, &target, &attachment, false);
    CHECK(ended.depth.handle == 21 && !ended.depth.no_depth_load && ended.load && !ended.store &&
          !ended.target.region_width && !e.depth_in_scratch && !e.zfree_need);
    CHECK(poulsback_engine_outcome(&e) == (REGION_WHOLE | ZFREE_KEPT));
    /* an unloaded attachment's split and the part after it are whole too */
    end_part(&e, &target, &unloaded, true);
    CHECK(ended.depth.handle == 21 && ended.store && !ended.target.region_width);
    CHECK(poulsback_engine_outcome(&e) == REGION_WHOLE);
    end_part(&e, &target, &unloaded, false);
    CHECK(ended.depth.handle == 21 && ended.load && !ended.target.region_width);
    CHECK(poulsback_engine_outcome(&e) == REGION_WHOLE);
    /* a region the engine hands on and the writer declines (the job comes back at another
     * extent) is reported whole */
    end_declines = true;
    end_part(&e, &target, &unloaded, false);
    CHECK(ended_region() && poulsback_engine_outcome(&e) == REGION_WHOLE);
    end_declines = false;
    struct pipe_fence_handle *none = NULL;
    enum poulsback_publication publication;
    /* a frame end that fails reports nothing: no part was rendered */
    end_error = -ENOMEM;
    CHECK(!frame_open(&e, false));
    CHECK(poulsback_engine_submit(&e, &target, &unloaded, &none, &publication) == -ENOMEM &&
          !none && publication == POULSBACK_PUBLICATION_NOT && !poulsback_engine_outcome(&e));
    end_error = 0;
    poulsback_frame_abort(e.writer);
    /* a job SUBMIT refuses for capacity is kept with its part: the resubmission, which ends no
     * frame, reports the same part, and the caller counts only the one that publishes */
    submit_errno = ENOSPC;
    CHECK(!frame_open(&e, false));
    CHECK(poulsback_engine_submit(&e, &target, &unloaded, &none, &publication) == -ENOSPC &&
          !none && e.pending_valid && poulsback_engine_outcome(&e) == POULSBACK_ENGINE_REGION);
    submit_errno = 0;
    CHECK(!poulsback_engine_submit(&e, &target, &unloaded, &none, &publication) && none &&
          !e.pending_valid && publication != POULSBACK_PUBLICATION_NOT &&
          poulsback_engine_outcome(&e) == POULSBACK_ENGINE_REGION);
    poulsback_fence_reference(&none, NULL);
    poulsback_frame_abort(e.writer);
    /* a submit that ends no frame reports nothing of the one before */
    CHECK(poulsback_engine_submit(&e, NULL, &unloaded, &none, &publication) == -EINVAL &&
          !poulsback_engine_outcome(&e));
    job_status = status;
    ring_engine_free(&e);
}
/* A frame binds its slot's continuation code and object, and none in an engine that withholds
 * them. POULSBACK_NO_CONTINUATION asks for that unless it is empty or begins with 0, and only a
 * POULSBACK_SELFCHECK build reads it: the release build ignores it. */
static void test_no_continuation(void)
{
    static const char *const value[] = {NULL, "1", "0", ""};
    static const bool asked[] = {false, true, false, false};
    struct poulsback_engine e;
    const int status = job_status;
    for (unsigned i = 0; i < 4u; i++) {
        if (value[i])
            CHECK(!setenv("POULSBACK_NO_CONTINUATION", value[i], 1));
        else
            CHECK(!unsetenv("POULSBACK_NO_CONTINUATION"));
        no_continuation_env = -1;
        CHECK(no_continuation() == (POULSBACK_SELFCHECK && asked[i]));
    }
    CHECK(!unsetenv("POULSBACK_NO_CONTINUATION"));
    no_continuation_env = -1;
    ring_engine(&e);
    job_status = 1;
    for (unsigned withheld = 0; withheld < 2u; withheld++) {
        e.withhold_continuation = withheld;
        bound_cont[0] = bound_cont[1] = NULL;
        CHECK(!frame_open(&e, false) && e.open < SLOTS);
        const struct slot *s = &e.slots[e.open];
        CHECK(withheld
                  ? !bound_cont[0] && !bound_cont[1]
                  : bound_cont[0] == &s->bo[CONT_CODE] && bound_cont[1] == &s->bo[CONT_OBJECT]);
        poulsback_frame_abort(e.writer);
    }
    job_status = status;
    ring_engine_free(&e);
}
static void test_utility_ring(void)
{
    const struct poulsback_frame_bo_ops ops = ring_ops;
    struct poulsback_engine e;
    const int status = job_status,
              final = job_final; /* the modelled job's, kept for the tests after */
    ring_engine(&e);
    /* a QuakeSpasm lava frame in its order, none of whose jobs ends: the world W0, then region
     * part A, a copy and nine mip levels of texture A, region part B, the same for texture B (20
     * utility frames), and the next world W1. No frame waits; W1 opens in the fourth frame slot,
     * not in W0's */
    submit_errno = 0;
    job_status = 0, job_final = 1;
    waits = blocking_waits = 0;
    ring_frame(&e, false);
    for (unsigned part = 0; part < 2; part++) {
        ring_frame(&e, false);
        for (unsigned i = 0; i < 10; i++)
            ring_frame(&e, true);
    }
    CHECK(!waits && e.next == 3 && e.utility_next == 20);
    ring_frame(&e, false);
    CHECK(!waits && !blocking_waits && e.open == 3 && e.next == 0 && e.utility_next == 20);
    /* the utility ring's own length is its bound: a frame of more passes than it has slots
     * still draws, and only its pass after the ring's length waits, for its first pass's job;
     * a frame that needs a fifth frame slot (the next region part A) still draws, and waits
     * once, for W0's job */
    for (unsigned i = 20; i < UTILITY_SLOTS; i++)
        ring_frame(&e, true);
    CHECK(!blocking_waits && e.utility_next == 0);
    job_status = 0;
    ring_frame(&e, true);
    CHECK(blocking_waits == 1 && e.open == SLOTS && e.utility_next == 1);
    job_status = 0;
    ring_frame(&e, false);
    CHECK(blocking_waits == 2 && e.open == 0 && e.next == 1);
    job_status = 1;
    /* a preparation opens a utility frame only while the context draws its pass and only when
     * it fits the utility slot's buffers; an open frame stays in its ring */
    struct poulsback_frame_space space = {.objects = 1, .stream_bytes = 64};
    CHECK(poulsback_engine_prepare(&e, &space, NULL, 0) == -EINVAL && e.open < SLOTS);
    poulsback_frame_abort(e.writer);
    poulsback_engine_utility(&e, true);
    CHECK(poulsback_engine_prepare(&e, &space, NULL, 0) == -EINVAL && e.open >= SLOTS);
    CHECK(!poulsback_frame_room(
        e.writer,
        &(struct poulsback_frame_space){.objects = 1, .stream_bytes = UTILITY_VERTEX_BYTES + 1}));
    CHECK(poulsback_frame_room(e.writer, &(struct poulsback_frame_space){
                                             .objects = 1, .stream_bytes = UTILITY_VERTEX_BYTES}));
    /* a discarded utility frame closes; a discarded frame stays open in its frame slot */
    poulsback_engine_discard(&e);
    CHECK(!poulsback_frame_open(e.writer));
    space.stream_bytes = UTILITY_VERTEX_BYTES + 1u;
    CHECK(poulsback_engine_prepare(&e, &space, NULL, 0) == -EINVAL && e.open < SLOTS);
    poulsback_engine_discard(&e);
    CHECK(poulsback_frame_open(e.writer));
    poulsback_frame_abort(e.writer);
    /* so many draws that their PDS programs pass the utility slot's area, their stream does not */
    static const struct poulsback_frame_gpu_program program = {.id = 77, .instruction_count = 1};
    const struct poulsback_frame_gpu_draw draw = {
        .program = &program, .constant_count = 1, .element_count = 1};
    const struct poulsback_frame_shape shape = {0};
    struct poulsback_frame_prepare items[200];
    for (unsigned i = 0; i < 200; i++)
        items[i] = (struct poulsback_frame_prepare){.shape = &shape, .gpu = &draw};
    space = (struct poulsback_frame_space){.items = items, .item_count = 1, .objects = 1};
    CHECK(poulsback_engine_prepare(&e, &space, NULL, 0) == -EINVAL && e.open >= SLOTS);
    poulsback_frame_abort(e.writer);
    space.item_count = space.objects = 200;
    CHECK(poulsback_engine_prepare(&e, &space, NULL, 0) == -EINVAL && e.open < SLOTS);
    poulsback_frame_abort(e.writer);
    poulsback_engine_utility(&e, false);
    ring_engine_free(&e);
    job_status = status, job_final = final;
    /* the ring is made at the first pass; a refusal (the model refuses every BO) frees what was
     * made, leaves the frame slots to every frame and is not tried again */
    struct poulsback_engine bare = {.fd = 3, .frames = SLOTS};
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &bare.writer));
    syncobjs_made = syncobjs_freed = 0;
    poulsback_engine_utility(&bare, true);
    CHECK(!bare.utility && bare.ring == RING_REFUSED && syncobjs_made == 1 && syncobjs_freed == 1);
    for (unsigned s = SLOTS; s < ALL_SLOTS; s++)
        CHECK(!bare.slots[s].syncobj && !bare.slots[s].bo[PDS].handle);
    poulsback_engine_utility(&bare, true);
    CHECK(!bare.utility && syncobjs_made == 1);
    struct poulsback_frame_space small = {.objects = 1, .stream_bytes = 64};
    CHECK(poulsback_engine_prepare(&bare, &small, NULL, 0) == -EINVAL && bare.open < SLOTS);
    poulsback_frame_writer_destroy(bare.writer);
}

static void test_stream_size(void)
{
    const uint32_t step = POULSBACK_FRAME_STREAM_STEP;
    struct poulsback_engine e;
    ring_engine(&e);
    struct poulsback_frame_bo *bo = &e.slots[0].bo[VERTICES];
    CHECK(bo->size == STREAM_MIN && stream_size(0) == STREAM_MIN &&
          stream_size(step) == STREAM_MIN && stream_size(step + 1) == 3u * step &&
          stream_size(2u * step) == 3u * step &&
          stream_size(POULSBACK_FRAME_VERTEX_BYTES) == POULSBACK_FRAME_VERTEX_BYTES);
    stream_used(&e, 4u * step + 1u);
    CHECK(e.stream_target == 6u * step);
    stream_used(&e, 2u * step);
    for (unsigned i = 1; i < STREAM_QUIET - 1u; i++)
        stream_used(&e, 64);
    CHECK(e.stream_target == 6u * step);
    stream_used(&e, 64);
    CHECK(e.stream_target == 3u * step);

    /* A speculative resize under pressure keeps the previous allocation. */
    unsigned creates = bo_creates;
    uint32_t old = bo->handle;
    create_errno = ENOSPC;
    CHECK(!frame_open(&e, false) && bo_creates == creates + 1u && created_bytes == 3u * step &&
          (created_flags & POULSBACK_BO_NO_WAIT) && bo->handle == old && bo->size == STREAM_MIN);
    poulsback_frame_abort(e.writer);
    CHECK(!frame_open(&e, false) && bo_creates == creates + 1u);
    create_errno = 0;

    /* An oversized first operation can still replace the empty stream. Another
     * exhausted resource cannot grow it, nor may a live address move. */
    struct poulsback_frame_space space = {.objects = 1,
                                          .stream_bytes = STREAM_MIN + 1u,
                                          .anonymous_bos = POULSBACK_SUBMIT_MAX_BOS + 1u};
    uint32_t need;
    CHECK(poulsback_frame_stream_miss(e.writer, &space, bo, &need) == POULSBACK_PREPARE_NO_FIT &&
          !need && bo->handle == old);
    space.anonymous_bos = 0;
    CHECK(!poulsback_frame_room(e.writer, &space));
    CHECK(!poulsback_frame_stream_miss(e.writer, &space, bo, &need) && need == space.stream_bytes &&
          bo->handle != old && bo->size == 3u * step && poulsback_frame_room(e.writer, &space));
    void *cpu;
    uint64_t va;
    uint32_t handle;
    CHECK(!poulsback_frame_stream(e.writer, step, 16, &cpu, &va, &handle) && handle == bo->handle);
    CHECK(poulsback_frame_stream_miss(e.writer, &space, bo, &need) == POULSBACK_PREPARE_NO_FIT &&
          need == 3u * step + 1u && bo->handle == handle && cpu == bo->map);
    poulsback_frame_abort(e.writer);
    ring_engine_free(&e);
}

/* The frame ring grows only when a frame would wait (docs/internals/mesa/frames.md#engine-frames): an engine
 * of one frame slot keeps reusing it while its jobs end, and a frame that wraps onto a running job
 * asks for a new slot without the kernel's wait. The model refuses every BO: a capacity refusal
 * frees the half-made slot, stops the engine's growth and the frame waits for the running job, as
 * a one-slot ring does; another refusal is the caller's. With the process's grown slots at their
 * cap nothing is tried, and every refusal gives its place under the cap back. */
static void test_frame_slots(void)
{
    struct poulsback_engine e;
    const int status = job_status, final = job_final;
    ring_engine(&e);
    for (unsigned s = 1; s < SLOTS; s++) {
        for (unsigned b = 0; b < SLOT_BUFFERS; b++)
            fake_free(NULL, &e.slots[s].bo[b]);
        e.slots[s].syncobj = 0;
    }
    e.frames = 1;
    submit_errno = 0;
    create_errno = 0;
    bo_creates = 0;
    /* jobs that end before the next frame: slot 0 again and again, nothing made */
    job_status = 1;
    for (unsigned i = 0; i < 3; i++) {
        ring_frame(&e, false);
        CHECK(e.open == 0 && e.next == 0 && e.frames == 1);
    }
    CHECK(!bo_creates);
    /* a running job: a utility frame never grows the frame ring */
    job_status = 0, job_final = 1;
    waits = blocking_waits = 0;
    ring_frame(&e, true);
    CHECK(!bo_creates && !blocking_waits && e.frames == 1);
    /* a frame wrapping onto it asks for a slot with NO_WAIT; refused for capacity, the half-made
     * slot is freed and the frame waits for slot 0 */
    syncobjs_made = syncobjs_freed = 0;
    job_status = 0;
    ring_frame(&e, false);
    CHECK(bo_creates == 1 && (created_flags & POULSBACK_BO_NO_WAIT) && syncobjs_made == 1 &&
          syncobjs_freed == 1 && !e.slots[1].syncobj && !e.slots[1].bo[PDS].handle);
    CHECK(blocking_waits == 1 && e.open == 0 && e.next == 0 && e.frames == 1 && e.growth_off &&
          !grown_slots);
    /* growth stays off: the next wrap onto a running job only waits */
    job_status = 0;
    ring_frame(&e, false);
    CHECK(bo_creates == 1 && blocking_waits == 2 && e.frames == 1);
    /* -ENOSPC is capacity too */
    e.growth_off = false;
    create_errno = ENOSPC;
    job_status = 0;
    ring_frame(&e, false);
    CHECK(bo_creates == 2 && blocking_waits == 3 && e.frames == 1 && syncobjs_freed == 2 &&
          e.growth_off && !grown_slots);
    /* the process at its cap: no probe and no try, the frame waits */
    e.growth_off = false;
    grown_slots = GROWN_SLOTS_MAX;
    job_status = 0;
    waits = 0;
    ring_frame(&e, false);
    CHECK(bo_creates == 2 && waits == 2 && blocking_waits == 4 && !e.growth_off &&
          grown_slots == GROWN_SLOTS_MAX);
    grown_slots = 0;
    /* a refusal that is not capacity goes to the caller, before any wait (a look
     * alone says slot 0 runs) */
    create_errno = EINVAL;
    job_status = 0;
    waits = 0;
    CHECK(frame_open(&e, false) == -EINVAL && e.frames == 1 && syncobjs_freed == 3 && waits == 1 &&
          blocking_waits == 4 && !poulsback_frame_open(e.writer) && !e.growth_off && !grown_slots);
    create_errno = 0;
    e.slots[0].used = OWNER_IDLE;
    poulsback_fence_reference(&e.slots[0].completion, NULL);
    ring_engine_free(&e);
    job_status = status, job_final = final;
}

/* Submission through both rings: jobs go out in the order their frames end, each
 * from its own slot; a utility job refused for capacity goes out once more from the same slot,
 * which advances the ring once; a job that may be published keeps its slot (unknown owner) and
 * does not advance the ring. */
static void test_utility_submits(void)
{
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct poulsback_engine_buffer target = {0};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication;
    struct poulsback_engine e;
    const int status = job_status;
    ring_engine(&e);
    job_status = 1;
    submit_errno = 0;
    ring_frame(&e, false);
    ring_frame(&e, true);
    ring_frame(&e, false);
    CHECK(submitted[(submits - 2u) % 4u] == e.slots[0].syncobj &&
          submitted[(submits - 1u) % 4u] == e.slots[SLOTS].syncobj &&
          submitted[submits % 4u] == e.slots[1].syncobj);
    CHECK(e.next == 2 && e.utility_next == 1);
    /* capacity: kept, then resubmitted from the same slot */
    CHECK(!frame_open(&e, true) && e.open == SLOTS + 1u);
    submit_errno = ENOSPC;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit_job(&e, &e.slots[e.open], &job, false, &out, &publication) == -ENOSPC && !out);
    CHECK(poulsback_engine_resubmittable(&e) && e.utility_next == 1);
    submit_errno = 0;
    CHECK(!poulsback_engine_submit(&e, &target, NULL, &out, &publication) && out);
    CHECK(publication == POULSBACK_PUBLICATION_CONFIRMED && !poulsback_engine_resubmittable(&e) &&
          !e.unknown && !unknown_owner(&e));
    CHECK(submitted[submits % 4u] == e.slots[SLOTS + 1u].syncobj && e.utility_next == 2 &&
          e.next == 2);
    poulsback_fence_reference(&out, NULL);
    poulsback_frame_abort(e.writer);
    /* a job that may have been published: its slot's owner is unknown, the ring stays */
    CHECK(!frame_open(&e, true) && e.open == SLOTS + 2u);
    submit_errno = EFAULT;
    publication = POULSBACK_PUBLICATION_NOT;
    CHECK(submit_job(&e, &e.slots[e.open], &job, false, &out, &publication) == -EFAULT);
    CHECK(publication == POULSBACK_PUBLICATION_MAY && e.utility_next == 2 &&
          e.slots[SLOTS + 2u].used == OWNER_UNKNOWN && e.unknown == 1 && unknown_owner(&e));
    struct poulsback_frame_space small = {.objects = 1, .stream_bytes = 64};
    poulsback_frame_abort(e.writer);
    CHECK(poulsback_engine_prepare(&e, &small, NULL, 0) == -EIO);
    submit_errno = 0;
    e.slots[SLOTS + 2u].used = OWNER_IDLE;
    e.unknown = 0;
    ring_engine_free(&e);
    job_status = status;
}

/* A wide window's outside clear: one 2D job of up to POULSBACK_ENGINE_FILLS solid fills of the
 * destination alone (one BO, one surface, no source read); a copy keeps its one GXcopy op over
 * two images; more fills than the job carries, and any copy without a 2D core, are refused before
 * the kernel. */
static void test_copy_fills(void)
{
    struct poulsback_engine e = {.fd = 3, .has_2d = true, .context = 5, .copy_syncobj = 9};
    const struct poulsback_engine_image
        dst = {.handle = 11, .stride = 11776, .width = 2944, .height = 1080, .format = 1},
        src = {.handle = 12, .stride = 8192, .width = 2048, .height = 1080, .format = 1};
    struct poulsback_engine_copy fills = {.fills = 2, .pixel = 0xff102030u};
    fills.fill[0] = (struct poulsback_2d_rect){2048, 0, 896, 1080};
    fills.fill[1] = (struct poulsback_2d_rect){0, 0, 100, 50};
    struct pipe_fence_handle *completion = NULL;
    enum poulsback_publication publication;
    submit_errno = EINVAL; /* refused at the kernel: the job is seen, nothing published */
    memset(&last_2d, 0, sizeof(last_2d));
    CHECK(copy_owned(&e, &dst, &src, &fills, &completion, &publication) == -EINVAL &&
          publication == POULSBACK_PUBLICATION_NOT);
    CHECK(last_2d.op_count == 2 && last_2d.bo_count == 1 && last_2d.surface_count == 1 &&
          last_2d.context == 5 && last_2d.out_syncobj == 9);
    for (unsigned i = 0; i < 2; i++)
        CHECK(last_2d_ops[i].kind == POULSBACK_2D_FILL && last_2d_ops[i].rop == 3 &&
              last_2d_ops[i].pixel == 0xff102030u && !last_2d_ops[i].dst &&
              !memcmp(&last_2d_ops[i].rect, &fills.fill[i], sizeof(fills.fill[i])));
    const struct poulsback_engine_copy copy = {.x = 2048, .src_x = 0, .width = 896, .height = 1080};
    memset(&last_2d, 0, sizeof(last_2d));
    CHECK(copy_owned(&e, &dst, &src, &copy, &completion, &publication) == -EINVAL);
    CHECK(last_2d.op_count == 1 && last_2d.bo_count == 2 && last_2d.surface_count == 2 &&
          last_2d_ops[0].kind == POULSBACK_2D_COPY && last_2d_ops[0].src == 1 &&
          last_2d_ops[0].rect.x == 2048 && last_2d_ops[0].rect.width == 896);
    fills.fills = POULSBACK_ENGINE_FILLS + 1;
    memset(&last_2d, 0, sizeof(last_2d));
    CHECK(copy_owned(&e, &dst, &src, &fills, &completion, &publication) == -EINVAL &&
          !last_2d.op_count);
    e.has_2d = false;
    CHECK(copy_owned(&e, &dst, &src, &copy, &completion, &publication) == -EOPNOTSUPP &&
          publication == POULSBACK_PUBLICATION_NOT && !last_2d.op_count);
    submit_errno = 0;
    completions_dropped(&e);
}

/* A lost context's destroy counts no loss: two jobs failed at a recovery, the context read the
 * newer one (counted, as retire_jobs does), a client then created its replacement, and the
 * destroy's idle meets the older failed slot first. The replacement reports nothing. */
static void test_destroy_counts_no_loss(void)
{
    const int status = job_status, final = job_final;
    for (unsigned way = 0; way < 2; way++) {
        struct poulsback_engine e;
        struct poulsback_lost_view replacement, before = {0};
        ring_engine(&e);
        in_flight(&e.slots[0].used, &e.slots[0].completion);
        in_flight(&e.slots[1].used, &e.slots[1].completion);
        job_status = 0, job_final = -EIO;
        CHECK(slot_wait(&e.slots[1], true) == -EIO);
        poulsback_lost_view_init(&replacement);
        CHECK(poulsback_engine_idle(&e) == -EIO);
        CHECK(poulsback_lost_status(&replacement) == PIPE_NO_RESET);
        CHECK(poulsback_lost_status(&before) == PIPE_UNKNOWN_CONTEXT_RESET);
        /* the frame writer's own wait and that between the parts of a long draw (a context still
         * running) count */
        CHECK((way ? poulsback_engine_frames_idle(&e) : writer_idle(&e)) == -EIO &&
              poulsback_lost_status(&replacement) == PIPE_UNKNOWN_CONTEXT_RESET);
        for (unsigned k = 0; k < 2; k++) {
            poulsback_fence_reference(&e.slots[k].completion, NULL);
            e.slots[k].used = OWNER_IDLE;
        }
        ring_engine_free(&e);
    }
    job_status = status, job_final = final;
}

/* An engine whose kernel counts its jobs, and one job of it as the frame slot S sends it. */
static struct poulsback_engine counted_engine(void)
{
    struct poulsback_engine e = {.fd = 3,
                                 .context = 5,
                                 .has_2d = true,
                                 .copy_syncobj = 9,
                                 .jobs = {.drm = 3, .context = 5, .counted = true}};
    for (unsigned s = 0; s < SLOTS; s++)
        e.slots[s].syncobj = 20u + s;
    answer = (struct poulsback_context_status){0};
    asks = waits = blocking_waits = exports = syncobjs_made = syncobjs_freed = 0;
    submit_errno = 0;
    return e;
}
static struct pipe_fence_handle *counted_job(struct poulsback_engine *e, unsigned s)
{
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct pipe_fence_handle *out = NULL;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    CHECK(!submit(e, &e->slots[s], &job, &out, &publication) && out &&
          publication == POULSBACK_PUBLICATION_CONFIRMED);
    return out;
}
static int looked(struct pipe_fence_handle *f)
{
    int status = 77;
    CHECK(!poulsback_fence_completion(f, &status));
    return status;
}
#define ASKED(a, w, x) (asks == (a) && waits == (w) && exports == (x))

/* A job's result by the context's numbers (docs/internals/mesa/frames.md#a-jobs-result): one question
 * a look, one for all jobs of a reap, none once it is known, and no sync-file. */
static void test_job_numbers(void)
{
    struct poulsback_engine e = counted_engine();
    struct pipe_fence_handle *f[3];
    bool asked = false;
    int status;
    job_status = 0;
    for (unsigned i = 0; i < 3; i++)
        f[i] = counted_job(&e, i);
    CHECK(ASKED(0, 0, 0) && !looked(f[0]) && !looked(f[0]) && ASKED(2, 0, 0));
    /* two of three have ended */
    answer.done_3d = 2;
    for (unsigned i = 0; i < 3; i++)
        CHECK(!poulsback_fence_completion_of(f[i], &asked, &status) && status == (i < 2));
    CHECK(ASKED(3, 0, 0) && looked(f[0]) == 1 && looked(f[1]) == 1 && ASKED(3, 0, 0));
    /* the numbers of the last answer serve a job that no one has looked at since */
    struct pipe_fence_handle *copy = NULL;
    enum poulsback_publication publication;
    const struct poulsback_engine_image dst = {
        .handle = 11, .stride = 4096, .width = 64, .height = 64, .format = 1};
    const struct poulsback_engine_copy fill = {.fills = 1, .fill = {{0, 0, 8, 8}}};
    CHECK(!copy_owned(&e, &dst, &dst, &fill, &copy, &publication) && copy);
    /* the copies have numbers of their own: the third 3D job's says nothing of the first copy */
    answer.done_3d = 3;
    CHECK(!looked(copy) && ASKED(4, 0, 0) && looked(f[2]) == 1 && ASKED(4, 0, 0));
    answer.done_2d = 1;
    CHECK(looked(copy) == 1 && ASKED(5, 0, 0));
    /* a slot's wait: the question, one wait, the question again */
    poulsback_fence_reference(&f[0], NULL);
    f[0] = counted_job(&e, 0);
    CHECK(submitted[submits % 4u] == 20 && !syncobjs_made);
    job_final = 1;
    wait_ends = 1;
    CHECK(!slot_wait(&e.slots[0], true) && ASKED(7, 1, 0) && blocking_waits == 1 &&
          e.slots[0].used == OWNER_IDLE && looked(f[0]) == 1);
    wait_ends = 0;
    /* past 2^32 */
    e.jobs.queued[0] = e.jobs.done[0] = UINT32_MAX - 1u;
    answer.done_3d = UINT32_MAX - 1u;
    poulsback_fence_reference(&f[1], NULL), poulsback_fence_reference(&f[2], NULL);
    f[1] = counted_job(&e, 1), f[2] = counted_job(&e, 2);
    struct pipe_fence_handle *over = counted_job(&e, 0);
    CHECK(!looked(f[1]) && !looked(over));
    answer.done_3d = UINT64_C(1) << 32;
    CHECK(looked(f[1]) == 1 && looked(f[2]) == 1 && !looked(over));
    answer.done_3d++;
    CHECK(looked(over) == 1 && !exports && waits == 1);
    for (unsigned i = 0; i < 3; i++)
        poulsback_fence_reference(&f[i], NULL);
    poulsback_fence_reference(&over, NULL);
    poulsback_fence_reference(&copy, NULL);
    completions_dropped(&e);
    CHECK(!syncobjs_made && !syncobjs_freed);
}

/* The exact way, each job's own fence: after the context's first error, a refused question or an
 * unclear SUBMIT, for good; and once for a job whose wait returned before its number came. */
static void test_job_exact(void)
{
    const int status = job_status, final = job_final;
    for (unsigned way = 0; way < 3; way++) {
        struct poulsback_engine e = counted_engine();
        struct pipe_fence_handle *a = counted_job(&e, 0), *b = counted_job(&e, 1);
        /* the second has failed while the first runs: the numbers stay at 0, the error shows */
        answer.error = way == 0 ? -EIO : 0;
        answer_errno = way == 1 ? EINVAL : 0;
        if (way == 2) {
            struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
            struct pipe_fence_handle *none = NULL;
            enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
            submit_errno = EFAULT;
            CHECK(submit(&e, &e.slots[2], &job, &none, &publication) == -EFAULT && !none);
            submit_errno = 0;
        }
        job_status = 0;
        CHECK(!looked(a) && ASKED(way < 2, 1, 0) && !e.jobs.counted);
        job_status = -EIO;
        CHECK(looked(b) == -EIO && ASKED(way < 2, 2, 1) && looked(b) == -EIO && exports == 1);
        job_status = 1;
        CHECK(looked(a) == 1 && ASKED(way < 2, 3, 2));
        answer_errno = 0;
        poulsback_fence_reference(&a, NULL);
        poulsback_fence_reference(&b, NULL);
        completions_dropped(&e);
    }
    /* the wait returned and the number has not come: the job's own fence tells, once, and the
     * context goes on by its numbers; a failure is seen the same way */
    for (unsigned failed = 0; failed < 2; failed++) {
        struct poulsback_engine e = counted_engine();
        struct pipe_fence_handle *a = counted_job(&e, 0);
        job_status = 0, job_final = failed ? -EIO : 1;
        CHECK(slot_wait(&e.slots[0], true) == (failed ? -EIO : 0) && ASKED(2, 1, 1) &&
              blocking_waits == 1 && e.jobs.counted);
        CHECK(looked(a) == job_final && ASKED(2, 1, 1));
        poulsback_fence_reference(&a, NULL);
        completions_dropped(&e);
    }
    CHECK(lost_now());
    /* a slot whose syncobj holds an older good job, and an unclear SUBMIT: no success is read */
    struct poulsback_engine e = counted_engine();
    struct pipe_fence_handle *a = counted_job(&e, 0), *none = NULL;
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    int value = 77;
    answer.done_3d = 1;
    CHECK(looked(a) == 1);
    submit_errno = EFAULT, job_status = 1;
    CHECK(submit(&e, &e.slots[0], &job, &none, &publication) == -EFAULT && !none &&
          publication == POULSBACK_PUBLICATION_MAY && e.slots[0].used == OWNER_UNKNOWN);
    submit_errno = 0;
    CHECK(poulsback_fence_completion(e.slots[0].completion, &value) < 0 && value == 77 &&
          slot_wait(&e.slots[0], true) == -EIO && !waits && !exports);
    poulsback_fence_reference(&a, NULL);
    completions_dropped(&e);
    /* the process at its limit of descriptors: the export runs again in the kept one's place, which
     * is taken again; without it the job's result stays unknown for that look alone */
    e = counted_engine();
    e.jobs.counted = false;
    poulsback_fence_reserve_fd();
    for (unsigned i = 0; i < 2; i++) {
        a = counted_job(&e, i);
        export_failures = 1;
        CHECK(looked(a) == 1 && !export_failures);
        poulsback_fence_reference(&a, NULL);
    }
    a = counted_job(&e, 2);
    export_failures = 2;
    CHECK(poulsback_fence_completion(a, &value) == -EMFILE && value == 77 && !export_failures);
    CHECK(looked(a) == 1 && !e.unknown);
    poulsback_fence_reference(&a, NULL);
    completions_dropped(&e);
    job_status = status, job_final = final;
}

/* The next job of a slot whose last is not known to have succeeded gets a syncobj of its own. The old
 * fence keeps the old one, asks no context (its handle may be another's by then) and destroys it with
 * its last reference. Without a new syncobj nothing is sent and the owner stays as it was. */
static void test_job_keeps_syncobj(void)
{
    const int status = job_status;
    struct poulsback_engine e = counted_engine();
    struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
    struct pipe_fence_handle *none = NULL, *old = counted_job(&e, 0);
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    const unsigned sent = submits;
    job_status = 0;
    syncobj_errno = ENOMEM;
    CHECK(submit(&e, &e.slots[0], &job, &none, &publication) == -ENOMEM && !none &&
          publication == POULSBACK_PUBLICATION_NOT && submits == sent &&
          e.slots[0].used == OWNER_IN_FLIGHT && e.slots[0].completion == old &&
          e.slots[0].syncobj == 20);
    syncobj_errno = 0;
    struct pipe_fence_handle *next = counted_job(&e, 0);
    CHECK(syncobjs_made == 1 && e.slots[0].syncobj == 1 && submitted[submits % 4u] == 1 &&
          !syncobjs_freed);
    /* the engine goes; the numbers of whoever has its handle now say nothing to the old fence */
    answer.done_3d = 2;
    CHECK(looked(next) == 1);
    poulsback_fence_reference(&next, NULL);
    completions_dropped(&e);
    memset(&e, 0xa5, sizeof(e));
    CHECK(!syncobjs_freed);
    const unsigned before = asks;
    CHECK(!looked(old));
    job_status = -EIO;
    CHECK(looked(old) == -EIO && asks == before);
    poulsback_fence_reference(&old, NULL);
    CHECK(syncobjs_freed == 1 && freed_syncobj == 20);
    /* a refused SUBMIT after the change leaves the slot with the new syncobj and its last job */
    e = counted_engine();
    old = counted_job(&e, 0);
    job_status = 0;
    submit_errno = ENOSPC;
    for (unsigned i = 0; i < 3; i++) /* again and again: one new syncobj, none lost */
        CHECK(submit(&e, &e.slots[0], &job, &none, &publication) == -ENOSPC && !none &&
              e.slots[0].completion == old && e.slots[0].syncobj == 1 && syncobjs_made == 1 &&
              !syncobjs_freed);
    submit_errno = 0;
    job_status = 1;
    CHECK(!slot_wait(&e.slots[0], true));
    next = counted_job(&e, 0);
    CHECK(submitted[submits % 4u] == 1 && syncobjs_made == 1 && !syncobjs_freed);
    poulsback_fence_reference(&old, NULL);
    CHECK(syncobjs_freed == 1 && freed_syncobj == 20);
    poulsback_fence_reference(&next, NULL);
    completions_dropped(&e);
    job_status = status;
}

int main(void)
{
    struct pipe_fence_handle *completion;
    enum ownership used;

    /* A long healthy job: a look, then one wait without a deadline; it
     * succeeds and the owner is idle. */
    in_flight(&used, &completion);
    job_status = 0, job_final = 1;
    CHECK(owner_wait(&used, &completion, true) == 0);
    CHECK(used == OWNER_IDLE && !completion && waits == 2 && blocking_waits == 1);
    CHECK(!lost_now());

    /* A finished job: no blocking wait. */
    in_flight(&used, &completion);
    waits = blocking_waits = 0;
    CHECK(owner_wait(&used, &completion, true) == 0);
    CHECK(used == OWNER_IDLE && !completion && !blocking_waits);

    /* A job the kernel completes with -EIO (fault or job timeout): the owner
     * stays (HOLD) and the loss is marked. */
    in_flight(&used, &completion);
    job_status = 0, job_final = -EIO;
    CHECK(owner_wait(&used, &completion, true) == -EIO);
    CHECK(used == OWNER_IN_FLIGHT && completion && lost_now());
    poulsback_fence_reference(&completion, NULL);

    /* An owner of unknown publication is never waited for. */
    used = OWNER_UNKNOWN;
    waits = 0;
    CHECK(owner_wait(&used, &completion, true) == -EIO && !waits);

    /* The kernel refuses a job before it arms it: nothing is published and
     * the owner in flight keeps its completion, the loss (-EIO) included. Only
     * DRM's copy-out (-EFAULT) and an errno outside the contract (EPERM,
     * ENOTTY) may follow a push. */
    static const int refusals[] = {ENOSPC, ENOMEM, EINTR,  EAGAIN, EINVAL, ENOENT, EOPNOTSUPP,
                                   ENODEV, EBUSY,  EFAULT, EIO,    EPERM,  ENOTTY};
    for (unsigned i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
        struct pipe_fence_handle *out = NULL, *before, *prepared = NULL;
        enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
        bool rejected = true;
        struct poulsback_engine e = {.fd = 3, .jobs = {.drm = 3, .context = 5, .counted = true}};
        uint32_t syncobj = 7, sent;
        answer = (struct poulsback_context_status){0};
        const bool may = refusals[i] == EFAULT || refusals[i] == EPERM || refusals[i] == ENOTTY;
        in_flight(&used, &completion);
        before = completion;
        submit_errno = refusals[i];
        CHECK(publish_current(&e, true, &syncobj, NULL, &sent, &completion, &used, &out,
                              &publication, &rejected, &prepared) == -refusals[i] &&
              !out);
        /* the count follows the owner: one unknown after a possible publication */
        CHECK(e.unknown == may && e.jobs.counted == !may && !e.jobs.queued[1]);
        CHECK(publication == (may ? POULSBACK_PUBLICATION_MAY : POULSBACK_PUBLICATION_NOT));
        /* only the kernel's EINVAL and ENOENT are a rejected request (a client error) */
        CHECK(rejected == (refusals[i] == EINVAL || refusals[i] == ENOENT));
        CHECK(used == (may ? OWNER_UNKNOWN : OWNER_IN_FLIGHT) && (completion == before) == !may);
        poulsback_fence_reference(&completion, NULL);
        poulsback_fence_reference(&prepared, NULL);
    }

    /* A guard's -EINVAL is no rejection: a rejected submit's answer does not outlive
     * the next call. */
    {
        struct poulsback_engine stale = {.rejected = true};
        struct pipe_fence_handle *none = NULL;
        enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
        CHECK(poulsback_engine_submit(&stale, NULL, NULL, &none, &publication) == -EINVAL);
        CHECK(!poulsback_engine_rejected(&stale));
    }

    /* A frame BO allocation first asks the kernel for no wait; the retry after the context's reclaim
     * does not, once. */
    {
        struct poulsback_engine retrying = {0};
        CHECK(retried_flags(&retrying) == POULSBACK_BO_NO_WAIT);
        /* one retried operation allocates several BOs (the sequence, the arena, the FS BOs, the
         * scratch depth): all of them go without NO_WAIT, until the retry returns */
        poulsback_engine_wait_next(&retrying);
        for (unsigned i = 0; i < 4; i++)
            CHECK(retried_flags(&retrying) == 0);
        poulsback_engine_wait_done(&retrying);
        CHECK(retried_flags(&retrying) == POULSBACK_BO_NO_WAIT);
    }

    /* A SUBMIT refused for capacity queued nothing: the ended frame's job stays for one resubmission,
     * which goes out as it was (the query BO once, not twice), and the engine moves on only then:
     * the context's retry never resubmits a frame already discarded. */
    {
        struct poulsback_engine r = {.fd = 3, .frames = SLOTS, .query_mask = 1};
        struct poulsback_frame_job job = {.width = 8, .height = 8, .bo_count = 1};
        struct pipe_fence_handle *out = NULL;
        enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
        r.slots[0].syncobj = 7;
        r.query.handle = 9;
        submit_errno = ENOSPC;
        CHECK(submit_job(&r, &r.slots[0], &job, false, &out, &publication) == -ENOSPC && !out);
        CHECK(publication == POULSBACK_PUBLICATION_NOT && poulsback_engine_resubmittable(&r));
        CHECK(submits == 1 && last_bo_count == 2 && r.next == 0 && r.query_mask == 1);
        submit_errno = 0;
        CHECK(!submit_job(&r, &r.slots[r.next], &r.pending, false, &out, &publication) && out);
        CHECK(publication == POULSBACK_PUBLICATION_CONFIRMED &&
              !poulsback_engine_resubmittable(&r));
        CHECK(submits == 2 && last_bo_count == 2 && r.next == 1 && r.query_mask == 0 && !r.unknown);
        poulsback_fence_reference(&out, NULL);
        /* a refusal that is not capacity keeps nothing */
        r.query_mask = 0;
        submit_errno = EINVAL;
        CHECK(submit_job(&r, &r.slots[r.next], &job, false, &out, &publication) == -EINVAL);
        CHECK(!poulsback_engine_resubmittable(&r) && r.next == 1);
        submit_errno = 0;
        completions_dropped(&r);
    }

    test_code_write();
    test_local_areas();
    test_utility_ring();
    test_utility_submits();
    test_copy_fills();
    test_stream_size();
    test_frame_slots();
    test_split_chain();
    test_mask_scratch();
    test_mask_pending();
    test_mask_pending_lost();
    test_copy_job();
    test_mask_retry();
    test_zfree_scratch();
    test_zfree();
    test_region_rule();
    test_submit_ends();
    test_no_continuation();
    test_bo_sizes();
    test_witnesses();
    test_destroy_counts_no_loss();
    test_job_numbers();
    test_job_exact();
    test_job_keeps_syncobj();
    printf("poulsback-engine-wait: %u checks\n", checks);
    return 0;
}
