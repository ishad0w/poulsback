// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_engine.h"
#include "poulsback_fence.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_frame.h"
#include "poulsback_gpu_caps.h"
#include "poulsback_lost.h"
#include "poulsback_refuse.h"
#include "poulsback_selfcheck.h"
#include "sgx_frame_core.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

/* Slots, their two rings and when each buffer is allocated:
 * docs/internals/mesa/frames.md#frame-slots-and-utility-slots. */
#define SLOTS POULSBACK_ENGINE_FRAME_SLOTS
/* Slots [SLOTS, ALL_SLOTS) are the utility ring, for the context's own one-draw passes. */
#define UTILITY_SLOTS 32u
#define ALL_SLOTS (SLOTS + UTILITY_SLOTS)
#define UTILITY_PDS_BYTES (POULSBACK_FRAME_GPU_PDS + 16384u)
#define UTILITY_VERTEX_BYTES 16384u
enum slot_buffer { PDS, VERTICES, LOAD_CODE, LOAD_OBJECT, CONT_CODE, CONT_OBJECT, SLOT_BUFFERS };
static const uint32_t slot_class[SLOT_BUFFERS] = {
    POULSBACK_BO_CLASS_PDS,       POULSBACK_BO_CLASS_GENERAL, POULSBACK_BO_CLASS_CODE,
    POULSBACK_BO_CLASS_PARAMETER, POULSBACK_BO_CLASS_CODE,    POULSBACK_BO_CLASS_PARAMETER};
#define STREAM_MIN (2u * POULSBACK_FRAME_STREAM_STEP)
#define STREAM_QUIET 120u
static const uint64_t slot_bytes[2][SLOT_BUFFERS] = {
    {POULSBACK_FRAME_PDS_BYTES, STREAM_MIN, 4096u, 4096u, 4096u, 4096u},
    {UTILITY_PDS_BYTES, UTILITY_VERTEX_BYTES, 4096u, 4096u, 4096u, 4096u}};
/* The slots of all the process's engines beyond their first, up to 4.52 MiB each: the cap keeps many
 * contexts within the kernel's BO budget. */
#define GROWN_SLOTS_MAX 24u
static unsigned grown_slots;

enum ownership { OWNER_IDLE, OWNER_IN_FLIGHT, OWNER_UNKNOWN };
struct slot {
    struct poulsback_frame_bo bo[SLOT_BUFFERS];
    uint32_t syncobj;
    enum ownership used;
    struct pipe_fence_handle *completion;
    /* the dwords its frame handed out, their programs' names, and the slot's own BO that holds
     * them */
    uint32_t witnesses;
    char witness[POULSBACK_ENGINE_WITNESSES][64];
    bool shared;
    struct poulsback_frame_bo witness_bo;
    /* the BO could not be made for this frame; a witness was given the sink instead */
    bool witness_refused, sunk;
};
/* The dword past the query slots that a witness without a BO stores to; nothing reads it. */
#define WITNESS_SINK (POULSBACK_ENGINE_QUERY_SLOTS * 32u)
struct poulsback_engine {
    int fd;
    uint32_t context;
    struct poulsback_jobs jobs;
    /* each ring's next slot, and the open frame's slot, an index of slots */
    unsigned next, utility_next, open;
    struct slot slots[ALL_SLOTS];
    /* the context draws its own one-draw pass */
    bool utility;
    enum { RING_UNTRIED, RING_MADE, RING_REFUSED } ring;
    /* frame slots made, [0, frames), in job order from next; growth_off after a capacity refusal */
    unsigned frames;
    /* A target shared by the regular ring. Zero starts at STREAM_MIN. */
    uint32_t stream_target, stream_peak;
    unsigned stream_quiet, stream_backoff;
    bool growth_off;
    /* the context's entity runs copies in order, so the last one's fence covers all */
    uint32_t copy_syncobj;
    enum ownership copied;
    /* the owners (slots and copied) that are OWNER_UNKNOWN; only publish_current changes it */
    unsigned unknown;
    struct pipe_fence_handle *copy_completion;
    struct pipe_fence_handle *prepared_frame, *prepared_copy;
    struct poulsback_frame_writer *writer;
    /* the CODE buffers with bytes for the kernel to write (code_write) */
    struct poulsback_code *code;
    struct poulsback_frame_bo depth; /* the scratch: depth-less and Z-free frames, split chains */
    /* A split chain is open: the scratch holds the attachment's depth as F32Z, and its stencil when
     * CHAIN_STENCIL. CHAIN_PITCH and CHAIN_ROWS are the attachment's. */
    bool depth_in_scratch, chain_stencil;
    /* the bytes that a Z-free part last lacked, for the next frame's first operation to make, and
     * those that this optional growth failed for, not asked again */
    uint64_t zfree_need, zfree_failed;
    uint32_t chain_pitch, chain_rows;
    /* The draw-mask scratch: an F32Z depth plane, then a 1-byte stencil plane. MASK_FAILED: the
     * bytes refused in this frame. */
    struct poulsback_frame_bo mask;
    uint64_t mask_failed;
    /* the kernel, not a check of ours, answered the last SUBMIT with EINVAL or ENOENT */
    bool rejected;
    /* enum poulsback_engine_outcome */
    unsigned outcome;
    /* the last job has the scratch in its depth attachment's place */
    bool depth_spared;
    enum sgx_use_core core;
    bool nostore_split, has_2d;
    /* the kernel writes shader code (BO_CODE_WRITE); an older one lets the engine map it */
    bool kernel_writes_code;
    /* the test option POULSBACK_NO_CONTINUATION */
    bool withhold_continuation;
    /* frame BO allocations wait in the kernel (poulsback_engine_wait_next) */
    bool wait_next;
    /* The ended frame's job after a capacity refusal of SUBMIT, kept for a resubmission until the
     * frame is given up (discard, abort or the next frame's start), and its depth's address. */
    struct poulsback_frame_job pending;
    uint64_t pending_depth_va;
    bool pending_valid, pending_split;
    struct poulsback_submit_bo job_bos[POULSBACK_SUBMIT_MAX_BOS]; /* the last published job's */
    uint32_t job_bo_count;
    /* Eight u32 counters a slot, in a write-back BO: the kernel writes them with the CPU. */
    struct poulsback_frame_bo query;
    uint8_t query_mask;
    void (*truncated)(const char *program);
    uint32_t query_slot;
    struct {
        enum poulsback_local_stage stage;
        uint32_t stride;
        uint64_t address;
    } local[POULSBACK_ENGINE_LOCAL_AREAS];
    unsigned local_count;
    /* ENGINE_*: the claim that keeps the owner and a CODE reclaim apart (code_reclaim) */
    int busy;
    struct poulsback_engine *registry_next; /* the process's engines (registry) */
};

static void code_free(struct poulsback_code *c)
{
    for (struct poulsback_code **p = c->list; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    free(c);
}
int poulsback_bo_close(int fd, uint32_t handle)
{
    struct drm_gem_close close_request = {.handle = handle};
    return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close_request) ? POULSBACK_REFUSED(-errno) : 0;
}
static void bo_free(int fd, struct poulsback_frame_bo *bo)
{
    if (bo->code)
        code_free(bo->code);
    else if (bo->map && munmap(bo->map, (size_t)bo->size))
        (void)POULSBACK_REFUSED(-errno);
    if (bo->handle)
        (void)poulsback_bo_close(fd, bo->handle);
    memset(bo, 0, sizeof(*bo));
}

/* poulsback_bo_create, or with LIST a CODE BO that the kernel writes: not mapped, out->map is memory
 * of the process (struct poulsback_code) whose changes are noted on *LIST. */
static int bo_create(int fd, uint32_t bo_class, uint32_t flags, uint64_t bytes, int prot,
                     struct poulsback_code **list, struct poulsback_frame_bo *out)
{
    struct poulsback_bo_create c = {
        .abi = POULSBACK_BO_ABI, .flags = flags, .bo_class = bo_class, .size = bytes};
    struct poulsback_code *code = NULL;
    void *map = NULL;
    int ret;
    if (drmIoctl(fd, DRM_IOCTL_PB_BO_CREATE, &c))
        return poulsback_lost_note(-errno);
    ret = c.size < bytes || c.size > SIZE_MAX ? -EPROTO : 0;
    if (!ret && list) {
        /* zeroed, as the kernel hands the buffer out; pages nobody writes take no memory */
        code = calloc(1, sizeof(*code) + (size_t)c.size);
        if (code)
            code->list = list, code->handle = c.handle, code->map = map = (uint8_t *)(code + 1);
        else
            ret = -ENOMEM;
    } else if (!ret && prot != PROT_NONE) {
        map = mmap(NULL, (size_t)c.size, prot, MAP_SHARED, fd, (off_t)c.mmap_offset);
        if (map == MAP_FAILED)
            ret = -errno;
    }
    if (ret) {
        (void)poulsback_bo_close(fd, c.handle);
        return ret;
    }
    *out = (struct poulsback_frame_bo){c.handle, c.gpu_va, c.size, map, code};
    return 0;
}
int poulsback_bo_create(int fd, uint32_t bo_class, uint32_t flags, uint64_t bytes, int prot,
                        struct poulsback_frame_bo *out)
{
    return bo_create(fd, bo_class, flags, bytes, prot, NULL, out);
}

/* A code BO takes the power of two that the kernel aligns its address to, so it fills that block;
 * the others take at least a page. A code size above 2^63 is not doubled, since it would wrap; the
 * kernel refuses it. */
