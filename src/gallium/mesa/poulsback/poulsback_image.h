// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The window system's images, depth buffers and engine renders of one screen, in the screen's own
 * GEM namespace (docs/internals/mesa/index.md#owned-image-client). */
#ifndef POULSBACK_WINSYS_IMAGE_H
#define POULSBACK_WINSYS_IMAGE_H
#include <stdbool.h>
#include <stdint.h>
#include "poulsback_engine.h"
#include "poulsback_scanout.h"

#define POULSBACK_IMAGE_MOD_LINEAR 0ULL
#define POULSBACK_IMAGE_MAX_BYTES (16U * 1024U * 1024U)
#define POULSBACK_IMAGE_TOTAL_BYTES (64U * 1024U * 1024U)

struct poulsback_image_info {
    uint32_t handle;
    uint64_t size, modifier;
    uint32_t width, height, stride, format;
};

struct poulsback_ws_storage_info {
    uint32_t handle;
    uint64_t bytes;
};

struct poulsback_ws;
struct poulsback_ws_image;
struct poulsback_ws_render;
struct poulsback_ws_depth;
struct poulsback_scene;
struct poulsback_slab_ops;

struct poulsback_ws_layout {
    uint32_t width, height, stride, format;
    uint64_t modifier, offset;
};

enum poulsback_ws_cpu_access {
    POULSBACK_WS_CPU_READ = 1,
    POULSBACK_WS_CPU_WRITE = 2,
    POULSBACK_WS_CPU_READ_WRITE = 3
};

/* fd is borrowed. The client opens an independent DRM file for the same device, except on a render
 * node it may not open itself, where it shares fd's namespace. Other code must not close its GEM
 * handles. Calls lock internally; the caller holds a reference to each image it passes and
 * serialises the final destroy. */
int poulsback_ws_create(int fd, struct poulsback_ws **out);
/* -EBUSY while images, renders or depths exist. */
int poulsback_ws_destroy(struct poulsback_ws *ws);
/* WB is write-back and snooped by the GPU. SCANOUT is write-combined and can be page-flipped. WC is
 * write-combined and never page-flipped. The CPU reads both of these slowly. CURSOR is SCANOUT for
 * a pointer image on the master's file, -ENOSPC while POULSBACK_WS_CURSORS of them exist. */
#define POULSBACK_WS_CURSORS 8u
enum poulsback_ws_placement {
    POULSBACK_WS_PLACEMENT_WB,
    POULSBACK_WS_PLACEMENT_SCANOUT,
    POULSBACK_WS_PLACEMENT_WC,
    POULSBACK_WS_PLACEMENT_CURSOR,
};
/* A window-system image's placement (docs/internals/mesa/index.md#scanout-placement). WL_WINDOW is
 * our Mesa patch's mark on a Wayland window's images and an Xwayland window's back buffers, which
 * the CPU rarely reads. */
static inline enum poulsback_ws_placement poulsback_ws_window_placement(bool flippable,
                                                                        bool wl_window, bool bgr32)
{
    return flippable            ? POULSBACK_WS_PLACEMENT_SCANOUT
           : wl_window && bgr32 ? POULSBACK_WS_PLACEMENT_WC
                                : POULSBACK_WS_PLACEMENT_WB;
}
int poulsback_ws_image_create(struct poulsback_ws *ws, const struct poulsback_ws_layout *layout,
                              enum poulsback_ws_placement placement,
                              struct poulsback_ws_image **out);
/* Byte backing for textures, WB or WC, without an image layout. Above POULSBACK_IMAGE_MAX_BYTES it
 * cannot be exported. */
int poulsback_ws_image_create_storage(struct poulsback_ws *ws, uint32_t bytes,
                                      enum poulsback_ws_placement placement,
                                      struct poulsback_ws_image **out);
/* A private sampler may share a WC BO with other images of the same page count. */
#define POULSBACK_SAMPLE_MAX (128u << 10)
uint64_t poulsback_ws_image_retained(const struct poulsback_ws_image *image);
bool poulsback_ws_packed(const struct poulsback_ws_image *image);
int poulsback_ws_pack_sample(struct poulsback_ws *ws, const void *data, uint32_t size,
                             uint32_t storage, struct poulsback_ws_image **out);
/* Whether LAYOUT is that of the mode shown now. */
bool poulsback_ws_scanout_matches(const struct poulsback_ws *ws,
                                  const struct poulsback_ws_layout *layout);
/* Whether LAYOUT has the size of a mode that a connected connector lists from its last probe,
 * though it may not be lit yet, or on a KMS fd that is no master (KWin's allocator fd) the cursor
 * plane's. Not on an empty lease; no probe is started. */
bool poulsback_ws_scanout_size_listed(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout);
/* The winsys was made on the current master's file and the layout is of the cursor plane's size. */
bool poulsback_ws_master_cursor_sized(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout);
/* The winsys was made on a primary node. */
bool poulsback_ws_has_kms(const struct poulsback_ws *ws);
/* The KMS cursor plane's size when the winsys was made on an empty lease (wlroots' allocator fd),
 * else 0 x 0. */
void poulsback_ws_lease_cursor_size(const struct poulsback_ws *ws, uint32_t *width,
                                    uint32_t *height);
/* A window image's scanout role at its creation (docs/internals/mesa/index.md#scanout-placement).
 * BGR32: the format is BGRX or BGRA. mode: of the display's layout, or of a listed size. lease:
 * made on an empty lease; cursor: at the lease's cursor size. master_cursor: none of these, at the
 * cursor plane's size on the master's file. */
struct poulsback_ws_scanout_role {
    bool mode, lease, cursor, master_cursor;
};
static inline struct poulsback_ws_scanout_role
poulsback_ws_scanout_role(const struct poulsback_ws *ws, const struct poulsback_ws_layout *layout,
                          bool bind_scanout, bool bind_shared, bool bgr32)
{
    struct poulsback_ws_scanout_role role;
    uint32_t cursor_width, cursor_height;
    poulsback_ws_lease_cursor_size(ws, &cursor_width, &cursor_height);
    role.lease =
        poulsback_scanout_lease_candidate(bind_scanout, bgr32, cursor_width, cursor_height);
    role.mode = (bind_scanout || bind_shared) && bgr32 &&
                (poulsback_ws_scanout_matches(ws, layout) ||
                 (bind_scanout && !role.lease && poulsback_ws_scanout_size_listed(ws, layout)));
    role.cursor = role.lease && layout->width == cursor_width && layout->height == cursor_height;
    role.master_cursor = bind_scanout && bgr32 && !role.mode && !role.lease &&
                         poulsback_ws_master_cursor_sized(ws, layout);
    return role;
}
/* fd is borrowed. Importing a BO again gives another reference to the same image; -EPROTO when the
 * layouts differ. */
int poulsback_ws_image_import(struct poulsback_ws *ws, int fd,
                              const struct poulsback_ws_layout *layout,
                              struct poulsback_ws_image **out);
/* fd is borrowed. Byte backing of at least BYTES, which the caller lays out (an imported video
 * plane). */
int poulsback_ws_image_import_storage(struct poulsback_ws *ws, int fd, uint64_t bytes,
                                      struct poulsback_ws_image **out);
int poulsback_ws_image_ref(struct poulsback_ws_image *image);
/* A failed final GEM_CLOSE is reported and keeps the reference for a retry. */
int poulsback_ws_image_unref(struct poulsback_ws_image *image);
/* -EOPNOTSUPP for byte backing. */
int poulsback_ws_image_info(struct poulsback_ws_image *image, struct poulsback_image_info *out);
int poulsback_ws_image_storage_info(struct poulsback_ws_image *,
                                    struct poulsback_ws_storage_info *);
/* For a frame that samples the image; the caller holds a reference until the submit. */
int poulsback_ws_image_gpu(struct poulsback_ws_image *image, uint32_t *handle, uint64_t *gpu_va);
/* The caller owns the CLOEXEC dma-buf fd. A mapped image refuses; one with running jobs does not,
 * so the caller waits for those its importer must see done. */
int poulsback_ws_image_export(struct poulsback_ws_image *image, int *fd);
/* A borrowed handle on the KMS fd: a scanout image's own, or an import made at the first request
 * for byte backing or a write-combined image, closed with the image. A write-back image refuses
 * with -EOPNOTSUPP, a mapped one with -EBUSY. KMS waits for the writers' fences of running jobs. */
int poulsback_ws_image_kms_handle(struct poulsback_ws_image *image, uint32_t *handle);
/* True until the image's jobs have been reaped. */
bool poulsback_ws_image_gpu_busy(struct poulsback_ws_image *image);
/* The caller's reference is the only one and the image is not mapped, so no unsubmitted frame
 * samples it. */
bool poulsback_ws_image_sole(struct poulsback_ws_image *image);
/* Whether the CPU reads the image's map slowly; true of imports too. */
bool poulsback_ws_image_write_combined(const struct poulsback_ws_image *image);
bool poulsback_ws_depth_gpu_busy(struct poulsback_ws_depth *);
/* Whether a submitted job uses the image, as of the last reap (poulsback_ws_completed). Unlike
 * poulsback_ws_image_gpu_busy it counts the jobs that sample it, and other clients' jobs on a
 * shared image. */
int poulsback_ws_image_jobs(struct poulsback_ws_image *image, bool *busy);
/* One CPU access at a time, after the jobs that it would race. -EBUSY while the image is mapped or
 * a job of this winsys renders to it or copies it. The access holds a reference until its end. */
int poulsback_ws_image_cpu_begin(struct poulsback_ws_image *image,
                                 enum poulsback_ws_cpu_access access, void **address,
                                 uint64_t *size);
void poulsback_ws_image_cpu_end(struct poulsback_ws_image *image);

/* Storage for poulsback_slab.h: GENERAL, write-back BOs. A failed free is reported, not
 * retried. */
void poulsback_ws_buffer_ops(struct poulsback_ws *, struct poulsback_slab_ops *out);

/* A render is one engine context. A job whose outcome is unknown or failed holds it: every later
 * submit returns its error, and its resources stay.
 *
 * RECLAIM and DATA as for poulsback_engine_create_reclaiming, called without the winsys' lock. */
int poulsback_ws_render_create(struct poulsback_ws *, void (*reclaim)(void *data), void *data,
                               struct poulsback_ws_render **);
/* Waits for every submitted frame. */
int poulsback_ws_render_destroy(struct poulsback_ws_render *);
int poulsback_ws_render_error(struct poulsback_ws_render *);
/* Allocates the records of the next submit (and copy) before the work is accepted. */
int poulsback_ws_render_publication_prepare(struct poulsback_ws_render *, bool copy);
/* -EXDEV for a render of another client, else the render's error or 0. */
int poulsback_ws_render_check_owner(struct poulsback_ws_render *, struct poulsback_ws *);
int poulsback_ws_depth_ref(struct poulsback_ws_depth *);
int poulsback_ws_depth_unref(struct poulsback_ws_depth *);
/* A failed creation with an unknown outcome (-EFAULT, -EIO) holds the render. Jobs load and store a
 * TILED depth's planes in 32x32 tiles (sgx535_zls_tiles.h) until a CPU map makes them linear for
 * good. FLOATS and FLOATS_STENCIL are those of a core with stencil_apart (sgx_frame_core.h),
 * without and with a stencil plane. */
enum poulsback_ws_depth_form {
    POULSBACK_WS_DEPTH_ROWS,
    POULSBACK_WS_DEPTH_TILED,
    POULSBACK_WS_DEPTH_FLOATS,
    POULSBACK_WS_DEPTH_FLOATS_STENCIL
};
int poulsback_ws_depth_create(struct poulsback_ws_render *, uint32_t width, uint32_t height,
                              enum poulsback_ws_depth_form, struct poulsback_ws_depth **);
bool poulsback_ws_depth_tiled(const struct poulsback_ws_depth *);
/* Pixels of the planes. */
struct poulsback_ws_box {
    uint32_t x, y, width, height;
};
/* The planes for the CPU, for a map of BOX that writes or only reads: D24S8 words, depth in the low
 * 24 bits, rows of *STRIDE bytes for the width rounded up to 32. -EBUSY while a job holds them or
 * they are mapped. Floats are converted into a copy, and back in BOX: a depth that the CPU leaves
 * as it is keeps its float, or a later EQUAL test would fail. While a kept job or an open chain
 * names the tiled planes, the map is a linear copy, of which only BOX is written back, and the
 * planes stay tiled. */
int poulsback_ws_depth_cpu_access(struct poulsback_ws_depth *, bool write,
                                  const struct poulsback_ws_box *box, void **address,
                                  uint32_t *stride);
/* Makes tiled planes linear for good, without waiting: -EBUSY while such a job or chain names them,
 * a job holds them or they are mapped. */
int poulsback_ws_depth_untile(struct poulsback_ws_depth *);
int poulsback_ws_depth_cpu_end(struct poulsback_ws_depth *);
int poulsback_ws_depth_gpu(struct poulsback_ws_depth *, uint32_t *handle, uint64_t *gpu_va);
/* Releases what completed jobs held; -EBUSY while one runs. A failed release is kept and retried by
 * the next reap. */
int poulsback_ws_render_reap(struct poulsback_ws_render *);
/* The render's context has noted a GPU loss: a later read of its other failed jobs, by any
 * context's reap, counts none. NULL: nothing. */
void poulsback_ws_render_loss_noted(struct poulsback_ws_render *);
/* The per-draw calls below are poulsback_engine.h's for the render's open frame. They take no lock,
 * so only the render's own context calls them. */
int poulsback_ws_render_draw(struct poulsback_ws_render *, const struct poulsback_frame_shape *,
                             const struct poulsback_frame_vertices *);
int poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const struct poulsback_frame_shape *,
                                 const struct poulsback_frame_gpu_draw *);
int poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t bytes, uint32_t alignment,
                               void **cpu, uint64_t *address, uint32_t *handle);
void poulsback_ws_render_sequence(struct poulsback_ws_render *, uint64_t *address,
                                  uint32_t *handle);
bool poulsback_ws_render_local_fits(struct poulsback_ws_render *, uint32_t vertex_stride,
                                    uint32_t fragment_stride);
int poulsback_ws_render_witness(struct poulsback_ws_render *, const char *name, uint32_t *address);
void poulsback_ws_render_witnesses_done(struct poulsback_ws_render *);
int poulsback_ws_render_local(struct poulsback_ws_render *, enum poulsback_local_stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address);
/* The number (poulsback_slab.h) that the open frame's job will get. */
uint64_t poulsback_ws_render_frame_sequence(struct poulsback_ws_render *);
/* Reaps every render's jobs and returns the highest number up to which all submitted jobs have
 * completed or never ran. Open frames do not count: they pin what they read. */
uint64_t poulsback_ws_completed(struct poulsback_ws *);
/* 0 before the open frame's first GPU draw. Only for the owning context. */
uint64_t poulsback_ws_render_open_frame(const struct poulsback_ws_render *);
/* Whether SEQUENCE is a frame not yet submitted or dropped. */
bool poulsback_ws_frame_open(struct poulsback_ws *, uint64_t sequence);
/* As poulsback_ws_completed, from the last reap: no system call, and it can only lag. */
uint64_t poulsback_ws_completed_seen(struct poulsback_ws *);
/* One fence for all jobs, of any process, that use a storage's BO: IMAGE's, else DEPTH's, else
 * BUFFER's on WS. *OUT is NULL when all have succeeded; a failed one is returned, so that its wait
 * reports the error. */
