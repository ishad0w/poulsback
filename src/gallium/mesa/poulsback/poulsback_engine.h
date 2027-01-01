// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* One context's frames and image copies on the kernel's engine (docs/internals/mesa/frames.md). */
#ifndef POULSBACK_ENGINE_H
#define POULSBACK_ENGINE_H
#include <stdint.h>
#include "poulsback_frame.h"

struct poulsback_engine;
struct poulsback_frame_space;
struct poulsback_frame_prepare;
struct pipe_fence_handle;

/* A frame opens in a slot only after that slot's previous job has completed, so at most this many
 * frames are in flight beside the utility ring's. Why four, and when a slot is made:
 * docs/internals/mesa/frames.md#frame-slots-and-utility-slots. */
#define POULSBACK_ENGINE_FRAME_SLOTS 4u

/* What a call queued, apart from its completion. After MAY (-EFAULT, or an errno outside the
 * ioctl's contract) the job is never cancelled or submitted again, nor its buffers reused. */
enum poulsback_publication {
    POULSBACK_PUBLICATION_NOT,
    POULSBACK_PUBLICATION_MAY,
    POULSBACK_PUBLICATION_CONFIRMED
};

struct poulsback_engine_buffer {
    uint32_t handle, stride;
    uint64_t gpu_va, size;
    bool twiddled;
    uint8_t format; /* a target's enum poulsback_frame_target */
    bool no_depth_load;
    bool no_depth_store;
    bool tiled;
    uint32_t stencil_at; /* a depth buffer's stencil plane (struct poulsback_frame_buffer) */
    /* the target's rectangle the frame covers; width 0: all of it */
    uint32_t region_width, region_height, region_x, region_y;
    uint32_t column; /* a target's pixels before the frame's first, in rows wider than it */
    /* The frame neither reads nor writes depth or stencil, so its job may bind the engine's scratch
     * in the attachment's place (docs/internals/mesa/frames.md#z-free-frames). */
    bool zfree;
    /* the draws cut the ISP draw mask (SUBMIT's DRAW_MASK_CUT) */
    bool mask_cut;
    /* the size of a twiddled level the frame covers only the top-left part of, else 0 */
    uint32_t level_width, level_height;
};

/* A BO of at least BYTES, mapped with PROT unless that is PROT_NONE (out->map is then NULL). A kernel
 * with BO_CODE_WRITE refuses the map of a CODE BO. A failure closes the handle. */
int poulsback_bo_create(int fd, uint32_t bo_class, uint32_t flags, uint64_t bytes, int prot,
                        struct poulsback_frame_bo *out);
/* GEM_CLOSE. A failure is reported here (POULSBACK_REFUSED), so a caller with an error of its own
 * drops it. */
int poulsback_bo_close(int fd, uint32_t handle);
/* fd is borrowed and outlives the engine. */
int poulsback_engine_create(int fd, struct poulsback_engine **out);
/* RECLAIM, unless NULL, is called with DATA once if the kernel has no room for the engine's BOs,
 * before they are asked for once more. */
int poulsback_engine_create_reclaiming(int fd, void (*reclaim)(void *data), void *data,
                                       struct poulsback_engine **out);
/* Frees the engine only when it returns 0 with *status 1. Any other status (0 pending, negative
 * failed) or an error keeps the engine and all its buffers. */
int poulsback_engine_destroy(struct poulsback_engine *, int *status);
/* Waits without a deadline until every job has completed successfully. For the context's destroy: a
 * job's -EIO is returned but counts no loss (poulsback_lost.h). */
int poulsback_engine_idle(struct poulsback_engine *);
/* The same for the submitted frames, by a context that runs on: a job's -EIO counts as a loss. */
int poulsback_engine_frames_idle(struct poulsback_engine *);
/* Drops the open frame, which must not have been submitted. */
void poulsback_engine_abort(struct poulsback_engine *);
/* Adds a draw to the open frame. The first operation of a frame opens it in the next frame slot,
 * after that slot's last job. */
int poulsback_engine_draw(struct poulsback_engine *, const struct poulsback_frame_shape *,
                          const struct poulsback_frame_vertices *);
int poulsback_engine_draw_gpu(struct poulsback_engine *, const struct poulsback_frame_shape *,
                              const struct poulsback_frame_gpu_draw *);
int poulsback_engine_stream(struct poulsback_engine *, uint32_t bytes, uint32_t alignment,
                            void **cpu, uint64_t *address, uint32_t *handle);
void poulsback_engine_sequence(struct poulsback_engine *, uint64_t *address, uint32_t *handle);
/* Scratch for the programs' local accesses in the open frame's stream, not initialised: STRIDE
 * bytes for each instance, BYTES for all. Draws of one stage and stride share an area, since their
 * instances are numbered alike. Not measured: whether vertex and pixel tasks share instance
 * numbers, so the stages never share one. A true answer of _fits (stride 0: the stage has no
 * scratch) keeps the calls that follow in the same frame from failing for want of an area. */