static uint64_t bo_size(uint32_t bo_class, uint64_t bytes)
{
    uint64_t size = 4096;
    if (bo_class != POULSBACK_BO_CLASS_CODE || bytes > UINT64_C(1) << 63)
        size = bytes > size ? bytes : size;
    while (size < bytes)
        size <<= 1;
    return size;
}
static int bo_try(struct poulsback_engine *e, uint32_t bo_class, uint64_t bytes, uint32_t flags,
                  struct poulsback_frame_bo *bo)
{
    const bool listed = bo_class == POULSBACK_BO_CLASS_CODE && e->kernel_writes_code;
    return bo_create(e->fd, bo_class, POULSBACK_BO_CPU_WC | flags, bo_size(bo_class, bytes),
                     PROT_WRITE, listed ? &e->code : NULL, bo);
}
/* bo_try with its refusal counted, and a capacity refusal named once per class: -ENOSPC is either
 * the BO budget or a class's full address range, and only the class tells which. */
static int bo_alloc(struct poulsback_engine *e, uint32_t bo_class, uint64_t bytes, uint32_t flags,
                    struct poulsback_frame_bo *bo)
{
    static uint32_t noted;
    int ret = bo_try(e, bo_class, bytes, flags, bo);
    if ((ret == -ENOSPC || ret == -ENOMEM) && bo_class < 32u &&
        !(__atomic_fetch_or(&noted, 1u << bo_class, __ATOMIC_RELAXED) & (1u << bo_class)))
        fprintf(
            stderr, "poulsback: BO of class %u, %llu bytes asked (%llu in pages), refused (%d)\n",
            bo_class, (unsigned long long)bytes, (unsigned long long)bo_size(bo_class, bytes), ret);
    return ret ? POULSBACK_REFUSED(ret) : 0;
}
/* Without NO_WAIT the kernel waits up to 2 s for job-held storage. The context first reclaims its
 * own, so only its retry waits there, for other files' jobs. */
static uint32_t retried_flags(const struct poulsback_engine *e)
{
    return e->wait_next ? 0u : POULSBACK_BO_NO_WAIT;
}
void poulsback_engine_wait_next(struct poulsback_engine *e)
{
    e->wait_next = true;
}
void poulsback_engine_wait_done(struct poulsback_engine *e)
{
    e->wait_next = false;
}

/* Whether SUBMIT or SUBMIT_2D queued nothing when it returned ERROR
 * (docs/internals/kernel/execution.md, Submission results). EFAULT, from DRM's copy-out, and any
 * errno outside the contract may follow the queueing. */
static bool not_queued(int error)
{
    switch (error) {
    case -ENOSPC:
    case -ENOMEM:
    case -EINTR:
    case -EAGAIN:
    case -EINVAL:
    case -ENOENT:
    case -EOPNOTSUPP:
    case -ENODEV:
    case -EBUSY:
    case -EIO:
        return true;
    default:
        return false;
    }
}

static int syncobj_make(int fd, uint32_t *handle)
{
    struct drm_syncobj_create sync = {0};
    if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sync))
        return POULSBACK_REFUSED(-errno);
    *handle = sync.handle;
    return 0;
}

/* Submits a frame, or with TWOD a copy. JOB's *OUT becomes the owner's *SYNCOBJ, a new one when its
 * last job, not known to have succeeded, keeps the old. An error that is not_queued leaves the owner
 * as it was. Any other leaves it OWNER_UNKNOWN, with a fence that reads no syncobj, as that may still
 * hold an older job's fence; the job is never submitted again. */
static int publish_current(struct poulsback_engine *e, bool twod, uint32_t *syncobj, void *job,
                           uint32_t *out, struct pipe_fence_handle **owner, enum ownership *used,
                           struct pipe_fence_handle **completion,
                           enum poulsback_publication *publication, bool *rejected,
                           struct pipe_fence_handle **prepared)
{
    struct pipe_fence_handle *next = *prepared;
    int status, ret = next ? 0 : poulsback_fence_prepare_native(&next);
    *rejected = false;
    if (ret)
        return ret;
    *prepared = next;
    /* a SUBMIT refused after the change left the owner with its last job and the new syncobj */
    if (*used == OWNER_IN_FLIGHT && !poulsback_fence_keeps_syncobj(*owner) &&
        (poulsback_fence_completion(*owner, &status) || status != 1)) {
        uint32_t fresh;
        ret = syncobj_make(e->fd, &fresh);
        if (ret)
            return ret;
        poulsback_fence_keep_syncobj(*owner);
        *syncobj = fresh;
    }
    *out = *syncobj;
    if (drmIoctl(e->fd, twod ? DRM_IOCTL_PB_SUBMIT_2D : DRM_IOCTL_PB_SUBMIT, job)) {
        ret = poulsback_lost_note(-errno);
        if (not_queued(ret)) {
            *rejected = ret == -EINVAL || ret == -ENOENT;
            return POULSBACK_REFUSED(ret);
        }
    }
    *prepared = NULL;
    poulsback_fence_reference(owner, NULL);
    *owner = next;
    if (ret) {
        __atomic_store_n(&e->jobs.counted, false, __ATOMIC_RELEASE);
        e->unknown += *used != OWNER_UNKNOWN;
        *used = OWNER_UNKNOWN;
        *publication = POULSBACK_PUBLICATION_MAY;
        return POULSBACK_REFUSED(ret);
    }
    poulsback_fence_bind_job(next, &e->jobs, twod, *syncobj);
    *used = OWNER_IN_FLIGHT;
    *publication = POULSBACK_PUBLICATION_CONFIRMED;
    poulsback_fence_reference(completion, next);
    return 0;
}

/* *STATUS is 1 or the job's error. The wait has no deadline: the kernel's job timeout completes a hung
 * job with -EIO, and a long healthy frame, or one behind other clients, is waited for. */
static int owner_status(enum ownership *used, struct pipe_fence_handle **completion, int *status)
{
    if (!*used) {
        *status = 1;
        return 0;
    }
    if (*used == OWNER_UNKNOWN || !*completion)
        return -EIO;
    const int ret = poulsback_fence_wait_job(*completion, status);
    if (!ret && *status == 1) {
        *used = OWNER_IDLE;
        poulsback_fence_reference(completion, NULL);
    }
    return ret;
}
/* COUNT: a job's -EIO is noted as a loss. The context's destroy does not count: it may read the
 * failure of a job the context never waited for, and a context created before that destroy would
 * report the loss. */
static int owner_wait(enum ownership *used, struct pipe_fence_handle **completion, bool count)
{
    int status, ret = owner_status(used, completion, &status);
    return ret           ? ret
           : status == 1 ? 0
           : status >= 0 ? -EBUSY
           : count       ? poulsback_fence_lost(*completion, status)
                         : status;
}

static int slot_wait(struct slot *s, bool count)
{
    return owner_wait(&s->used, &s->completion, count);
}

/* Has the kernel write the changed code of E's buffers, each with one request. A buffer that fails
 * stays listed. A refused instruction is a fault of our compiler or frame programs, never the
 * application's, so its -EINVAL is not `rejected` and stops the context. */
static int code_write(struct poulsback_engine *e)
{
    while (e->code) {
        struct poulsback_code *c = e->code;
        struct poulsback_bo_code_write request = {.abi = POULSBACK_BO_ABI,
                                                  .handle = c->handle,
                                                  .offset = c->from,
                                                  .size = c->to - c->from,
                                                  .data = (uintptr_t)(c->map + c->from)};
        if (drmIoctl(e->fd, DRM_IOCTL_PB_BO_CODE_WRITE, &request)) {
            const int ret = poulsback_lost_note(-errno);
            if (ret == -EINVAL && request.refused_word) {
                uint32_t low, at = (uint32_t)request.refused_offset / 8u;
                const uint64_t id =
                    poulsback_frame_program_at(e->writer, c->handle, request.refused_offset, &at);
                memcpy(&low, c->map + request.refused_offset, sizeof(low));
                fprintf(stderr,
                        "poulsback: the kernel refused shader code: program %llu, instruction %u, "
                        "words 0x%08x 0x%08x\n",
                        (unsigned long long)id, at, low, request.refused_word);
            }
            return POULSBACK_REFUSED(ret);
        }
        POULSBACK_TRACE("code: %u bytes at %u of BO %u\n", c->to - c->from, c->from, c->handle);
        e->code = c->next;
        c->from = c->to = 0;
    }
    return 0;
}
static bool code_reclaim(int fd, const struct poulsback_engine *self);
static int writer_alloc(void *data, uint32_t bo_class, uint64_t bytes,
                        struct poulsback_frame_bo *out)
{
    struct poulsback_engine *e = data;
    int ret = -ENOSPC;
    if (bo_class == POULSBACK_BO_CLASS_CODE) {
        ret = bo_try(e, bo_class, bytes, retried_flags(e), out);
        if (ret == -ENOSPC)
            code_reclaim(e->fd, e);
    }
    return ret ? bo_alloc(e, bo_class, bytes, retried_flags(e), out) : 0;
}
static void writer_free(void *data, struct poulsback_frame_bo *bo)
{
    bo_free(((struct poulsback_engine *)data)->fd, bo);
}
/* S's jobs have ended. */
static void witnesses_read(struct poulsback_engine *e, struct slot *s)
{
    const uint32_t *word = (const uint32_t *)s->witness_bo.map;
    char shared[96];
    for (uint32_t i = 0; i < s->witnesses; i++) {
        if (!e->truncated || !__atomic_load_n(&word[i], __ATOMIC_RELAXED))
            continue;
        if (s->shared && i + 1u == POULSBACK_ENGINE_WITNESSES) {
            snprintf(shared, sizeof(shared), "%s or a later program of the frame", s->witness[i]);
            e->truncated(shared);
        } else {
            e->truncated(s->witness[i]);
        }
    }
    s->witnesses = 0;
    s->shared = false;
}
static void witnesses_done_owned(struct poulsback_engine *e)
{
    const bool open = poulsback_frame_open(e->writer);
    for (unsigned i = 0; i < ALL_SLOTS; i++) {
        struct slot *s = &e->slots[i];
        int status = 1;
        /* the open frame's dwords are not all submitted yet, and a kept frame's jobs list them
         * again */
        if (!s->witnesses || (open && i == e->open) || (e->pending_valid && i == e->open))
            continue;
        if (s->used && (s->used == OWNER_UNKNOWN || !s->completion ||
                        poulsback_fence_completion(s->completion, &status)))
            continue;
        if (status == 1)
            witnesses_read(e, s);
    }
}
static int slots_idle(struct poulsback_engine *e, bool count)
{
    int ret = 0;
    for (unsigned i = 0; !ret && i < ALL_SLOTS; i++)
        ret = slot_wait(&e->slots[i], count);
    return ret;
}
static int writer_idle(void *data)
{
    return slots_idle(data, true);
}

