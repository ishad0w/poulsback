// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_RESOURCE_H
#define POULSBACK_RESOURCE_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>

struct pipe_scissor_state;
struct pipe_screen;
struct pipe_context;
struct pipe_resource;
struct pipe_fence_handle;
/* One buffer's bound. Buffers use the GENERAL BO class, so the image limits do not apply; the
 * kernel's BO budget bounds their sum. */
#define POULSBACK_BUFFER_MAX_BYTES (64U * 1024U * 1024U)

/* The one writer of a volume whose slice is rendered through staging images
 * (docs/internals/mesa/resources.md#rendering-into-volume-slices). access returns 0 without a
 * writer, 1 when the caller is the writer, -EBUSY for another one and -EIO for a held outcome.
 * cancel drops the writer without the copy into the volume, also after published parts, which write
 * only the staging and scratch images. It gives -EBUSY after an accepted slice of which nothing was
 * published. */
int poulsback_resource_slice_begin(struct pipe_resource *, struct pipe_context *,
                                   struct pipe_resource *staging, struct pipe_resource *scratch);
int poulsback_resource_slice_access(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_accept(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_cancel(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_published(struct pipe_resource *, struct pipe_context *,
                                       struct pipe_fence_handle *, bool confirmed);
int poulsback_resource_slice_raw_published(struct pipe_resource *, struct pipe_context *,
                                           struct pipe_fence_handle *, bool confirmed);
int poulsback_resource_slice_hold(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_finish(struct pipe_resource *, struct pipe_context *,
                                    struct pipe_fence_handle *, bool confirmed);

struct poulsback_resource_domain;
struct poulsback_ws_render;
struct poulsback_ws_image;
struct poulsback_ws_depth;
struct sgx535_texture_layout;

/* What a depth resource is, apart from the storage of its planes. */
#define POULSBACK_DEPTH_CAPTURE_VERSION 1u
#define POULSBACK_DEPTH_CAPTURE_D16 1u
#define POULSBACK_DEPTH_CAPTURE_D24S8 2u
/* the upper 8 bits have no API value and are not preserved */
#define POULSBACK_DEPTH_CAPTURE_D24X8 3u
struct poulsback_depth_capture_description {
    uint32_t version, format, width, height, samples, storage_samples;
};
/* -EINVAL for a resource that is no depth attachment. The caller holds a reference. */
int poulsback_resource_depth_capture_description(struct pipe_resource *,
                                                 struct poulsback_depth_capture_description *out);
/* A reference to the depth resource's planes, which the caller drops with poulsback_ws_depth_unref.
 * The first use makes them: one D24S8 layout for Z16, Z24X8 and Z24S8, of which Z16 is a view that
 * a CPU map converts. *OUT must be NULL and stays so on failure. A refused allocation may be tried
 * again; once RENDER is in error the failure is kept, and every later call returns it. -EOPNOTSUPP
 * for a wide window depth, which has no planes. */
int poulsback_resource_depth_acquire(struct pipe_resource *, struct poulsback_ws_render *,
                                     struct poulsback_ws_depth **);
/* Whether the depth planes are tiled (poulsback_ws_depth_create_tiled) or would be made so. The GPU
 * depth copy refuses a tiled source. */
bool poulsback_resource_depth_tiled(struct pipe_resource *);
/* For a use that reads the depth planes as rows: planes made later are linear. TRUE when tiled
 * planes exist; the caller then maps them once for the CPU (any texture_map), which detiles them in
 * place for good. */
bool poulsback_resource_depth_untile(struct pipe_resource *);
/* Which planes hold defined contents, for every context of the screen. */
enum {
    POULSBACK_ZS_VALID_DEPTH = 1u << 0,
    POULSBACK_ZS_VALID_STENCIL = 1u << 1,
};
uint8_t poulsback_resource_zs_valid_mask(struct pipe_resource *);
static inline bool poulsback_resource_zs_is_valid(struct pipe_resource *base)
{
    return (poulsback_resource_zs_valid_mask(base) &
            (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL)) ==
           (POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL);
}
void poulsback_resource_zs_set_valid(struct pipe_resource *, bool valid);
void poulsback_resource_zs_update_valid(struct pipe_resource *, uint8_t clear_mask,
                                        uint8_t set_mask);

/* Installs the resource callbacks on the screen and takes its winsys_priv. fd is borrowed. The
 * screen and its contexts must outlive the domain. */
int poulsback_resource_domain_create(struct pipe_screen *, int fd,
                                     struct poulsback_resource_domain **);
/* -EBUSY while resources or transfers remain. */
int poulsback_resource_domain_destroy(struct poulsback_resource_domain *);
int poulsback_resource_domain_error(struct poulsback_resource_domain *);
/* Buffer storage and upload counts for the metrics. FALSE, reading nothing, when another thread
 * holds the domain's lock: it never waits. */
struct poulsback_slab_stats;
bool poulsback_resource_buffer_counts(struct pipe_screen *, struct poulsback_slab_stats *);
/* Installs the context's map, copy and subdata callbacks. A buffer map refuses a range that
 * overlaps an open transfer of the buffer, unless both only read, a whole-resource discard beside
 * any transfer (-EBUSY both) and unsupported usage, PIPE_MAP_DIRECTLY among it (-EINVAL). A copy
 * refuses a buffer with an open transfer; it takes buffers only. A failure changes no bytes and is
 * kept as the domain's error. Which writes rename, wait or go in place:
 * docs/internals/mesa/resources.md#writes-to-busy-storage. A transfer of depth planes whose
 * CPU access could not end stays open, held. */
void poulsback_resource_context_init(struct pipe_context *);
/* -EINVAL for a laid-out texture, which has no one stride. */
int poulsback_resource_layout(struct pipe_resource *, uint32_t *stride, uint64_t *size);
/* One level and layer of an image: SPAN is one plane's stored bytes, FORMAT a pipe_format, LAYOUT
 * an sgx535_texture_type; PITCH is 0 when twiddled. No 3D slices and no imported video planes. A
 * failure leaves OUT unchanged. */
struct poulsback_resource_view {
    uint32_t width, height, pitch, format, layout, planes;
    uint64_t offset, span, plane_bytes;
    /* A padded NPOT cube's face (HW-TEX-005) lies in the top-left corner of a stored level of this
     * size, which is larger than WIDTH x HEIGHT; 0 x 0 for every other view. */
    uint32_t level_width, level_height;
};
int poulsback_resource_view_get(struct pipe_resource *, unsigned level, unsigned layer,
                                struct poulsback_resource_view *);
int poulsback_resource_storage_size(struct pipe_resource *, uint64_t *);
/* A texture in EMGD's layouts (poulsback_texture.h): its layout (OUT may be NULL); -ENOENT for any
 * other resource. */
int poulsback_resource_texture(struct pipe_resource *, struct sgx535_texture_layout *out);
/* A stage lease: BASE's owner renders a level through a staging image, and every other access waits
 * or refuses until stage_end. HOLD keeps the lease for good. stage_copy moves the level's face to
 * the staging image, or back with STORE; *HELD: a wait or an unmap left the outcome unknown. */
int poulsback_resource_stage_begin(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_stage_end(struct pipe_resource *, struct pipe_context *, bool hold);
int poulsback_resource_stage_copy(struct pipe_context *, struct pipe_resource *, unsigned level,
                                  unsigned layer, struct pipe_resource *, bool store, bool *held);
/* Makes the levels on the CPU, after the jobs that use the texture. FALSE for a resource or FORMAT
 * (a pipe_format) without such a filter, or after a failure. */
bool poulsback_resource_generate_mipmap(struct pipe_context *, struct pipe_resource *,
                                        unsigned format, unsigned base_level, unsigned last_level,
                                        unsigned first_layer, unsigned last_layer);
/* The lowest and highest of COUNT indices of SIZE bytes from START, kept from an earlier scan until
 * the buffer's next CPU write. A lookup gives the buffer's write count, and a scan is kept only if
 * no write came between. */
#define POULSBACK_INDEX_RANGES 8u
/* shorter ranges are scanned, which is cheaper than the lookup */
#define POULSBACK_INDEX_RANGE_MIN 256u
struct poulsback_index_range {
    uint32_t size, start, count, low, high;
};
bool poulsback_resource_index_range(struct pipe_resource *, struct poulsback_index_range *,
                                    uint32_t *writes);
void poulsback_resource_index_range_keep(struct pipe_resource *,
                                         const struct poulsback_index_range *, uint32_t writes);
/* For a cache of results computed from the buffer's bytes: *WRITES changes with every CPU write,
 * and the GPU only reads buffers. *SERIAL is never reused, so a cache without a reference keys on
 * it, not on the address. FALSE while a transfer maps the buffer, since it can change under the
 * same count. */
bool poulsback_resource_buffer_writes(struct pipe_resource *, uint64_t *serial, uint32_t *writes);
/* A new buffer's bytes for its creator to fill, all of them written from now on. -EINVAL once
 * anything has written or mapped the buffer. */
int poulsback_resource_buffer_initial(const struct pipe_context *, struct pipe_resource *,
                                      void **cpu, size_t *bytes);
/* The buffer's bytes become undefined (glBufferData without data, glInvalidateBufferData) and later
 * writes meet no reader queued before:
 * docs/internals/mesa/resources.md#invalidated-buffers. Nothing for another resource. */
void poulsback_resource_buffer_invalidate(struct pipe_context *, struct pipe_resource *);
/* The buffer's bytes for reading during the call. Another thread's transfer is waited for, up to
 * 2 s; -EBUSY past that, or at once for the caller's own. */
int poulsback_resource_buffer_borrow(struct pipe_resource *, const void **out, size_t *bytes);
/* Buffer storage for the open frame's job; CPU is valid during the draw only. */
struct poulsback_resource_gpu {
    uint32_t handle;
    uint64_t gpu_va;
    size_t bytes;
    const void *cpu;
};
/* With SEQUENCE (poulsback_ws_render_frame_sequence) the storage is busy until that job completes,
 * so that a CPU write renames it; 0 only looks. */
int poulsback_resource_buffer_get(struct pipe_resource *, uint64_t sequence,
                                  struct poulsback_resource_gpu *out);
static inline int poulsback_resource_buffer_peek(struct pipe_resource *r,
                                                 struct poulsback_resource_gpu *out)
{
    return poulsback_resource_buffer_get(r, 0, out);
}
static inline int poulsback_resource_buffer_gpu(struct pipe_resource *r, uint64_t sequence,
                                                struct poulsback_resource_gpu *out)
{
    return sequence ? poulsback_resource_buffer_get(r, sequence, out) : -EINVAL;
}
/* For a job whose result depends on the values in [OFFSET, OFFSET + BYTES), a direct index list:
 * the bytes count as written, so that a CPU write of them renames or waits, and never goes in place
 * under the queued job. */
int poulsback_resource_buffer_read(struct pipe_resource *, uint64_t sequence, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out);
/* As poulsback_resource_buffer_get and _borrow, for a vertex fetch that reads only [FIRST, END).
 * Beside open transfers it is served when each of them, of any context, is an unsynchronized
 * write-only map without a whole discard whose box is disjoint from the range; else it waits as
 * _borrow does, or is -EBUSY. A flush of part of a transfer does not shrink its box. */
int poulsback_resource_buffer_fetch(struct pipe_resource *, uint64_t sequence, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out);
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes);
int poulsback_resource_buffer_snapshot_range(struct pipe_resource *, size_t offset, size_t bytes,
                                             void **out);
/* A reference to the resource's image, which the caller drops with poulsback_ws_image_unref. It
 * waits for another thread's open transfer; -EBUSY when this thread has one open. */
struct sgx535_texture_layout;
struct winsys_handle;
/* Whether an import of T through H is a video plane. */
bool poulsback_resource_plane_import(const struct pipe_resource *t, const struct winsys_handle *h);
int poulsback_resource_image_acquire(struct pipe_resource *, struct poulsback_ws_image **);
/* OFFSET: where the resource's texels start in the image (an imported video plane's; else 0). */
int poulsback_resource_image_acquire_at(struct pipe_resource *, struct poulsback_ws_image **,
                                        uint32_t *offset);
/* Whether IMAGE is the resource's current storage or its shadow. */
bool poulsback_resource_current_image(struct pipe_resource *, const struct poulsback_ws_image *);
/* Whether submitted jobs still use R's image, so that a write map would wait for them. */
bool poulsback_resource_sampled_pending(struct pipe_resource *);
/* Gives a private texture that jobs and open frames only read new storage of at most BUDGET bytes,
 * with the same bytes unless DISCARD (the write replaces them all). Holders of the old image keep
 * it. *CHARGED is the new storage's size. -EOPNOTSUPP when it may not be renamed. */
int poulsback_resource_texture_rename(struct pipe_resource *, uint64_t budget, bool discard,
                                      uint64_t *charged);
/* Gives back the storage that renamed textures keep for their next rename: the owner of a retry
 * after a capacity refusal calls it first. */
void poulsback_resource_spares_drop(struct pipe_screen *);
/* For a write into a texture of which the open frame's HELD images include the shadow (at most
 * BUDGET bytes, in *CHARGED) but not the image: the shadow is given up, its holders keep it, and
 * the write goes into the image in place. -EOPNOTSUPP: rename the texture instead; any other error
 * is the domain's. */
int poulsback_resource_shadow_retire(struct pipe_resource *, struct poulsback_ws_image *const *held,
                                     uint32_t count, uint64_t budget, uint64_t *charged);
/* A POT copy of an NPOT stride chain, each level resampled, or of a one-level POT stride image or
 * texture. *OUT is a reference the caller drops with poulsback_ws_image_unref; *OUT_GEN changes
 * with the shadow's storage. Texels written since the last call are refreshed first, on the CPU.
 * -EOPNOTSUPP: no shadow. -EAGAIN: no memory for one now, as for the copies below. */
int poulsback_resource_pot_acquire(struct pipe_resource *, struct sgx535_texture_layout *out_layout,
                                   uint64_t *out_gen, struct poulsback_ws_image **);
/* The POT chain with each level copied unscaled into its level's top-left corner and its edge
 * repeated into the rest; reads scale their coordinates by N/P (SGX535_FS_APRON_CONTAINER). A
 * resource keeps one kind of shadow: -EOPNOTSUPP while it holds another, and for good once
 * poulsback_resource_pot_acquire took a container's storage. */
int poulsback_resource_container_acquire(struct pipe_resource *,
                                         struct sgx535_texture_layout *out_layout,
                                         uint64_t *out_gen, struct poulsback_ws_image **);
/* For a one-level 2D BGRA8 or BGRX8 stride image with a side not a power of two: a stride copy of
 * (w + 2) x (h + 2) texels whose one-texel border holds each edge's wrapped neighbours (GL REPEAT).
 * One that is rewritten too often is given up for good. */
int poulsback_resource_apron_acquire(struct pipe_resource *,
                                     struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                     struct poulsback_ws_image **);
/* For a one-level 2D BGRA8 or BGRX8 import, at most 2048 x 2048, whose pitch is not the stride
 * layout's: a copy at that layout's pitch, which ordinary texture words read. The CPU rebuilds it
 * whole at the first call for another FRAME (the sampling context's open frame) or after a write
 * through a transfer, once the jobs on the BO, any process's, are done (implicit sync). */
int poulsback_resource_copy_acquire(struct pipe_resource *, uint64_t frame,
                                    struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                    struct poulsback_ws_image **);
/* No shadow for the resource from now on. */
void poulsback_resource_shadow_disqualify(struct pipe_resource *);
/* Levels written without a transfer, by GPU mipmap generation for one: their shadow is refreshed
 * before its next use. */
void poulsback_resource_shadow_dirty(struct pipe_resource *, unsigned first_level,
                                     unsigned last_level);
uint64_t poulsback_resource_serial(const struct pipe_resource *);
/* Counts the draws and clears of a wide window depth through any context's planes, so that a
 * context sees another's writes (docs/internals/mesa/frames.md#depth). Access is atomic. */
uint32_t *poulsback_resource_wide_depth_writes(struct pipe_resource *);
/* The bounds of the damage region set on a window's back buffer (EGL_KHR_partial_update), from the
 * top left, half-open. FALSE: none, so the whole target may change. */
bool poulsback_resource_damage(const struct pipe_resource *, struct pipe_scissor_state *out);
int poulsback_resource_render_create(struct pipe_screen *, struct poulsback_ws_render **);
#endif