struct pipe_screen;
struct poulsback_slab_entry;
int poulsback_ws_storage_fence(struct poulsback_ws *, struct poulsback_ws_image *image,
                               struct poulsback_ws_depth *depth,
                               const struct poulsback_slab_entry *buffer,
                               struct pipe_fence_handle **out);
/* Waits without a deadline and drops FENCE. A failed fence is noted as a loss. */
int poulsback_ws_fence_wait(struct pipe_screen *, struct pipe_fence_handle *fence);
void poulsback_ws_render_discard(struct poulsback_ws_render *);
/* Waits for the context's submitted frames. */
int poulsback_ws_render_idle(struct poulsback_ws_render *);
/* What the context's frame uses. _clear drops the open frame's draws, for a clear of the whole
 * target and, with ZS, of depth or stencil. Without an engine everything counts as used. */
void poulsback_ws_render_frame_start(struct poulsback_ws_render *);
void poulsback_ws_render_clear(struct poulsback_ws_render *, bool zs);
void poulsback_ws_render_frame_use(struct poulsback_ws_render *, struct poulsback_frame_use *);
/* Whether the frame used depth or stencil since the last call or its start; _frame_use goes on
 * counting those uses. */
bool poulsback_ws_render_zs_taken(struct poulsback_ws_render *);
/* Until _retried, the frame's BO allocations may wait in the kernel
 * (poulsback_engine_wait_next). */
