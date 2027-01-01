// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_RESOURCE_H
#define POULSBACK_RESOURCE_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>
#include "sgx535_draw_mask.h"
#include "sgx535_use_encode.h"

struct pipe_box;
struct pipe_scissor_state;
struct pipe_screen;
struct pipe_context;
struct pipe_resource;
struct pipe_fence_handle;
/* One buffer's bound. Buffers use the GENERAL BO class, so the image limits do not apply; the
 * kernel's BO budget bounds their sum. */
#define POULSBACK_BUFFER_MAX_BYTES (64U * 1024U * 1024U)

/* The one writer of a volume whose slice is rendered through staging images
 * (docs/internals/mesa/resources.md#rendering-into-volume-slices). begin waits for another thread's
 * open transfer, as poulsback_resource_image_acquire does; from then on until end the volume keeps
 * its storage. access returns 0 without a writer, 1 when the caller is the writer, -EBUSY for
 * another one and -EIO for a held outcome. end drops the writer, after the volume's last job or
 * without one. With a scratch image the volume keeps its old texels until the copy, else (without a
 * 2D core) some of the slice's rows are new. A held writer stays. */
int poulsback_resource_slice_begin(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_access(struct pipe_resource *, struct pipe_context *);
void poulsback_resource_slice_hold(struct pipe_resource *, struct pipe_context *);
int poulsback_resource_slice_end(struct pipe_resource *, struct pipe_context *);

struct poulsback_resource_domain;
struct poulsback_ws_render;
struct poulsback_ws_image;
struct poulsback_ws_depth;
struct sgx535_texture_layout;

/* What a depth resource is, apart from the storage of its planes. */
#define POULSBACK_DEPTH_CAPTURE_D16 1u
#define POULSBACK_DEPTH_CAPTURE_D24S8 2u
/* the upper 8 bits have no API value and are not preserved */
#define POULSBACK_DEPTH_CAPTURE_D24X8 3u
struct poulsback_depth_capture_description {
    uint32_t format, width, height; /* format 0: no depth resource */
};
/* -EINVAL for a resource that is no depth attachment. The caller holds a reference. */
int poulsback_resource_depth_capture_description(struct pipe_resource *,
                                                 struct poulsback_depth_capture_description *out);
/* A reference to the depth resource's planes, which the caller drops with poulsback_ws_depth_unref.
 * The first use makes them: one D24S8 layout for Z16, Z24X8 and Z24S8, of which Z16 is a view that
 * a CPU map converts, or on a core with stencil_apart (sgx_frame_core.h) floats for all three. *OUT
 * must be NULL and stays so on failure. A refused allocation may be tried again; once RENDER is in
 * error the failure is kept, and every later call returns it. -EOPNOTSUPP for a wide window depth,
 * which has no planes. */
int poulsback_resource_depth_acquire(struct pipe_resource *, struct poulsback_ws_render *,
                                     struct poulsback_ws_depth **);
/* Whether the depth planes are tiled (POULSBACK_WS_DEPTH_TILED) or would be made so. The GPU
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
/* The core whose words the screen's textures, programs and frames need. */
enum sgx_use_core poulsback_resource_core(struct pipe_screen *);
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
/* With SEQUENCE (poulsback_ws_render_frame_sequence) the storage is busy until that job completes:
 * a CPU write of bytes that a job reads renames it or waits. 0 only looks. */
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
 * write-only map without a whole discard whose box is disjoint from the range or that names its
 * writes (POULSBACK_RESOURCE_MAP_FLUSHES); else it waits as _borrow does, or is -EBUSY. */
int poulsback_resource_buffer_fetch(struct pipe_resource *, uint64_t sequence, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out);
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes);
/* In the flags of a buffer that is written in parts between draws
 * (docs/internals/mesa/resources.md#buffers-written-in-parts), and how many of the screen's buffers
 * have it: while one has, a draw asks for each such buffer it fetches from, once, whether the bytes
 * [FETCH[0], FETCH[1]) are copied, so that no job reads the storage. 1: they are in OUT, which has
 * room for POULSBACK_COPIED_BYTES, as far as the buffer's BYTES go; 0: the draw reads the buffer.
 * It waits as poulsback_resource_buffer_fetch does. */