#define POULSBACK_ENGINE_LOCAL_AREAS 4u
enum poulsback_local_stage { POULSBACK_LOCAL_VERTEX, POULSBACK_LOCAL_FRAGMENT };
/* SLOT is the SA word that takes the area's address, 0 for none. */
struct poulsback_local_area {
    uint32_t slot, stride, bytes;
};
bool poulsback_engine_local_fits(const struct poulsback_engine *, uint32_t vertex_stride,
                                 uint32_t fragment_stride);
int poulsback_engine_local(struct poulsback_engine *, enum poulsback_local_stage, uint32_t stride,
                           uint32_t bytes, uint64_t *address);
/* The GPU address of the open frame's truncation witness for the program NAME, a zeroed dword
 * (docs/internals/compiler/index.md#truncation-reports). Once the frame's jobs have ended, a
 * nonzero dword is reported through poulsback_engine_witness_report. Programs from the 16th on
 * share the last dword. Returns 1 with the address of a dword nothing reads when the witness BO
 * cannot be made: the draw goes on, unreported. */
#define POULSBACK_ENGINE_WITNESSES 16u
int poulsback_engine_witness(struct poulsback_engine *, const char *name, uint32_t *address);
void poulsback_engine_witness_report(struct poulsback_engine *,
                                     void (*report)(const char *program));
/* Reports the witnesses of every frame but the open one whose jobs have ended, without waiting. */
void poulsback_engine_witnesses_done(struct poulsback_engine *);
/* A full clear replaces the draws. The frame stays open, but in a utility slot it closes. */
void poulsback_engine_discard(struct poulsback_engine *);
struct poulsback_frame_use *poulsback_engine_frame_use(struct poulsback_engine *);
/* Between the two calls the frame's BO allocations wait in the kernel for storage that jobs still
 * hold, other files' included; outside them they fail at once with -ENOSPC. */
void poulsback_engine_wait_next(struct poulsback_engine *);
void poulsback_engine_wait_done(struct poulsback_engine *);
/* While UTILITY, a frame that poulsback_engine_prepare opens goes to the utility ring if the
 * preparation fits one of its slots (docs/internals/mesa/frames.md#choosing-a-ring). */
void poulsback_engine_utility(struct poulsback_engine *, bool utility);
/* An empty frame in a utility slot, unlike one in a frame slot, may not have room for a batch. */
bool poulsback_engine_utility_open(const struct poulsback_engine *);
int poulsback_engine_load(struct poulsback_engine *, bool sampled);
/* poulsback_frame_offset of the open frame. */
void poulsback_engine_offset(struct poulsback_engine *, const uint32_t words[3]);
uint32_t poulsback_engine_draws(const struct poulsback_engine *);
/* The frame states built so far (poulsback_frame_state_builds). */
uint32_t poulsback_engine_state_builds(const struct poulsback_engine *);
/* Checks the room before it opens a frame or writes anything. POULSBACK_PREPARE_NO_FIT (positive)
 * means that the operation does not fit. */
int poulsback_engine_prepare(struct poulsback_engine *, const struct poulsback_frame_space *,
                             const struct poulsback_frame_prepare *, uint32_t count);
int poulsback_engine_publication_prepare(struct poulsback_engine *, bool copy);
/* The next frame's draws count into the counters of MASK (VISREG 0-7), which the kernel writes to
 * query slot SLOT; poulsback_engine_query_counts reads them once the frame's fence has
 * signalled. */
#define POULSBACK_ENGINE_QUERY_SLOTS 256u
int poulsback_engine_query(struct poulsback_engine *, uint8_t mask, uint32_t slot);
void poulsback_engine_query_counts(const struct poulsback_engine *, uint32_t slot,
                                   uint32_t counts[8]);
/* Submits the open frame and closes it. On success *completion is an owned reference to the job's
 * fence. A frame refused with -ENOSPC or -ENOMEM and nothing queued is kept:
 * poulsback_engine_resubmittable. DEPTH is NULL without a depth attachment. */
int poulsback_engine_submit(struct poulsback_engine *, const struct poulsback_engine_buffer *target,
                            const struct poulsback_engine_buffer *depth,
                            struct pipe_fence_handle **completion,
                            enum poulsback_publication *publication);
/* A frame of its own, with no other open or kept: COPY onto TARGET by the 3D core without a draw
 * (poulsback_frame_end_copy). Completion, publication and a refusal's kept frame are a submit's. */
int poulsback_engine_submit_copy(struct poulsback_engine *, const struct poulsback_frame_copy *copy,
                                 const struct poulsback_engine_buffer *target,
                                 struct pipe_fence_handle **completion,
                                 enum poulsback_publication *publication);