void poulsback_ws_render_retry(struct poulsback_ws_render *);
/* While NOWAIT, image and buffer creations ask for POULSBACK_BO_NO_WAIT: the domain first reaps
 * what Mesa keeps, and only its retry waits for other files' jobs. Under the resource domain's
 * lock. */
void poulsback_ws_creation_nowait(struct poulsback_ws *, bool nowait);
void poulsback_ws_render_retried(struct poulsback_ws_render *);
void poulsback_ws_render_utility(struct poulsback_ws_render *, bool utility);
bool poulsback_ws_render_utility_open(struct poulsback_ws_render *);
/* SAMPLED also loads the colour, through the slot's background object. */
int poulsback_ws_render_load(struct poulsback_ws_render *, bool sampled);
/* poulsback_frame_offset of the open frame. */
void poulsback_ws_render_offset(struct poulsback_ws_render *, const uint32_t words[3]);
uint32_t poulsback_ws_render_draws(struct poulsback_ws_render *);
/* Whether a refused flush left the render its frame: the job the engine keeps for a resubmission,
 * or an open frame with draws. Only for the owning context. */
bool poulsback_ws_render_frame_kept(const struct poulsback_ws_render *);
bool poulsback_ws_render_nostore_split(const struct poulsback_ws_render *);
bool poulsback_ws_render_has_2d(const struct poulsback_ws_render *);
int poulsback_ws_render_prepare(struct poulsback_ws_render *, const struct poulsback_frame_space *,
                                const struct poulsback_frame_prepare *, uint32_t count);