#define POULSBACK_RESOURCE_PARTS ((unsigned)PIPE_RESOURCE_FLAG_DRV_PRIV)
#define POULSBACK_COPIED_BYTES 1024u
const uint32_t *poulsback_resource_buffers_in_parts(struct pipe_screen *);
int poulsback_resource_buffer_copied(struct pipe_resource *, const uint64_t fetch[2], void *out,
                                     size_t *bytes);
/* The buffer's bytes as they lie now, for a copy that ends with the unlock and calls nothing of the
 * screen before. Without the lock, or a job that has the storage, another context may replace it
 * and give the old one away. */
const void *poulsback_resource_buffer_lock(struct pipe_resource *);
void poulsback_resource_buffer_unlock(struct pipe_resource *);
/* A buffer's unsynchronized map with USAGE, whose flushes name the bytes that it writes: its box may
 * be the whole buffer and says nothing. The program promises to write no byte that an earlier draw
 * reads, so such draws need not go first. With a discard the box itself may lose its bytes. */
#define POULSBACK_RESOURCE_MAP_FLUSHES(usage)                                                      \
    (((usage) & (PIPE_MAP_READ | PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DISCARD_WHOLE_RESOURCE |        \
                 PIPE_MAP_FLUSH_EXPLICIT)) == PIPE_MAP_FLUSH_EXPLICIT)
/* A reference to the resource's image, which the caller drops with poulsback_ws_image_unref. It
 * waits for another thread's open transfer; -EBUSY when this thread has one open, other than a
 * buffer's unsynchronized map whose flushes name its writes. */
struct sgx535_texture_layout;
int poulsback_resource_image_acquire(struct pipe_resource *, struct poulsback_ws_image **);
/* OFFSET: where the resource's texels start in the image (an imported video plane's; else 0). */
int poulsback_resource_image_acquire_at(struct pipe_resource *, struct poulsback_ws_image **,
                                        uint32_t *offset);
/* Counts the open frames and the jobs not yet submitted that write the resource's image. Each counts
 * from before it takes the image or its address, to load it or as the target, until its job is
 * submitted, whose fence shows the write from then on. No context gives the resource other storage
 * meanwhile: what the CPU wrote there would not be in the job's load, or its store would miss that
 * storage. Access is atomic. */
uint32_t *poulsback_resource_targets(struct pipe_resource *);
/* Whether IMAGE is the resource's current storage or its shadow. */
bool poulsback_resource_current_image(struct pipe_resource *, const struct poulsback_ws_image *);
/* Whether submitted jobs still use R's image, so that a write map would wait for them. */
bool poulsback_resource_sampled_pending(struct pipe_resource *);
/* Whether a write of BOX without a read replaces every texel of R. */
bool poulsback_resource_whole_write(const struct pipe_resource *, unsigned level, unsigned usage,
                                    const struct pipe_box *box);
/* Gives a private texture that jobs and open frames only read new storage of at most BUDGET bytes,
 * with the same bytes unless DISCARD (the write replaces them all). Holders of the old image keep
 * it. *CHARGED is the new storage's size. -EOPNOTSUPP when it may not be renamed. */
int poulsback_resource_texture_rename(struct pipe_resource *, uint64_t budget, bool discard,
                                      uint64_t *charged);
/* A context's pictures, counted from 1, and what the present one has moved. */
struct poulsback_texture_moves {
    uint32_t picture;
    bool pressure, pack;
    uint32_t sampled[256]; /* previous crowded job's handles, hints only */
    uint64_t bytes;
};
/* Before a draw reads a laid-out texture's own storage, or writes into it (TARGET): moves it, once
 * for each texture, with every byte to memory that the chip reaches without a snoop
 * (docs/internals/mesa/resources.md#write-combined-texture-memory). True: not now, as this is the
 * first picture that reads it, others have moved enough or a transfer, an open frame or a job writes
 * it; it asks again in the next picture. */
bool poulsback_resource_texture_move(struct pipe_resource *, struct poulsback_texture_moves *,
                                     bool target);
/* After a job that nearly filled its BO list: remembers what it sampled, and moves what the last
 * picture's such job sampled, too, into shared BOs. Once a picture. */