/* Submits a part of a frame that goes on in the next job. The part's depth stays in the engine's
 * scratch as F32Z, exact, until the last part, which poulsback_engine_submit ends.
 * poulsback_engine_split_ready comes first. Without a depth attachment this is
 * poulsback_engine_submit. */
int poulsback_engine_submit_split(struct poulsback_engine *,
                                  const struct poulsback_engine_buffer *target,
                                  const struct poulsback_engine_buffer *depth,
                                  struct pipe_fence_handle **completion,
                                  enum poulsback_publication *publication);
/* Makes the scratch that holds the depth between the parts of a split frame, for a depth attachment
 * of WIDTH x HEIGHT (DEPTH_STRIDE in bytes, 0 for its width), whatever size the jobs render. It
 * waits for the engine's jobs when it grows the scratch. -E2BIG: past the DEPTH class's BO limit,
 * so the frame cannot be split. -EINVAL: no open frame, or an open chain of another form. */
int poulsback_engine_split_ready(struct poulsback_engine *, uint32_t width, uint32_t height,
                                 uint32_t depth_stride, bool stencil);
/* Makes the draw-mask scratch for a frame of WIDTH x HEIGHT
 * (docs/internals/mesa/frames.md#draw-mask-across-partial-renders). It waits for the engine's jobs
 * when it grows. NONE: it stays too small, and the kernel then refuses a cut job that could split,
 * whose resubmission asks once more, as a later frame does. */
#define POULSBACK_ENGINE_MASK_NONE 1
/* The SUBMIT BO place that a cut job needs for the scratch beyond POULSBACK_FRAME_EXTRA_BOS. */
#define POULSBACK_ENGINE_MASK_BOS 1u
int poulsback_engine_mask_ready(struct poulsback_engine *, uint32_t width, uint32_t height);
/* The last submit's -EINVAL or -ENOENT came from the kernel, so it is a client error. Any other
 * -EINVAL is a broken invariant. */
bool poulsback_engine_rejected(const struct poulsback_engine *);
/* The BOs that the last published frame job names. */
const struct poulsback_submit_bo *poulsback_engine_job_bos(const struct poulsback_engine *,
                                                           uint32_t *count);
/* What the last submit decided, for the caller's metrics: 0 when it was refused earlier. A
 * resubmission reports what its refused submit decided. REGION and ZFREE were asked for; with
 * REGION_WHOLE and ZFREE_KEPT they were not granted. */
enum poulsback_engine_outcome {
    POULSBACK_ENGINE_REGION = 1u << 0,
    POULSBACK_ENGINE_REGION_WHOLE = 1u << 1,
    POULSBACK_ENGINE_ZFREE = 1u << 2,
    POULSBACK_ENGINE_ZFREE_KEPT = 1u << 3,
};
unsigned poulsback_engine_outcome(const struct poulsback_engine *);
/* The last submitted job has the scratch in its depth attachment's place, so nothing that waits for
 * the attachment waits for this job. */
bool poulsback_engine_depth_spared(const struct poulsback_engine *);
/* Whether the kernel can split a job that does not store its depth
 * (POULSBACK_BO_FEATURE_NOSTORE_SPLIT). Without it every job stores. */
bool poulsback_engine_nostore_split(const struct poulsback_engine *);
/* The core whose words its programs and frames need. */
enum sgx_use_core poulsback_engine_core(const struct poulsback_engine *);
/* Whether the GPU has the 2D core poulsback_engine_copy needs. */
bool poulsback_engine_has_2d(const struct poulsback_engine *);
/* The last submit was refused for capacity and its ended frame is kept: the next submit sends it
 * once more; discard and abort drop it. */
bool poulsback_engine_resubmittable(const struct poulsback_engine *);
bool poulsback_engine_chain_open(const struct poulsback_engine *);

/* A 2D-class BO as one linear image; format is a POULSBACK_2D_* value. */
struct poulsback_engine_image {
    uint32_t handle, stride, width, height, format, offset;
};
/* A copy, or with FILLS not 0, that many rectangles of FILL set to PIXEL in dst's format; src is
 * then not read. */
#define POULSBACK_ENGINE_FILLS 4u
struct poulsback_engine_copy {
    int32_t x, y, src_x, src_y;
    uint32_t width, height;
    uint32_t fills, pixel;
    struct poulsback_2d_rect fill[POULSBACK_ENGINE_FILLS];
};
/* One 2D-core job; dst and src may be one image. Completion and publication are as for a submit.
 * The BOs' reservations order it against rendering. */
int poulsback_engine_copy(struct poulsback_engine *, const struct poulsback_engine_image *dst,
                          const struct poulsback_engine_image *src,
                          const struct poulsback_engine_copy *,
                          struct pipe_fence_handle **completion,
                          enum poulsback_publication *publication);
int poulsback_engine_draw_gpu_pair(struct poulsback_engine *,
                                   const struct poulsback_frame_shape *const shape[2],
                                   const struct poulsback_frame_gpu_draw draw[2]);

#endif