static int idle_owned(struct poulsback_engine *e)
{
    int ret = slots_idle(e, false);
    return ret ? ret : owner_wait(&e->copied, &e->copy_completion, false);
}

static void abort_owned(struct poulsback_engine *e)
{
    e->pending_valid = false;
    e->depth_in_scratch = false;
    poulsback_frame_abort(e->writer);
    e->query_mask = 0;
}

/* TRIAL: a refusal is not counted here. A failure leaves what was made to slot_free. */
static int slot_make(struct poulsback_engine *e, struct slot *s, const uint64_t bytes[SLOT_BUFFERS],
                     uint32_t flags, bool trial)
{
    int ret = syncobj_make(e->fd, &s->syncobj);
    for (unsigned b = 0; !ret && b < SLOT_BUFFERS; b++)
        ret = (trial ? bo_try : bo_alloc)(e, slot_class[b], bytes[b], flags, &s->bo[b]);
    return ret;
}
/* S has no job. */
static void slot_free(int fd, struct slot *s)
{
    struct drm_syncobj_destroy destroy = {.handle = s->syncobj};
    for (unsigned b = 0; b < SLOT_BUFFERS; b++)
        bo_free(fd, &s->bo[b]);
    bo_free(fd, &s->witness_bo);
    if (s->syncobj)
        drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
    s->syncobj = 0;
}

/* The CODE reclaim (docs/internals/mesa/frames.md#shader-code-shared-between-contexts). An owner
 * holds its engine (ENGINE_OWNED) from entering a call until one returns with no frame, kept job or
 * chain open. A reclaim takes only a free engine (ENGINE_TRIMMED) and never waits for one; an owner
 * that enters during the trim spins until it ends. A NULL engine passes through to the call, which
 * refuses it. */