void poulsback_resource_pack_held(struct poulsback_texture_moves *, struct pipe_resource **,
                                  struct poulsback_ws_image **, uint32_t);
/* Gives back the storage that the screen keeps idle: what renamed textures keep for their next
 * rename, what buffers freed before their jobs ended, and empty slabs. Called before the one retry
 * of what the kernel refused for room. It waits for no job: a context waits for its own first. */
void poulsback_resource_reclaim(struct pipe_screen *);
/* For a write into a texture of which the open frame's HELD images include the shadow (at most
 * BUDGET bytes, in *CHARGED) but not the image: the shadow is given up, its holders keep it, and
 * the write goes into the image in place. -EOPNOTSUPP: rename the texture instead; any other error
 * is the domain's. */
int poulsback_resource_shadow_retire(struct pipe_resource *, struct poulsback_ws_image *const *held,
                                     uint32_t count, uint64_t budget, uint64_t *charged);
/* A twiddled copy of a texture in rows: a POT one of an NPOT stride chain, each level resampled, or
 * one of a one-level image or texture at its own size, with POT sides where the core needs them
 * (struct poulsback_texture_facts). *OUT is a reference the caller drops with
 * poulsback_ws_image_unref; *OUT_GEN changes with the shadow's storage. Texels written since the
 * last call are refreshed first, on the CPU. -EOPNOTSUPP: no shadow. -EAGAIN: no memory for one
 * now, as for the copies below. */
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
 * whole at the first call for another FRAME (the sampling context's open frame), and refreshes the
 * boxes written through transfers at the next call for the same one, once the jobs on the BO, any
 * process's, are done (implicit sync). */
int poulsback_resource_copy_acquire(struct pipe_resource *, uint64_t frame,
                                    struct sgx535_texture_layout *out_layout, uint64_t *out_gen,
                                    struct poulsback_ws_image **);
/* No shadow for the resource from now on. */
void poulsback_resource_shadow_disqualify(struct pipe_resource *);
/* The chip is about to draw into R, or to copy into much of it: a square
 * (poulsback_texture_drawn_square) turns from rows into the twiddled layout the first time, with its
 * texels. R may be NULL. */
void poulsback_resource_target(struct pipe_resource *);
/* How many textures of the process have changed their layout so. Nothing else of a texture tells it
 * for sure: its new or a later storage may have the address and handle that the rows had. */
extern uint32_t poulsback_resource_layouts;
bool poulsback_resource_shadow_disqualified(const struct pipe_resource *);
/* Levels written without a transfer, by GPU mipmap generation for one: their shadow is refreshed
 * before its next use. */
void poulsback_resource_shadow_dirty(struct pipe_resource *, unsigned first_level,
                                     unsigned last_level);
uint64_t poulsback_resource_serial(const struct pipe_resource *);
/* Counts a depth's writes, so that a context sees another's: the draws and clears of a wide
 * window's through any context's planes (docs/internals/mesa/frames.md#depth), else the submitted
 * frames that may have written it and the maps for writing, at their begin and their end. Access is
 * atomic. */
uint32_t *poulsback_resource_depth_writes(struct pipe_resource *);
/* What frames did with a depth buffer, for the swaps that leave its store out
 * (poulsback_context_swap_depth.c). Contexts that share a drawable take turns, as GL asks. */
struct poulsback_depth_history {
    uint32_t frame; /* the context's frame that CLEARED is of */
    /* one rectangle of depth and one of stencil that it cleared, every pixel of it */
    struct sgx535_rect cleared[2];
    bool window;  /* a swap has shown the window it belongs to */
    bool stencil; /* its stencil was cleared, tested or written */
    bool needed;  /* a frame, map or copy needed what an earlier frame had left in it */
};
struct poulsback_depth_history *poulsback_resource_depth_history(struct pipe_resource *);
/* The bounds of the damage region set on a window's back buffer (EGL_KHR_partial_update), from the
 * top left, half-open. FALSE: none, so the whole target may change. */
bool poulsback_resource_damage(const struct pipe_resource *, struct pipe_scissor_state *out);
int poulsback_resource_render_create(struct pipe_screen *, struct poulsback_ws_render **);
#endif