/* poulsback_engine_query: the slot's eight counts are valid once its frame's fence has
 * signalled. */
int poulsback_ws_render_query(struct poulsback_ws_render *, uint8_t mask, uint32_t slot);
void poulsback_ws_render_query_counts(struct poulsback_ws_render *, uint32_t slot,
                                      uint32_t counts[8]);
/* Where a frame renders in its target image. FORMAT is an enum poulsback_frame_target; the fields
 * without a comment are poulsback_engine_buffer's. */
struct poulsback_ws_target {
    /* bytes; stride 0 is the image's own */
    uint64_t offset;
    uint32_t stride;
    uint8_t format;
    bool twiddled;
    bool mixed;       /* a mixed framebuffer's frame, for the metrics */
    bool mixed_pitch; /* the attachments' widths differ: the depth keeps its own ZLS pitch */
    uint64_t span;    /* the bytes the view covers; 0 only for an image with a layout, to its end */
    uint32_t level_width, level_height;
    bool no_depth_load;
    bool no_depth_store;
    uint32_t region_width, region_height, region_x, region_y;
    bool zfree;
    bool mask_cut;
};
/* Submits the open frame, or with SPLIT a part of it (poulsback_engine_submit_split); the depth is
 * NULL without an attachment. On success *COMPLETION is an owned reference and *JOB_ID is not 0.
 * After publication NOT the frame is dropped, or kept if the refusal was for capacity; an unknown
 * outcome holds the render. *REJECTED: SUBMIT itself answered -EINVAL or -ENOENT, a client
 * error. */
int poulsback_ws_render_submit_engine(struct poulsback_ws_render *,
                                      struct poulsback_ws_image *target,
                                      const struct poulsback_ws_target *place,
                                      struct poulsback_ws_depth *, bool split,
                                      struct pipe_fence_handle **completion, uint64_t *job_id,
                                      enum poulsback_publication *publication, bool *rejected);
int poulsback_ws_render_split_ready(struct poulsback_ws_render *, const struct poulsback_ws_depth *,
                                    const struct poulsback_ws_target *place, bool stencil);
int poulsback_ws_render_mask_ready(struct poulsback_ws_render *, uint32_t width, uint32_t height);
/* A 2D-core copy between images of this client, or within one. The images stay referenced until the
 * job is reaped. Publication and completion are as for a frame. */
int poulsback_ws_render_copy(struct poulsback_ws_render *, struct poulsback_ws_image *dst,
                             struct poulsback_ws_image *src, const struct poulsback_engine_copy *,
                             struct pipe_fence_handle **completion,
                             enum poulsback_publication *publication);
/* A 32-bit view of byte backing, for a copy of all of it; SPAN bounds it. */
struct poulsback_ws_copy_view {
    uint32_t offset, stride, width, height;
    uint64_t span;
};
int poulsback_ws_render_copy_views(struct poulsback_ws_render *, struct poulsback_ws_image *dst,
                                   const struct poulsback_ws_copy_view *dst_view,
                                   struct poulsback_ws_image *src,
                                   const struct poulsback_ws_copy_view *src_view,
                                   struct pipe_fence_handle **completion,
                                   enum poulsback_publication *publication);
int poulsback_ws_render_draw_gpu_pair(struct poulsback_ws_render *,
                                      const struct poulsback_frame_shape *const shape[2],
                                      const struct poulsback_frame_gpu_draw draw[2]);

#endif