enum { ENGINE_FREE, ENGINE_OWNED, ENGINE_TRIMMED };
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct poulsback_engine *registry;
static unsigned code_reclaims; /* engines trimmed, for the tests */
static void engine_enter(struct poulsback_engine *e)
{
    int expected = ENGINE_FREE;
    if (!e || __atomic_load_n(&e->busy, __ATOMIC_RELAXED) == ENGINE_OWNED)
        return;
    while (!__atomic_compare_exchange_n(&e->busy, &expected, ENGINE_OWNED, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
        expected = ENGINE_FREE;
        sched_yield();
    }
}
static void engine_leave(struct poulsback_engine *e)
{
    if (e && (!e->writer || !poulsback_frame_open(e->writer)) && !e->pending_valid &&
        !e->depth_in_scratch)
        __atomic_store_n(&e->busy, ENGINE_FREE, __ATOMIC_RELEASE);
}
static int engine_left(struct poulsback_engine *e, int ret)
{
    engine_leave(e);
    return ret;
}
/* Whether S has no job left, without a wait. */
static bool slot_done(struct slot *s)
{
    int status;
    if (s->used == OWNER_IDLE)
        return true;
    if (s->used != OWNER_IN_FLIGHT || !s->completion ||
        poulsback_fence_completion(s->completion, &status) || status != 1)
        return false;
    s->used = OWNER_IDLE;
    poulsback_fence_reference(&s->completion, NULL);
    return true;
}
/* Frees the caches of E, which the reclaim has claimed. FALSE, freeing nothing, while a job of its
 * slots runs, since closing a BO waits for its jobs. */
static bool engine_trim(struct poulsback_engine *e)
{
    const unsigned slots = e->ring == RING_MADE ? ALL_SLOTS : e->frames;
    for (unsigned i = 0; i < slots; i++)
        if ((i < e->frames || i >= SLOTS) && !slot_done(&e->slots[i]))
            return false;
    poulsback_frame_writer_trim(e->writer);
    if (e->ring == RING_MADE) {
        for (unsigned i = SLOTS; i < ALL_SLOTS; i++) {
            witnesses_read(e, &e->slots[i]);
            slot_free(e->fd, &e->slots[i]);
        }
        e->ring = RING_UNTRIED;
        e->utility = false;
        e->utility_next = 0;
    }
    return true;
}
/* Trims the other engines of FD that are between frames; whether it trimmed any. */
static bool code_reclaim(int fd, const struct poulsback_engine *self)
{
    bool trimmed = false;
    pthread_mutex_lock(&registry_lock);
    for (struct poulsback_engine *o = registry; o; o = o->registry_next) {
        int expected = ENGINE_FREE;
        if (o == self || o->fd != fd ||
            !__atomic_compare_exchange_n(&o->busy, &expected, ENGINE_TRIMMED, false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        if (engine_trim(o)) {
            __atomic_add_fetch(&code_reclaims, 1u, __ATOMIC_RELAXED);
            trimmed = true;
        }
        __atomic_store_n(&o->busy, ENGINE_FREE, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&registry_lock);
    return trimmed;
}
static void engine_unlink(struct poulsback_engine *e)
{
    pthread_mutex_lock(&registry_lock);
    for (struct poulsback_engine **p = &registry; *p; p = &(*p)->registry_next)
        if (*p == e) {
            *p = e->registry_next;
            break;
        }
    pthread_mutex_unlock(&registry_lock);
}

/* Frames name no continuation (docs/development/diagnostics.md); only a self-check build reads the
 * option. */
static int no_continuation_env = -1;
static bool no_continuation(void)
{
    return POULSBACK_SELFCHECK &&
           poulsback_env_on("POULSBACK_NO_CONTINUATION", &no_continuation_env);
}
/* The BOs a new engine has: the query BO, the writer's and the first frame slot's. A failure leaves
 * what was made to storage_free. */
static int storage_make(struct poulsback_engine *e)
{
    const struct poulsback_frame_bo_ops ops = {e, writer_alloc, writer_free, writer_idle};
    /* the first BO, as its BO_INFO tells how the kernel takes the shader code of the others */
    int ret = poulsback_bo_create(e->fd, POULSBACK_BO_CLASS_GENERAL, retried_flags(e),
                                  WITNESS_SINK + 4u, PROT_READ, &e->query);
    if (ret)
        return ret;
    /* an older kernel leaves features zero */
    struct poulsback_bo_info info = {.abi = POULSBACK_BO_ABI, .handle = e->query.handle};
    if (drmIoctl(e->fd, DRM_IOCTL_PB_BO_INFO, &info))
        return POULSBACK_REFUSED(-errno);
    e->nostore_split = info.features & POULSBACK_BO_FEATURE_NOSTORE_SPLIT;
    e->kernel_writes_code = info.features & POULSBACK_BO_FEATURE_CODE_WRITE;
    e->jobs.counted = info.features & POULSBACK_BO_FEATURE_CONTEXT_STATUS;
    ret = poulsback_frame_writer_create(&ops, e->core, &e->writer);
    return ret ? ret : slot_make(e, &e->slots[0], slot_bytes[0], retried_flags(e), !e->wait_next);
}
static void storage_free(struct poulsback_engine *e)
{
    slot_free(e->fd, &e->slots[0]);
    poulsback_frame_writer_destroy(e->writer);
    e->writer = NULL;
    bo_free(e->fd, &e->query);
}
int poulsback_engine_create(int fd, struct poulsback_engine **out)
{
    return poulsback_engine_create_reclaiming(fd, NULL, NULL, out);
}
int poulsback_engine_create_reclaiming(int fd, void (*reclaim)(void *data), void *data,
                                       struct poulsback_engine **out)
{
    struct poulsback_context_create request = {.abi = POULSBACK_EXEC_ABI};
    struct poulsback_engine *e = calloc(1, sizeof(*e));
    int ret = -ENOMEM;
    if (!e)
        return ret;
    e->fd = e->jobs.drm = fd;
    e->withhold_continuation = no_continuation();
    poulsback_fence_reserve_fd();
    {
        uint32_t caps;
        ret = poulsback_gpu_caps(fd, &e->core, &caps);
        if (ret) {
            ret = POULSBACK_REFUSED(ret);
            goto fail;
        }
        e->has_2d = caps & POULSBACK_GPU_CAP_2D;
    }
    /* As for a frame's BOs, the kernel first refuses without a wait. Refused also after the
     * reclaims, the context's creation fails, rather than its draws later. */
    ret = storage_make(e);
    if (ret == -ENOSPC || ret == -ENOMEM) {
        storage_free(e);
        code_reclaim(fd, NULL);
        if (reclaim)
            reclaim(data);
        poulsback_engine_wait_next(e);
        ret = storage_make(e);
        poulsback_engine_wait_done(e);
    }
    if (ret)
        goto fail;
    e->frames = 1;
    ret = syncobj_make(fd, &e->copy_syncobj);
    if (ret)
        goto fail;
    if (drmIoctl(fd, DRM_IOCTL_PB_CONTEXT_CREATE, &request)) {
        static bool full;
        ret = poulsback_lost_note(-errno);
        /* the kernel's limit of 64 contexts a file is documented, so it is named, not counted as a
         * refusal */
        if (ret != -ENOSPC)
            ret = POULSBACK_REFUSED(ret);
        else if (!__atomic_exchange_n(&full, true, __ATOMIC_RELAXED))
            fprintf(stderr, "poulsback: context not made: the file has the kernel's 64 contexts "
                            "(-ENOSPC)\n");
        goto fail;
    }
    e->context = e->jobs.context = request.handle;
    pthread_mutex_lock(&registry_lock);
    e->registry_next = registry;
    registry = e;
    pthread_mutex_unlock(&registry_lock);
    *out = e;
    return 0;
fail:
    {
        int status;
        (void)poulsback_engine_destroy(e, &status);
    }
    return ret;
}

int poulsback_engine_destroy(struct poulsback_engine *e, int *status)
{
    int ret;
    if (!status)
        return -EINVAL;
    if (!e) {
        *status = 1;
        return 0;
    }
    engine_unlink(e); /* no reclaim trims it from here on */
    /* The buffers are shared across slots, so one job without a successful end keeps them all. */
    for (unsigned i = 0; i < ALL_SLOTS; i++) {
        ret = owner_status(&e->slots[i].used, &e->slots[i].completion, status);
        if (ret || *status != 1)
            return ret;
    }
    ret = owner_status(&e->copied, &e->copy_completion, status);
    if (ret || *status != 1)
        return ret;
    if (e->writer)
        poulsback_frame_writer_destroy(e->writer);
    for (unsigned i = 0; i < ALL_SLOTS; i++) {
        witnesses_read(e, &e->slots[i]);
        slot_free(e->fd, &e->slots[i]);
    }
    if (e->frames > 1)
        __atomic_sub_fetch(&grown_slots, e->frames - 1u, __ATOMIC_RELAXED);
    if (e->copy_syncobj) {
        struct drm_syncobj_destroy destroy = {.handle = e->copy_syncobj};
        drmIoctl(e->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
    }
    bo_free(e->fd, &e->depth);
    bo_free(e->fd, &e->mask);
    bo_free(e->fd, &e->query);
    if (e->context) {
        struct poulsback_context_destroy request = {.abi = POULSBACK_EXEC_ABI,
                                                    .handle = e->context};
        drmIoctl(e->fd, DRM_IOCTL_PB_CONTEXT_DESTROY, &request);
    }
    poulsback_fence_reference(&e->prepared_frame, NULL);
    poulsback_fence_reference(&e->prepared_copy, NULL);
    free(e);
    return 0;
}

static int submit(struct poulsback_engine *e, struct slot *s, struct poulsback_frame_job *j,
                  struct pipe_fence_handle **completion, enum poulsback_publication *publication)
{
    const int written = code_write(e);
    if (written)
        return written;
    /* The slot's own BO, so the write orders this job only after its frame's earlier ones. The
     * writer leaves the place for it and for the query BO (POULSBACK_FRAME_EXTRA_BOS). */
    if (s->witnesses && j->bo_count == POULSBACK_SUBMIT_MAX_BOS)
        return POULSBACK_REFUSED(-EINVAL);
    if (s->witnesses)
        j->bos[j->bo_count++] =
            (struct poulsback_submit_bo){s->witness_bo.handle, POULSBACK_SUBMIT_BO_WRITE};
    /* a sunk witness writes past the query slots */
    const bool query = e->query_mask || s->sunk;
    if (query && j->bo_count == POULSBACK_SUBMIT_MAX_BOS)
        return POULSBACK_REFUSED(-EINVAL);
    if (query)
        j->bos[j->bo_count++] =
            (struct poulsback_submit_bo){e->query.handle, POULSBACK_SUBMIT_BO_WRITE};
    struct poulsback_submit job = {
        .abi = POULSBACK_EXEC_ABI,
        .flags = (j->raster_only ? POULSBACK_SUBMIT_RASTER_ONLY : 0) |
                 (!j->raster_only && !j->ta_samples ? POULSBACK_SUBMIT_TA_NO_TEXTURES : 0),
        .context = e->context,
        .width = j->width,
        .height = j->height,
        .bo_count = j->bo_count,
        .bos = (uintptr_t)j->bos,
        .ta_reg_count = j->ta_count,
        .ta_regs = (uintptr_t)j->ta,
        .raster_reg_count = j->raster_count,
        .raster_regs = (uintptr_t)j->raster,
        .query_bo = e->query_mask ? j->bo_count : 0,
        .query_offset = e->query_mask ? e->query_slot * 32u : 0,
        .query_mask = e->query_mask,
        .continuation = j->continuation,
        .mask_bo = j->mask_bo,
        .mask_stencil = j->mask_stencil};
    if (j->mask_cut)
        job.flags |= POULSBACK_SUBMIT_DRAW_MASK_CUT;
    return publish_current(e, false, &s->syncobj, &job, &job.out_syncobj, &s->completion, &s->used,
                           completion, publication, &e->rejected, &e->prepared_frame);
}

int poulsback_engine_publication_prepare(struct poulsback_engine *e, bool copy)
{
    struct pipe_fence_handle **f = copy ? &e->prepared_copy : &e->prepared_frame;
    return *f ? 0 : poulsback_fence_prepare_native(f);
}

/* Replaces the scratch depth or the mask scratch by a BO of BYTES, once every slot's job has ended.
 * Returns the waits' error, else 0 with the allocation's result in *MADE; a refused allocation
 * leaves the old BO. */
static int depth_bo_replace(struct poulsback_engine *e, struct poulsback_frame_bo *bo,
                            uint64_t bytes, int *made)
{
    struct poulsback_frame_bo next = {0};
    int ret = 0;
    for (unsigned i = 0; !ret && i < ALL_SLOTS; i++)
        ret = slot_wait(&e->slots[i], true);
    if (ret)
        return ret;
    *made = bo_alloc(e, POULSBACK_BO_CLASS_DEPTH, bytes, retried_flags(e), &next);
    if (!*made) {
        bo_free(e->fd, bo);
        *bo = next;
    }
    return 0;
}

/* The mask scratch's planes for a ZLS PITCH in pixels and HEIGHT rows, both padded to 32 as the ZLS
 * stores them: F32Z depth, whose size is the stencil plane's offset, then 1-byte stencil. */
static uint64_t mask_depth_bytes(uint32_t pitch, uint32_t height)
{
    return (uint64_t)((pitch + 31u) & ~31u) * ((height + 31u) & ~31u) * 4u;
}
static uint64_t mask_bytes(uint32_t pitch, uint32_t height)
{
    return mask_depth_bytes(pitch, height) / 4u * 5u;
}
/* Asks for a scratch of BYTES: 0, NONE or the waits' error. */
static int mask_make(struct poulsback_engine *e, uint64_t bytes)
{
    static bool noted;
    int ret = 0;
    if (bytes <= POULSBACK_BO_DEPTH_MAX_BYTES) {
        const int wait = depth_bo_replace(e, &e->mask, bytes, &ret);
        if (wait || !ret)
            return wait;
    }
    e->mask_failed = bytes;
    if (!__atomic_exchange_n(&noted, true, __ATOMIC_RELAXED))
        fprintf(stderr,
                "poulsback: no draw-mask scratch of %llu bytes (%d): a cut job that could split "
                "is refused, and its frame dropped if a reclaim makes no room for it\n",
                (unsigned long long)bytes, ret);
    return POULSBACK_ENGINE_MASK_NONE;
}
static int mask_ready_owned(struct poulsback_engine *e, uint32_t width, uint32_t height)
{
    if (!e)
        return -EINVAL;
    if (sgx_frame_core_of(e->core)->mask_in_depth)
        return 0;
    const uint64_t bytes = mask_bytes(width, height);
    if (e->mask.size >= bytes)
        return 0;
    if (bytes <= e->mask_failed || e->pending_valid)
        return POULSBACK_ENGINE_MASK_NONE;
    return mask_make(e, bytes);
}
/* Names the mask scratch in a cut job when it holds the job's planes and lies in the 256 MiB ZLS
 * window (0xcb0) of its depth, at DEPTH_VA. Otherwise the job has DRAW_MASK_CUT alone, and the
 * kernel refuses it with -ENOSPC if it could split, as a partial render would lose the mask. */
static void mask_job(const struct poulsback_engine *e, struct poulsback_frame_job *job,
                     uint64_t depth_va, bool cut)
{
    job->mask_cut = cut && !job->raster_only;
    job->mask_bo = job->mask_stencil = 0;
    if (!job->mask_cut)
        return;
    const uint32_t pitch = job->zs_pitch;
    const uint64_t depth = mask_depth_bytes(pitch, job->height);
    if (!e->mask.handle || e->mask.size < mask_bytes(pitch, job->height) ||
        (e->mask.gpu_va ^ depth_va) >> 28 ||
        (e->mask.gpu_va + e->mask.size - 1u) >> 28 != depth_va >> 28 ||
        job->bo_count + 2u >= POULSBACK_SUBMIT_MAX_BOS) /* the query's and witnesses' places */
        return;
    job->bos[job->bo_count++] =
        (struct poulsback_submit_bo){e->mask.handle, POULSBACK_SUBMIT_BO_WRITE};
    job->mask_bo = job->bo_count;
    job->mask_stencil = (uint32_t)depth;
}
/* The kept job was refused and may lack the scratch, which is asked for once more: its caller has
 * reclaimed, unless a job failed, whose error the wait here returns. A scratch that the job names
 * stays, as replacing it would close the BO in its list. */
static int mask_pending(struct poulsback_engine *e)
{
    struct poulsback_frame_job *job = &e->pending;
    if (!job->mask_cut || job->mask_bo || sgx_frame_core_of(e->core)->mask_in_depth)
        return 0;
    const uint64_t bytes = mask_bytes(job->zs_pitch, job->height);
    const int made = e->mask.size >= bytes ? 0 : mask_make(e, bytes);
    if (!made)
        mask_job(e, job, e->pending_depth_va, true);
    return made < 0 ? made : 0;
}

/* The scratch depth grows at least twofold within its class's limit, so that a growing frame size
 * replaces it rarely. An OPTIONAL growth that fails is no error. */
static int grow_depth(struct poulsback_engine *e, uint64_t bytes, bool optional)
{
    uint64_t grown = 2 * e->depth.size < POULSBACK_BO_DEPTH_MAX_BYTES
                         ? 2 * e->depth.size
                         : POULSBACK_BO_DEPTH_MAX_BYTES;
    int ret;
    if (e->depth.size >= bytes)
        return 0;
    if (bytes < grown)
        bytes = grown;
    const int wait = depth_bo_replace(e, &e->depth, bytes, &ret);
    if (wait)
        return wait;
    if (ret && optional)
        e->zfree_failed = bytes;
    /* its pages go back before the context reclaims and asks again */
    if (ret && !optional)
        bo_free(e->fd, &e->depth);
    return optional ? 0 : ret;
}
/* Sizes the scratch at a frame's first operation: for its own depth without an attachment, or to
 * the size a Z-free part last lacked. The latter never while a chain holds the scratch. */
static int scratch_depth(struct poulsback_engine *e, const struct poulsback_frame_shape *shape)
{
    if (shape->no_depth)
        return grow_depth(e, poulsback_frame_depth_bytes(shape->width, shape->height), false);
    if (e->depth_in_scratch || poulsback_frame_open(e->writer) || e->zfree_need <= e->depth.size ||
        e->zfree_need <= e->zfree_failed)
        return 0;
    return grow_depth(e, e->zfree_need, true);
}

/* The scratch planes of a split chain have the attachment's size, whatever size its jobs render:
 * the pitch in pixels, in 32-pixel units, and the bytes. */
static uint32_t chain_pitch(uint32_t width, uint32_t depth_stride)
{
    return ((depth_stride ? depth_stride / 4u : width) + 31u) & ~31u;
}
static uint64_t chain_bytes(uint32_t width, uint32_t height, uint32_t depth_stride, bool stencil)
{
    return poulsback_frame_scratch_bytes(chain_pitch(width, depth_stride), height, stencil);
}

static int chain_ready(struct poulsback_engine *e, uint32_t width, uint32_t height,
                       uint32_t depth_stride, bool stencil)
{
    const uint32_t pitch = chain_pitch(width, depth_stride);
    const uint64_t bytes = chain_bytes(width, height, depth_stride, stencil);
    int ret;
    if (bytes > POULSBACK_BO_DEPTH_MAX_BYTES)
        return -E2BIG;
    if (e->depth_in_scratch) /* it can neither grow nor change form */
        return stencil == e->chain_stencil && pitch == e->chain_pitch && height == e->chain_rows &&
                       e->depth.size >= bytes
                   ? 0
                   : -EINVAL;
    ret = grow_depth(e, bytes, false);
    if (!ret)
        e->chain_stencil = stencil, e->chain_pitch = pitch, e->chain_rows = height;
    return ret;
}

static int split_ready_owned(struct poulsback_engine *e, uint32_t width, uint32_t height,
                             uint32_t depth_stride, bool stencil)
{
    uint32_t frame_width, frame_height;
    uint64_t depth_bytes;
    if (poulsback_frame_extent(e->writer, &frame_width, &frame_height, &depth_bytes) || !width ||
        !height)
        return -EINVAL;
    return chain_ready(e, width, height, depth_stride, stencil);
}

/* The context asks for a split of any frame it divides; one without an attachment has no depth to
 * keep. */
static bool chain_split(bool has_depth, bool split)
{
    return has_depth && split;
}

/* Such a frame uses the scratch as its depth. */
static bool chain_forbidden(const struct poulsback_engine *e, bool has_depth)
{
    return !has_depth && e->depth_in_scratch;
}

/* NULL for a job outside a chain. A part that is not the last stores the depth in the scratch, and
 * the part after it loads it from there. */
static const struct poulsback_frame_depth_chain *
job_chain(const struct poulsback_engine *e, bool split, struct poulsback_frame_depth_chain *out)
{
    if (!split && !e->depth_in_scratch)
        return NULL;
    *out = (struct poulsback_frame_depth_chain){.scratch_handle = e->depth.handle,
                                                .scratch_size = e->depth.size,
                                                .pitch = e->chain_pitch,
                                                .rows = e->chain_rows,
                                                .stencil = e->chain_stencil,
                                                .load_scratch = e->depth_in_scratch,
                                                .store_scratch = split};
    return out;
}

/* Without a wait. An unknown owner is not running: the slot's own wait answers it. */
static bool slot_running(const struct slot *s)
{
    int status;
    return s->used == OWNER_IN_FLIGHT && s->completion &&
           !poulsback_fence_completion(s->completion, &status) && !status;
}

/* Makes a frame slot when the ring wraps onto slot 0 while its job runs
 * (docs/internals/mesa/frames.md#frame-slot-growth). At the cap or without room the frame waits for
 * slot 0 instead; any other failure is returned. */
static int frame_slot_ready(struct poulsback_engine *e)
{
    static bool capped, refused;
    if (e->next || e->frames >= SLOTS || e->growth_off ||
        __atomic_load_n(&grown_slots, __ATOMIC_RELAXED) >= GROWN_SLOTS_MAX ||
        !slot_running(&e->slots[0]))
        return 0;
    if (__atomic_add_fetch(&grown_slots, 1u, __ATOMIC_RELAXED) > GROWN_SLOTS_MAX) {
        __atomic_sub_fetch(&grown_slots, 1u, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&capped, true, __ATOMIC_RELAXED))
            fprintf(stderr,
                    "poulsback: frame slot %u not made: the process has %u grown slots, "
                    "the frame waits\n",
                    e->frames, GROWN_SLOTS_MAX);
        return 0;
    }
    struct slot *s = &e->slots[e->frames];
    int ret = slot_make(e, s, slot_bytes[0], POULSBACK_BO_NO_WAIT, true);
    if (!ret) {
        e->next = e->frames++;
        return 0;
    }
    __atomic_sub_fetch(&grown_slots, 1u, __ATOMIC_RELAXED);
    slot_free(e->fd, s);
    if (ret != -ENOSPC && ret != -ENOMEM)
        return POULSBACK_REFUSED(ret);
    e->growth_off = true;
    if (!__atomic_exchange_n(&refused, true, __ATOMIC_RELAXED))
        fprintf(stderr, "poulsback: frame slot %u not made (%d): no room, the context keeps %u\n",
                e->frames, ret, e->frames);
    return 0;
}

/* Round up and leave one step free. Grow on demand, shrink to the highest target
 * of an entire quiet window, so alternating large and small jobs share the ring. */
static uint32_t stream_size(uint32_t bytes)
{
    const uint32_t step = POULSBACK_FRAME_STREAM_STEP;
    if (bytes <= step)
        return STREAM_MIN;
    if (bytes >= POULSBACK_FRAME_VERTEX_BYTES - step)
        return POULSBACK_FRAME_VERTEX_BYTES;
    return ((bytes + step - 1u) / step + 1u) * step;
}
static void stream_used(struct poulsback_engine *e, uint32_t bytes)
{
    const uint32_t size = stream_size(bytes);
    if (e->stream_backoff)
        e->stream_backoff--;
    if (size >= e->stream_target) {
        e->stream_target = size;
        e->stream_peak = e->stream_quiet = 0;
    } else {
        if (size > e->stream_peak)
            e->stream_peak = size;
        if (++e->stream_quiet == STREAM_QUIET) {
            e->stream_target = e->stream_peak;
            e->stream_peak = e->stream_quiet = 0;
        }
    }
}
/* The old BO is idle and no address has been handed out. A speculative replacement never
 * waits for capacity and must leave the old slot usable on a refusal. */
static int stream_resize(struct poulsback_engine *e, struct poulsback_frame_bo *bo)
{
    if (!e->stream_target || bo->size == e->stream_target || e->stream_backoff)
        return 0;
    struct poulsback_frame_bo fresh;
    int ret = bo_try(e, POULSBACK_BO_CLASS_GENERAL, e->stream_target, POULSBACK_BO_NO_WAIT, &fresh);
    if (ret == -ENOMEM || ret == -ENOSPC) {
        e->stream_backoff = STREAM_QUIET;
        return 0;
    }
    if (ret)
        return POULSBACK_REFUSED(ret);
    bo_free(e->fd, bo);
    *bo = fresh;
    return 0;
}
/* Opens a frame in its ring's next slot, after that slot's last job. */
static int frame_open(struct poulsback_engine *e, bool utility)
{
    if (!poulsback_frame_open(e->writer)) {
        int made = utility ? 0 : frame_slot_ready(e);
        if (made)
            return made;
        const unsigned at = utility ? SLOTS + e->utility_next : e->next;
        struct slot *s = &e->slots[at];
        e->pending_valid = false; /* a refused frame that was kept is given up */
        e->mask_failed = 0;
        e->local_count = 0;
        int ret = slot_wait(s, true);
        if (ret)
            return ret;
        witnesses_read(e, s);
        s->witness_refused = s->sunk = false;
        if (!utility && (ret = stream_resize(e, &s->bo[VERTICES])))
            return ret;
        e->open = at;
        poulsback_frame_begin(e->writer, &s->bo[PDS], &s->bo[VERTICES], &s->bo[LOAD_CODE],
                              &s->bo[LOAD_OBJECT]);
        if (!e->withhold_continuation)
            poulsback_frame_continuation(e->writer, &s->bo[CONT_CODE], &s->bo[CONT_OBJECT]);
    }
    return 0;
}
static int draw_owned(struct poulsback_engine *e, const struct poulsback_frame_shape *shape,
                      const struct poulsback_frame_vertices *vertices)
{
    int ret = frame_open(e, false);
    return ret ? ret : poulsback_frame_draw(e->writer, shape, vertices);
}
static int draw_gpu_owned(struct poulsback_engine *e, const struct poulsback_frame_shape *shape,
                          const struct poulsback_frame_gpu_draw *draw)
{
    int ret = frame_open(e, false);
    return ret ? ret : poulsback_frame_draw_gpu(e->writer, shape, draw);
}
static int draw_gpu_pair_owned(struct poulsback_engine *e,
                               const struct poulsback_frame_shape *const shape[2],
                               const struct poulsback_frame_gpu_draw draw[2])
{
    int ret = frame_open(e, false);
    return ret ? ret : poulsback_frame_draw_gpu_pair(e->writer, shape, draw);
}
static int stream_owned(struct poulsback_engine *e, uint32_t bytes, uint32_t alignment, void **cpu,
                        uint64_t *address, uint32_t *handle)
{
    int ret = frame_open(e, false);
    return ret ? ret : poulsback_frame_stream(e->writer, bytes, alignment, cpu, address, handle);
}
static void sequence_owned(struct poulsback_engine *e, uint64_t *address, uint32_t *handle)
{
    poulsback_frame_sequence(e->writer, address, handle);
}
static const uint64_t *local_area(const struct poulsback_engine *e,
                                  enum poulsback_local_stage stage, uint32_t stride)
{
    for (unsigned i = 0; i < e->local_count; i++)
        if (e->local[i].stage == stage && e->local[i].stride == stride)
            return &e->local[i].address;
    return NULL;
}
bool poulsback_engine_local_fits(const struct poulsback_engine *e, uint32_t vertex_stride,
                                 uint32_t fragment_stride)
{
    const int new_areas =
        (vertex_stride && !local_area(e, POULSBACK_LOCAL_VERTEX, vertex_stride)) +
        (fragment_stride && !local_area(e, POULSBACK_LOCAL_FRAGMENT, fragment_stride));
    return !poulsback_frame_open(e->writer) ||
           e->local_count + (unsigned)new_areas <= POULSBACK_ENGINE_LOCAL_AREAS;
}
static int local_owned(struct poulsback_engine *e, enum poulsback_local_stage stage,
                       uint32_t stride, uint32_t bytes, uint64_t *address)
{
    void *cpu;
    uint32_t handle;
    int ret = frame_open(e, false);
    const uint64_t *shared;
    if (ret)
        return ret;
    shared = local_area(e, stage, stride);
    if (shared) {
        *address = *shared;
        return 0;
    }
    if (e->local_count == POULSBACK_ENGINE_LOCAL_AREAS)
        return -ENOSPC;
    ret = poulsback_frame_stream(e->writer, bytes, 16, &cpu, address, &handle);
    if (!ret) {
        e->local[e->local_count].stage = stage;
        e->local[e->local_count].stride = stride;
        e->local[e->local_count++].address = *address;
    }
    return ret;
}

void poulsback_engine_witness_report(struct poulsback_engine *e, void (*report)(const char *))
{
    e->truncated = report;
}
static int witness_owned(struct poulsback_engine *e, const char *name, uint32_t *address)
{
    int ret = frame_open(e, false);
    if (ret)
        return ret;
    struct slot *s = &e->slots[e->open];
    /* NO_WAIT: a draw does not wait for its witness */
    if (!s->witness_bo.handle && !s->witness_refused &&
        poulsback_bo_create(e->fd, POULSBACK_BO_CLASS_GENERAL, POULSBACK_BO_NO_WAIT,
                            POULSBACK_ENGINE_WITNESSES * 4u, PROT_READ | PROT_WRITE,
                            &s->witness_bo))
        s->witness_refused = true;
    if (!s->witness_bo.handle) {
        if (e->query.gpu_va + WITNESS_SINK > UINT32_MAX - 3u)
            return POULSBACK_REFUSED(-EOVERFLOW);
        s->sunk = true;
        *address = (uint32_t)(e->query.gpu_va + WITNESS_SINK);
        return 1;
    }
    uint32_t i = 0;
    while (i < s->witnesses && strncmp(s->witness[i], name, sizeof(s->witness[i]) - 1u))
        i++;
    const bool fresh = i == s->witnesses && i < POULSBACK_ENGINE_WITNESSES;
    /* past the table: the last dword, reported under its first program's name */
    if (i == POULSBACK_ENGINE_WITNESSES)
        i--, s->shared = true;
    const uint64_t at = s->witness_bo.gpu_va + i * 4u;
    if (at > UINT32_MAX - 3u)
        return POULSBACK_REFUSED(-EOVERFLOW);
    /* earlier jobs of the frame may already write the other dwords, so only a new one is zeroed */
    if (fresh) {
        snprintf(s->witness[i], sizeof(s->witness[i]), "%s", name);
        s->witnesses++;
        __atomic_store_n((uint32_t *)s->witness_bo.map + i, 0u, __ATOMIC_RELAXED);
    }
    *address = (uint32_t)at;
    return 0;
}

static void discard_owned(struct poulsback_engine *e)
{
    e->pending_valid = false;
    e->depth_in_scratch = false;
    e->local_count = 0;
    poulsback_frame_discard(e->writer);
    /* closed, so that the next frame chooses its ring: a frame slot's operation would not fit */
    if (e->open >= SLOTS)
        poulsback_frame_abort(e->writer);
    e->query_mask = 0;
}
struct poulsback_frame_use *poulsback_engine_frame_use(struct poulsback_engine *e)
{
    return poulsback_frame_use(e->writer);
}
static int load_owned(struct poulsback_engine *e, bool sampled)
{
    int ret = frame_open(e, false);
    if (!ret) {
        struct slot *s = &e->slots[e->open];
        poulsback_frame_load(e->writer, sampled ? &s->bo[LOAD_CODE] : NULL,
                             sampled ? &s->bo[LOAD_OBJECT] : NULL);
    }
    return ret;
}
/* A refusal leaves every frame to the frame slots. */
static bool ring_ready(struct poulsback_engine *e)
{
    int ret = 0;
    if (e->ring != RING_UNTRIED)
        return e->ring == RING_MADE;
    for (unsigned i = SLOTS; !ret && i < ALL_SLOTS; i++)
        ret = slot_make(e, &e->slots[i], slot_bytes[1], 0, false);
    for (unsigned i = SLOTS; ret && i < ALL_SLOTS; i++)
        slot_free(e->fd, &e->slots[i]);
    e->ring = ret ? RING_REFUSED : RING_MADE;
    return !ret;
}
static void utility_owned(struct poulsback_engine *e, bool utility)
{
    e->utility = utility && ring_ready(e);
}
bool poulsback_engine_utility_open(const struct poulsback_engine *e)
{
    return poulsback_frame_open(e->writer) && e->open >= SLOTS;
}
uint32_t poulsback_engine_draws(const struct poulsback_engine *e)
{
    return poulsback_frame_draws(e->writer);
}
uint32_t poulsback_engine_state_builds(const struct poulsback_engine *e)
{
    return poulsback_frame_state_builds(e->writer);
}

static bool unknown_owner(const struct poulsback_engine *e)
{
    return e->unknown;
}
static int prepare_owned(struct poulsback_engine *e, const struct poulsback_frame_space *space,
                         const struct poulsback_frame_prepare *items, uint32_t count)
{
    bool utility = false;
    int ret;
    if (!e || !space || (count && !items))
        return -EINVAL;
    if (unknown_owner(e))
        return -EIO;
    if (!poulsback_frame_open(e->writer)) {
        const struct slot *u = &e->slots[SLOTS + e->utility_next];
        utility = e->utility &&
                  poulsback_frame_room_in(e->writer, space, u->bo[PDS].size, u->bo[VERTICES].size);
        if (!utility && !poulsback_frame_room(e->writer, space))
            return POULSBACK_PREPARE_NO_FIT;
    }
    ret = count ? scratch_depth(e, items[0].shape) : 0;
    if (!ret)
        ret = frame_open(e, utility);
    if (ret)
        return ret;
    ret = poulsback_frame_prepare(e->writer, space, items, count);
    if (ret == POULSBACK_PREPARE_NO_FIT && e->open < SLOTS) {
        uint32_t need;
        ret = poulsback_frame_stream_miss(e->writer, space, &e->slots[e->open].bo[VERTICES], &need);
        if (need && stream_size(need) >= e->stream_target) {
            e->stream_target = stream_size(need);
            e->stream_peak = e->stream_quiet = 0;
        }
        if (!ret)
            ret = poulsback_frame_prepare(e->writer, space, items, count);
    }
    return ret;
}

/* JOB is submitted as a copy, since submit adds BOs to it and a capacity refusal keeps it. */
static int submit_job(struct poulsback_engine *e, struct slot *s,
                      const struct poulsback_frame_job *job, bool split,
                      struct pipe_fence_handle **completion,
                      enum poulsback_publication *publication)
{
    struct poulsback_frame_job attempt = *job;
    const int ret = submit(e, s, &attempt, completion, publication);
    e->pending_valid =
        ret && *publication == POULSBACK_PUBLICATION_NOT && (ret == -ENOSPC || ret == -ENOMEM);
    if (e->pending_valid) {
        e->pending = *job;
        e->pending_split = split;
    }
    if (*publication != POULSBACK_PUBLICATION_NOT) {
        e->query_mask = 0;
        e->depth_in_scratch = split;
        e->job_bo_count = attempt.bo_count;
        memcpy(e->job_bos, attempt.bos, attempt.bo_count * sizeof(*e->job_bos));
    }
    if (!ret && s >= &e->slots[SLOTS])
        e->utility_next = (e->utility_next + 1u) % UTILITY_SLOTS;
    else if (!ret) {
        stream_used(e, job->stream_bytes);
        e->next = (e->next + 1u) % e->frames;
    }
    return ret;
}
bool poulsback_engine_resubmittable(const struct poulsback_engine *e)
{
    return e->pending_valid;
}
bool poulsback_engine_chain_open(const struct poulsback_engine *e)
{
    return e->depth_in_scratch;
}
/* The scratch bytes for a Z-free frame of HEIGHT rows: DEPTH_BYTES, or more at the attachment's
 * pitch. */
static uint64_t zfree_bytes(const struct poulsback_engine_buffer *depth, uint32_t height,
                            uint64_t depth_bytes)
{
    const uint64_t pitched = (uint64_t)depth->stride * ((height + 31u) & ~31u);
    return pitched > depth_bytes ? pitched : depth_bytes;
}
/* A Z-free frame takes the scratch, neither loaded nor stored, as its depth (*OUT), so that the
 * attachment keeps its contents. FALSE: it keeps the attachment, as a chain holds the scratch or it
 * is too small. */
static bool zfree_depth(const struct poulsback_engine *e,
                        const struct poulsback_engine_buffer *depth, uint32_t height,
                        uint64_t depth_bytes, struct poulsback_engine_buffer *out)
{
    if (e->depth_in_scratch || !e->depth.handle ||
        e->depth.size < zfree_bytes(depth, height, depth_bytes))
        return false;
    *out = *depth;
    out->handle = e->depth.handle, out->gpu_va = e->depth.gpu_va, out->size = e->depth.size;
    out->no_depth_load = true;
    out->no_depth_store = true;
    out->tiled = false;
    out->stencil_at = 0; /* the scratch has room for depth, and the frame uses no stencil */
    return true;
}
/* A region renders only in a job that loads no depth or stencil and is not in a split chain, whose
 * next part would load what the region left stale (docs/internals/mesa/frames.md#region-frames). */
static bool region_taken(const struct poulsback_engine *e,
                         const struct poulsback_engine_buffer *target,
                         const struct poulsback_engine_buffer *depth, bool split)
{
    return target->region_width && depth->no_depth_load && !e->depth_in_scratch && !split;
}
static int engine_submit(struct poulsback_engine *e, const struct poulsback_engine_buffer *target,
                         const struct poulsback_engine_buffer *depth, bool split,
                         struct pipe_fence_handle **completion,
                         enum poulsback_publication *publication)
{
    struct poulsback_engine_buffer no_depth, zfree;
    struct poulsback_frame_depth_chain chain;
    struct poulsback_frame_job job;
    uint32_t width, height;
    uint64_t depth_bytes;
    int ret;
    /* a refused frame's outcome stays for its resubmission */
    if (e)
        e->rejected = false, e->outcome = e->pending_valid ? e->outcome : 0u;
    if (!e || !target || !completion || !publication)
        return -EINVAL;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    if (e->pending_valid) {
        ret = mask_pending(e);
        return ret ? ret
                   : submit_job(e, &e->slots[e->open], &e->pending, e->pending_split, completion,
                                publication);
    }
    e->depth_spared = false;
    split = chain_split(depth != NULL, split);
    ret = poulsback_frame_extent(e->writer, &width, &height, &depth_bytes);
    if (!ret && chain_forbidden(e, depth != NULL))
        ret = -EINVAL;
    if (!ret && !depth) {
        if (e->depth.size < depth_bytes)
            ret = -EINVAL;
        /* the scratch stands in; it loads nothing, so a region may take it */
        no_depth = (struct poulsback_engine_buffer){e->depth.handle, 0, e->depth.gpu_va,
                                                    e->depth.size, .no_depth_load = true};
        depth = &no_depth;
    }
    if (ret) {
        poulsback_frame_abort(e->writer);
        return ret == -EINVAL ? POULSBACK_REFUSED(ret) : ret;
    }
    const bool zfree_asked = depth->zfree && !split;
    const bool zfree_taken = zfree_asked && zfree_depth(e, depth, height, depth_bytes, &zfree);
    e->depth_spared = zfree_taken;
    if (zfree_taken)
        depth = &zfree;
    else if (zfree_asked && !e->depth_in_scratch &&
             zfree_bytes(depth, height, depth_bytes) > e->zfree_need)
        e->zfree_need = zfree_bytes(depth, height, depth_bytes);
    const bool region = region_taken(e, target, depth, split);
    ret = poulsback_frame_end(
        e->writer,
        &(struct poulsback_frame_buffer){
            target->handle, target->stride, target->gpu_va, target->size, target->twiddled,
            target->format, .region_width = region ? target->region_width : 0,
            .region_height = region ? target->region_height : 0,
            .region_x = region ? target->region_x : 0, .region_y = region ? target->region_y : 0,
            .level_width = target->level_width, .level_height = target->level_height,
            .column = target->column},
        &(struct poulsback_frame_buffer){
            depth->handle, depth->stride, depth->gpu_va, depth->size,
            .no_depth_load = depth->no_depth_load, .no_depth_store = depth->no_depth_store,
            .nostore_split = e->nostore_split, .tiled = depth->tiled,
            .stencil_at = depth->stencil_at, .chain = job_chain(e, split, &chain)},
        &job);
    /* the writer renders a region it does not admit at the whole extent */
    if (!ret && target->region_width) {
        e->outcome |= POULSBACK_ENGINE_REGION;
        if (!region || job.width != target->region_x + target->region_width ||
            job.height != target->region_y + target->region_height)
            e->outcome |= POULSBACK_ENGINE_REGION_WHOLE;
    }
    if (!ret && zfree_asked)
        e->outcome |= POULSBACK_ENGINE_ZFREE | (zfree_taken ? 0u : POULSBACK_ENGINE_ZFREE_KEPT);
    /* the job's depth pitch may be wider than the extent that its first cut asked for */
    if (!ret && target->mask_cut && !job.raster_only) {
        const int made = mask_ready_owned(e, job.zs_pitch, job.height);
        if (made < 0)
            ret = made;
    }
    if (!ret)
        mask_job(e, &job, depth->gpu_va, target->mask_cut);
    e->pending_depth_va = depth->gpu_va;
    return ret ? ret : submit_job(e, &e->slots[e->open], &job, split, completion, publication);
}
static int submit_copy_owned(struct poulsback_engine *e, const struct poulsback_frame_copy *copy,
                             const struct poulsback_engine_buffer *target,
                             struct pipe_fence_handle **completion,
                             enum poulsback_publication *publication)
{
    struct poulsback_frame_job job;
    if (poulsback_frame_open(e->writer) || e->pending_valid || e->depth_in_scratch)
        return -EINVAL;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    e->rejected = false, e->outcome = 0u;
    e->depth_spared = false;
    if (unknown_owner(e))
        return -EIO;
    int ret = frame_open(e, false);
    if (!ret)
        ret = poulsback_frame_end_copy(
            e->writer, copy,
            &(struct poulsback_frame_buffer){target->handle, target->stride, target->gpu_va,
                                             target->size, target->twiddled, target->format},
            &job);
    if (ret)
        return ret;
    mask_job(e, &job, 0, false);
    return submit_job(e, &e->slots[e->open], &job, false, completion, publication);
}
bool poulsback_engine_rejected(const struct poulsback_engine *e)
{
    return e->rejected;
}
const struct poulsback_submit_bo *poulsback_engine_job_bos(const struct poulsback_engine *e,
                                                           uint32_t *count)
{
    *count = e->job_bo_count;
    return e->job_bos;
}
unsigned poulsback_engine_outcome(const struct poulsback_engine *e)
{
    return e->outcome;
}
bool poulsback_engine_depth_spared(const struct poulsback_engine *e)
{
    return e->depth_spared;
}
bool poulsback_engine_nostore_split(const struct poulsback_engine *e)
{
    return e->nostore_split;
}
enum sgx_use_core poulsback_engine_core(const struct poulsback_engine *e)
{
    return e->core;
}
bool poulsback_engine_has_2d(const struct poulsback_engine *e)
{
    return e->has_2d;
}

int poulsback_engine_query(struct poulsback_engine *e, uint8_t mask, uint32_t slot)
{
    if (slot >= POULSBACK_ENGINE_QUERY_SLOTS)
        return -EINVAL;
    e->query_mask = mask, e->query_slot = slot;
    return 0;
}

void poulsback_engine_query_counts(const struct poulsback_engine *e, uint32_t slot,
                                   uint32_t counts[8])
{
    memset(counts, 0, 8 * sizeof(*counts));
    if (e->query.map && slot < POULSBACK_ENGINE_QUERY_SLOTS)
        memcpy(counts, e->query.map + slot * 32u, 8 * sizeof(*counts));
}

static struct poulsback_2d_surface copy_surface(const struct poulsback_engine_image *image,
                                                uint32_t bo)
{
    return (struct poulsback_2d_surface){
        bo, image->offset, image->stride, image->width, image->height, image->format, {0, 0}};
}

static int copy_owned(struct poulsback_engine *e, const struct poulsback_engine_image *dst,
                      const struct poulsback_engine_image *src,
                      const struct poulsback_engine_copy *copy,
                      struct pipe_fence_handle **completion,
                      enum poulsback_publication *publication)
{
    if (!e || !dst || !src || !copy || !completion || !publication)
        return -EINVAL;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    if (e->copied == OWNER_UNKNOWN)
        return -EIO;
    if (!e->has_2d)
        return -EOPNOTSUPP;
    /* The kernel refuses two views of one BO, and copies a surface onto itself as if through a
     * temporary. */
    if (copy->fills > POULSBACK_ENGINE_FILLS)
        return -EINVAL;
    bool same = dst->handle == src->handle || copy->fills;
    struct poulsback_submit_bo bos[2] = {{dst->handle, 0}, {src->handle, 0}};
    struct poulsback_2d_surface surfaces[2] = {copy_surface(dst, 0), copy_surface(src, 1)};
    struct poulsback_2d_op ops[POULSBACK_ENGINE_FILLS] = {
        {.kind = POULSBACK_2D_COPY,
         .rop = 3, /* GXcopy */
         .src = same ? 0u : 1u,
         .rect = {copy->x, copy->y, copy->width, copy->height},
         .src_x = copy->src_x,
         .src_y = copy->src_y}};
    for (uint32_t i = 0; i < copy->fills; i++)
        ops[i] = (struct poulsback_2d_op){
            .kind = POULSBACK_2D_FILL, .rop = 3, .pixel = copy->pixel, .rect = copy->fill[i]};
    struct poulsback_submit_2d job = {.abi = POULSBACK_EXEC_ABI,
                                      .context = e->context,
                                      .bo_count = same ? 1u : 2u,
                                      .surface_count = same ? 1u : 2u,
                                      .op_count = copy->fills ? copy->fills : 1u,
                                      .bos = (uintptr_t)bos,
                                      .surfaces = (uintptr_t)surfaces,
                                      .ops = (uintptr_t)ops};
    bool rejected;
    return publish_current(e, true, &e->copy_syncobj, &job, &job.out_syncobj, &e->copy_completion,
                           &e->copied, completion, publication, &rejected, &e->prepared_copy);
}

/* The owner's calls that reach its writer or slots claim the engine against the CODE reclaim. */
int poulsback_engine_draw(struct poulsback_engine *e, const struct poulsback_frame_shape *shape,
                          const struct poulsback_frame_vertices *vertices)
{
    engine_enter(e);
    return engine_left(e, draw_owned(e, shape, vertices));
}
int poulsback_engine_draw_gpu(struct poulsback_engine *e, const struct poulsback_frame_shape *shape,
                              const struct poulsback_frame_gpu_draw *draw)
{
    engine_enter(e);
    return engine_left(e, draw_gpu_owned(e, shape, draw));
}
int poulsback_engine_draw_gpu_pair(struct poulsback_engine *e,
                                   const struct poulsback_frame_shape *const shape[2],
                                   const struct poulsback_frame_gpu_draw draw[2])
{
    engine_enter(e);
    return engine_left(e, draw_gpu_pair_owned(e, shape, draw));
}
int poulsback_engine_stream(struct poulsback_engine *e, uint32_t bytes, uint32_t alignment,
                            void **cpu, uint64_t *address, uint32_t *handle)
{
    engine_enter(e);
    return engine_left(e, stream_owned(e, bytes, alignment, cpu, address, handle));
}
void poulsback_engine_sequence(struct poulsback_engine *e, uint64_t *address, uint32_t *handle)
{
    engine_enter(e);
    sequence_owned(e, address, handle);
    engine_leave(e);
}
int poulsback_engine_local(struct poulsback_engine *e, enum poulsback_local_stage stage,
                           uint32_t stride, uint32_t bytes, uint64_t *address)
{
    engine_enter(e);
    return engine_left(e, local_owned(e, stage, stride, bytes, address));
}
int poulsback_engine_prepare(struct poulsback_engine *e, const struct poulsback_frame_space *space,
                             const struct poulsback_frame_prepare *items, uint32_t count)
{
    engine_enter(e);
    return engine_left(e, prepare_owned(e, space, items, count));
}
void poulsback_engine_discard(struct poulsback_engine *e)
{
    engine_enter(e);
    discard_owned(e);
    engine_leave(e);
}
int poulsback_engine_witness(struct poulsback_engine *e, const char *name, uint32_t *address)
{
    engine_enter(e);
    return engine_left(e, witness_owned(e, name, address));
}
void poulsback_engine_witnesses_done(struct poulsback_engine *e)
{
    engine_enter(e);
    witnesses_done_owned(e);
    engine_leave(e);
}
int poulsback_engine_load(struct poulsback_engine *e, bool sampled)
{
    engine_enter(e);
    return engine_left(e, load_owned(e, sampled));
}
void poulsback_engine_offset(struct poulsback_engine *e, const uint32_t words[3])
{
    engine_enter(e);
    poulsback_frame_offset(e->writer, words);
    engine_leave(e);
}
void poulsback_engine_utility(struct poulsback_engine *e, bool utility)
{
    engine_enter(e);
    utility_owned(e, utility);
    engine_leave(e);
}
void poulsback_engine_abort(struct poulsback_engine *e)
{
    engine_enter(e);
    abort_owned(e);
    engine_leave(e);
}
int poulsback_engine_idle(struct poulsback_engine *e)
{
    engine_enter(e);
    return engine_left(e, idle_owned(e));
}
int poulsback_engine_frames_idle(struct poulsback_engine *e)
{
    engine_enter(e);
    return engine_left(e, slots_idle(e, true));
}
static int submit_locked(struct poulsback_engine *e, const struct poulsback_engine_buffer *target,
                         const struct poulsback_engine_buffer *depth, bool split,
                         struct pipe_fence_handle **completion,
                         enum poulsback_publication *publication)
{
    engine_enter(e);
    return engine_left(e, engine_submit(e, target, depth, split, completion, publication));
}
int poulsback_engine_submit(struct poulsback_engine *e,
                            const struct poulsback_engine_buffer *target,
                            const struct poulsback_engine_buffer *depth,
                            struct pipe_fence_handle **completion,
                            enum poulsback_publication *publication)
{
    return submit_locked(e, target, depth, false, completion, publication);
}
int poulsback_engine_submit_split(struct poulsback_engine *e,
                                  const struct poulsback_engine_buffer *target,
                                  const struct poulsback_engine_buffer *depth,
                                  struct pipe_fence_handle **completion,
                                  enum poulsback_publication *publication)
{
    return submit_locked(e, target, depth, true, completion, publication);
}
int poulsback_engine_submit_copy(struct poulsback_engine *e,
                                 const struct poulsback_frame_copy *copy,
                                 const struct poulsback_engine_buffer *target,
                                 struct pipe_fence_handle **completion,
                                 enum poulsback_publication *publication)
{
    if (!e || !copy || !target || !completion || !publication)
        return -EINVAL;
    engine_enter(e);
    return engine_left(e, submit_copy_owned(e, copy, target, completion, publication));
}
int poulsback_engine_copy(struct poulsback_engine *e, const struct poulsback_engine_image *dst,
                          const struct poulsback_engine_image *src,
                          const struct poulsback_engine_copy *copy,
                          struct pipe_fence_handle **completion,
                          enum poulsback_publication *publication)
{
    engine_enter(e);
    return engine_left(e, copy_owned(e, dst, src, copy, completion, publication));
}
int poulsback_engine_mask_ready(struct poulsback_engine *e, uint32_t width, uint32_t height)
{
    engine_enter(e);
    return engine_left(e, mask_ready_owned(e, width, height));
}
int poulsback_engine_split_ready(struct poulsback_engine *e, uint32_t width, uint32_t height,
                                 uint32_t depth_stride, bool stencil)
{
    engine_enter(e);
    return engine_left(e, split_ready_owned(e, width, height, depth_stride, stencil));
}
