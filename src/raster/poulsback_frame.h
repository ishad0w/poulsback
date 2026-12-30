// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer (docs/internals/mesa/frames.md#frame-writer): a frame's GPU words written per
 * draw from state built once.
 *
 * - Frame state, per (size, depth or none): clear and terminate programs, pixel event and the TA
 * stream's header and trailer. Each frame binds its own background object.
 * - A draw template, per draw state, with every address but the per-draw ones
 * resolved.
 * - Per draw: the post-VS vertices, the draw half of the vertex PDS and a 28-byte TA entry.
 * - Per GPU-shaded draw: its vertex and SECONDARY PDS programs, its constant block in the
 * stream and a 44-byte TA entry; vertex and index buffers are read in place.
 *
 * The constant words are the scene constructor's (sgx535_scene.h). The writer issues no ioctl:
 * buffers come from the caller's ops, and a frame ends in a SUBMIT description. Single-threaded,
 * like the context that owns it. */
#ifndef POULSBACK_FRAME_H
#define POULSBACK_FRAME_H
#include <stdbool.h>
#include <stdint.h>
#include "poulsback_exec_uapi.h"
#include "sgx535_draw_mask.h"
#include "sgx535_mesh.h"
#include "sgx535_pixel_pds.h"

/* Bounds the draw table only: the TA window below POULSBACK_FRAME_GPU_PDS is full before it is. A
 * batch holds what fits its buffers; the caller asks poulsback_frame_room before it appends
 * (docs/internals/mesa/frames.md#writer-limits). */
#define POULSBACK_FRAME_MAX_DRAWS 1536u
/* GPU draws, each with its own pixel state, that an empty batch's TA window always takes:
 * the most a caller collects for one preparation. */
#define POULSBACK_FRAME_WINDOW_DRAWS 1086u
/* A frame slot's buffers: the PDS words (TA stream, pixel event, frame objects' vertex PDS; GPU
 * draws' programs from POULSBACK_FRAME_GPU_PDS on) and the stream (CPU vertices, client arrays,
 * converted indices, constant blocks). */
#define POULSBACK_FRAME_PDS_BYTES 524288u
#define POULSBACK_FRAME_GPU_PDS 65536u
/* Upper bound for a regular slot; its allocation may be smaller. */
#define POULSBACK_FRAME_VERTEX_BYTES (4u << 20)
#define POULSBACK_FRAME_STREAM_STEP (512u << 10)
/* glDrawArrays' indices: 0, 1, ... in the writer's u16 sequence. */
#define POULSBACK_FRAME_SEQUENCE 65536u

/* The CPU's side of a CODE buffer that the kernel writes (BO_CODE_WRITE): MAP is ordinary memory
 * with the contents the buffer is to have, and the bytes [from, to) of it, whole instructions, are
 * not in the buffer yet. There is one per buffer, whatever copies of its poulsback_frame_bo exist;
 * while from < to it is on *LIST, the owner's buffers to write before the next job. */
struct poulsback_code {
    struct poulsback_code *next, **list;
    uint32_t handle, from, to;
    uint8_t *map;
};
/* A buffer at a fixed GPU address: CPU-mapped (write-combined), as shader code is on a kernel
 * without BO_CODE_WRITE, or with CODE its CPU side. */
struct poulsback_frame_bo {
    uint32_t handle;
    uint64_t gpu_va, size;
    uint8_t *map;
    struct poulsback_code *code;
};
/* Writes BYTES at OFFSET of BO, inside it. With BO's CODE only a change is written, and noted. */
void poulsback_frame_put(const struct poulsback_frame_bo *bo, uint64_t offset, const void *data,
                         uint32_t bytes);
struct poulsback_frame_bo_ops {
    void *data;
    int (*alloc)(void *data, uint32_t bo_class, uint64_t bytes, struct poulsback_frame_bo *out);
    void (*free)(void *data, struct poulsback_frame_bo *);
    /* Waits until no submitted job reads the writer's buffers. */
    int (*idle)(void *data);
};

/* A draw's state: a window-mesh request. Its uniform array is read during preparation only. */
typedef struct sgx535_depth_window_mesh_request poulsback_frame_shape;

/* The vertices of a draw without inputs that the CPU placed: COUNT clip positions, X, Y, Z and W
 * each. POULSBACK_SELFCHECK refuses one that is not finite. */
struct poulsback_frame_vertices {
    uint32_t count;
    const uint32_t *clip;
    /* ISP words of the draw's own (a clear object), as
     * poulsback_frame_fragment's; 0: the group's */
    uint32_t isp_groups;
    const uint32_t *isp;
    /* the target pixels the draw can write, for the frame's use (poulsback_frame_use); NULL: any */
    const struct sgx535_rect *cover;
};

/* A job of a split chain keeps its depth between jobs in a scratch buffer of F32Z planes, not in
 * the depth attachment, whose format rounds the values
 * (docs/internals/mesa/frames.md#split-chain-depth). Hypotheses: F32Z stores and loads back
 * exactly, and the stencil plane may follow the depth plane.
 *
 * The scratch is a BO of its own, not the depth, the target or a draw's: the depth plane at offset
 * 0 and, with STENCIL, the stencil plane after it, both at the attachment's row pitch
 * (poulsback_frame_scratch_bytes). STENCIL: set for every attachment with an S8 plane, clear for
 * Z24X8; without it the scratch has no stencil load or store and its stencil bases stay on the
 * attachment. LOAD_SCRATCH: this job loads what the previous one stored there. STORE_SCRATCH: this
 * job stores for the next. PITCH and ROWS: the attachment's pixels per row (a multiple of 32, as
 * the ZLS pitch) and rows. Every job of a chain renders the whole frame, so each finds the stencil
 * plane at the same offset. */
struct poulsback_frame_depth_chain {
    uint32_t scratch_handle;
    uint64_t scratch_size;
    uint32_t pitch, rows;
    bool stencil, load_scratch, store_scratch;
};

/* A target's form in memory: the PBE packs the tile's B8G8R8A8 pixel into it
 * (PIXELBE2S0 PACKMODE). The MONO forms are stride rows only: A8 is MONO8 of
 * the pixel's alpha (the final emit's sideband SRCSEL 0), R8 MONO8 of its red
 * and R8G8 MONO16 of red and green (the final emit with SRCSEL 1, an R8G8
 * target's epilogue keeps red in bits 7:0 and green in 15:8 of the tile). */
enum poulsback_frame_target {
    POULSBACK_FRAME_TARGET_B8G8R8A8,
    POULSBACK_FRAME_TARGET_R5G6B5,
    POULSBACK_FRAME_TARGET_A1R5G5B5,
    POULSBACK_FRAME_TARGET_A4R4G4B4,
    POULSBACK_FRAME_TARGET_A8,
    POULSBACK_FRAME_TARGET_R8,
    POULSBACK_FRAME_TARGET_R8G8,
};
/* A target or depth buffer of a frame; TWIDDLED: a target that is a twiddled texture level (sides
 * powers of two of 16 or more) at GPU_VA. */
struct poulsback_frame_buffer {
    uint32_t handle, stride;
    uint64_t gpu_va, size;
    bool twiddled;
    uint8_t format; /* a target's enum poulsback_frame_target; whoever makes the target sets it */
    bool no_depth_load;
    /* A depth buffer's: its job stores neither plane, its contents discarded (ZLSCTL without
     * its store bits, FORCEZSTORE among them). Of a chain's jobs only the last may set it. */
    bool no_depth_store;
    /* A depth buffer's: the kernel splits a job without store bits
     * (POULSBACK_BO_FEATURE_NOSTORE_SPLIT). Without it every job stores. */
    bool nostore_split;
    /* A depth buffer's: its planes are tiled (sgx535_zls_tiles.h): the job loads and stores
     * them so (ZLSCTL LOADTILED and STORETILED), a chain's scratch side too, so no job reads a
     * layout another wrote. */
    bool tiled;
    /* A depth buffer's: its job belongs to a split chain. NULL, or a chain that loads and
     * stores no scratch, is an ordinary job. */
    const struct poulsback_frame_depth_chain *chain;
    /* A target's: the frame's draws, clears and loads cover only this rectangle, whose top-left
     * pixel (REGION_X, REGION_Y) is a whole tile (0: the whole frame). poulsback_frame_end renders
     * just that part when the frame admits it, and the whole extent otherwise
     * (docs/internals/mesa/frames.md#region-frame-state). The caller sets none for a chain's
     * job or for a twiddled or non-BGRA8 target: only a POULSBACK_SELFCHECK build refuses those. */
    uint32_t region_width, region_height, region_x, region_y;
    /* A twiddled target's level when the frame covers only its top-left part (a mixed
     * framebuffer's area): the PBE's surface size and line stride and the span the frame may
     * write are the level's, its clip the frame's. 0: the frame's size. */
    uint32_t level_width, level_height;
};

/* SUBMIT's variable part: the BO list and both register tables. */
struct poulsback_frame_job {
    uint32_t width, height, bo_count, ta_count, raster_count;
    uint32_t stream_bytes; /* bytes consumed by this job in the slot's vertex stream */
    /* SUBMIT's continuation: the background that loads the target in the
     * renders after a partial render; 0 when the frame cannot provide one. */
    uint32_t continuation;
    /* SUBMIT's POULSBACK_SUBMIT_RASTER_ONLY: no TA registers (ta_count 0), no continuation; the
     * sampled background object draws the frame (poulsback_frame_gpu_draw's SAMPLE). */
    bool raster_only;
    /* A draw's vertex program samples a listed BO: SUBMIT without POULSBACK_SUBMIT_TA_NO_TEXTURES,
     * so its TA waits for the rasters ahead (which may write it). */
    bool ta_samples;
    /* SUBMIT's DRAW_MASK_CUT and draw-mask scratch (mask_bo, mask_stencil): set by the engine
     * after poulsback_frame_end, which does not write them. */
    bool mask_cut;
    uint32_t mask_bo, mask_stencil;
    struct poulsback_submit_bo bos[POULSBACK_SUBMIT_MAX_BOS];
    struct poulsback_submit_reg ta[POULSBACK_SUBMIT_MAX_REGS];
    struct poulsback_submit_reg raster[POULSBACK_SUBMIT_MAX_REGS];
};

struct poulsback_frame_writer;
int poulsback_frame_writer_create(const struct poulsback_frame_bo_ops *,
                                  struct poulsback_frame_writer **);
/* The caller has waited for every job of the writer. */
void poulsback_frame_writer_destroy(struct poulsback_frame_writer *);
/* Frees the states and program chunks of a writer with no open frame; its next frame makes them
 * again. Their jobs may still run (closing a BO waits for its jobs in the kernel). The CODE bytes
 * freed; 0 with a frame open. */
uint64_t poulsback_frame_writer_trim(struct poulsback_frame_writer *);

/* The program whose code is at OFFSET of the CODE buffer HANDLE: its id and in *INSTRUCTION the
 * instruction's number; 0 for one of the writer's own (clear, load, pixel event, emit). */
uint64_t poulsback_frame_program_at(const struct poulsback_frame_writer *, uint32_t handle,
                                    uint64_t offset, uint32_t *instruction);

/* Opens a frame into one frame slot's buffers (PDS class, POULSBACK_FRAME_PDS_BYTES;
 * GENERAL, up to POULSBACK_FRAME_VERTEX_BYTES), which no running job reads. Smaller buffers (at
 * least POULSBACK_FRAME_GPU_PDS of PDS) bound the frame by their sizes (poulsback_frame_room). */
void poulsback_frame_begin(struct poulsback_frame_writer *, const struct poulsback_frame_bo *pds,
                           const struct poulsback_frame_bo *vertices,
                           const struct poulsback_frame_bo *background_code,
                           const struct poulsback_frame_bo *background_object);
bool poulsback_frame_open(const struct poulsback_frame_writer *);
/* One draw of the open frame: an item of its last preparation (poulsback_frame_prepare) that no
 * draw took yet; any other is refused. A refused draw has used its item and changes nothing else of
 * the frame. */
int poulsback_frame_draw(struct poulsback_frame_writer *, const poulsback_frame_shape *,
                         const struct poulsback_frame_vertices *);
/* Bytes of a 32-bit depth buffer, both axes padded to 32. */
uint64_t poulsback_frame_depth_bytes(uint32_t width, uint32_t height);
/* Bytes of a split chain's scratch for a depth attachment with PITCH_PIXELS per row (at
 * least the frame width) and HEIGHT rows: the depth plane, whose size is also the
 * stencil plane's offset, and the stencil plane after it when STENCIL. Every ZLS base needs
 * one plane behind it (the kernel's poulsback_reg_zls_bytes). */
static inline uint64_t poulsback_frame_scratch_bytes(uint32_t pitch_pixels, uint32_t height,
                                                     bool stencil)
{
    return poulsback_frame_depth_bytes(pitch_pixels, height) * (stencil ? 2u : 1u);
}
/* The open frame's size and depth storage, once it has a draw. */
int poulsback_frame_extent(const struct poulsback_frame_writer *, uint32_t *width, uint32_t *height,
                           uint64_t *depth_bytes);
/* An ended job's ZLS pitch in pixels: its width, or its ZLSCTL extent's when wider. */
uint32_t poulsback_frame_job_zls_pitch(const struct poulsback_frame_job *);
/* Writes the frame's TA stream and per-frame words and describes its SUBMIT
 * into TARGET with DEPTH. The frame is closed either way. */
int poulsback_frame_end(struct poulsback_frame_writer *,
                        const struct poulsback_frame_buffer *target,
                        const struct poulsback_frame_buffer *depth, struct poulsback_frame_job *);
/* A GPU-shaded draw. Addresses lie in BOs the caller names: the writer lists
 * them in the frame's SUBMIT (POULSBACK_FRAME_EXTRA_BOS always available, plus unused template
 * arena places after the first draw when no template needs building: SUBMIT's places less
 * the frame's own, its continuation's two, the engine's query BO and its slot's witness BO). */
#define POULSBACK_FRAME_GPU_ELEMENTS 8u
#define POULSBACK_FRAME_VERTEX_TEXTURES 16u
#define POULSBACK_FRAME_EXTRA_BOS 92u
struct poulsback_frame_gpu_program {
    uint64_t id; /* nonzero, unique per program for the writer's life */
    const uint32_t *words;
    uint32_t instruction_count, temps;
    bool per_instance; /* Final vertex control flow can differ per input. */
    uint32_t samplers; /* the units it samples (bit u): its draw lists their BOs */
    bool uniform;      /* a draw's constants are its own literals and the bound uniforms alone */
};
/* What one atomic context operation asks of the frame: its draws, the stream bytes the caller takes
 * beside them, every alignment gap included, and places for BOs not yet allocated. The writer adds
 * what the draws themselves need. */
struct poulsback_frame_prepare;
struct poulsback_frame_gpu_draw;
struct poulsback_frame_space {
    const struct poulsback_frame_prepare *items;
    uint32_t item_count;
    uint32_t objects, stream_bytes, anonymous_bos;
};
struct poulsback_frame_prepare {
    const poulsback_frame_shape *shape;
    const struct poulsback_frame_gpu_draw *gpu; /* NULL: CPU vertices */
    uint32_t vertex_bytes, isp_groups;          /* CPU payload and optional own ISP record */
};
/* The one non-error result of a preparation: only this allows a batch boundary, never a negative
 * errno. */
#define POULSBACK_PREPARE_NO_FIT 1
/* Reserves state, templates and programs before any part of the operation is appended. The slot is
 * open; draw_count and stream cursors stay put. NO_FIT permits a boundary before the append; a
 * negative errno stops, the frame unchanged. The caller then draws the items in plan order, each
 * GPU item's fragment (its words, id and generation) and output selects unchanged since the plan:
 * an item that repeats the previous item's draw is charged no pixel state of its own. */
int poulsback_frame_prepare(struct poulsback_frame_writer *, const struct poulsback_frame_space *,
                            const struct poulsback_frame_prepare *, uint32_t count);
/* Changes nothing. An open frame's stream and GPU-draw PDS area are its buffers' (at most a frame
 * slot's); a closed frame is measured as in a frame slot's buffers, or with _in, as in buffers of
 * these sizes (false for an open frame). */
bool poulsback_frame_room(const struct poulsback_frame_writer *,
                          const struct poulsback_frame_space *);
bool poulsback_frame_room_in(const struct poulsback_frame_writer *,
                             const struct poulsback_frame_space *, uint64_t pds_bytes,
                             uint64_t vertex_bytes);
/* After NO_FIT in a regular slot, report the stream demand if it was the only limit.
 * Only an empty stream with no prepared work may be replaced. Zero means retry preparation. */
int poulsback_frame_stream_miss(struct poulsback_frame_writer *,
                                const struct poulsback_frame_space *,
                                struct poulsback_frame_bo *slot, uint32_t *need);
struct poulsback_frame_gpu_element {
    uint32_t handle;  /* the BO holding the data */
    uint64_t address; /* vertex 0's first dword: vertex I's at + I × stride */
    uint32_t dwords, stride;
};
/* A GPU draw's fragment program from the backend: its USE words, linked for the draw's state; its
 * iterations as DOUTI words in PA order (the writer marks the last issue; a colour from TC0, F32);
 * PRIMARY iterated dwords; the pixel SECONDARY block, sa0 first.
 * The writer sends the draw's pixel state in a TA state record after the group's, so the uniforms
 * are the draw's data, not its group's. */
#define POULSBACK_FRAME_FRAGMENT_ITERATIONS SGX535_PIXEL_PDS_MAX_ITERATIONS
#define POULSBACK_FRAME_FRAGMENT_TEXTURES 16u /* GL reports 8 (poulsback_screen.c) */
#define POULSBACK_FRAME_TCS 10u
struct poulsback_frame_fragment {
    uint64_t id; /* nonzero, unique per program for the writer's life, apart from the vertex ids */
    const uint32_t *words;
    /* 0: no pixel program, for a draw that writes no colour (no tag), then
     * without iterations or constants */
    uint32_t instruction_count, temps, phase2, primary;
    uint32_t iteration_count;
    uint32_t iteration[POULSBACK_FRAME_FRAGMENT_ITERATIONS];
    const uint32_t *constants;
    uint32_t constant_count;
    /* the draw's ISP state groups, sent with its pixel state: bit n of
     * ISP_GROUPS is group n of the TA state record (ISPA, ISPB, ISPC, BF-ISPA,
     * BF-ISPB, BF-ISPC), ISP[n] its word; 0: the group's */
    uint32_t isp_groups;
    uint32_t isp[6];
    /* non-dependent texture reads: bit k of TEXTURE_MASK marks iteration k,
     * TEXTURE[k] its DOUTT0-2; TEXTURE_BO the BOs the draw samples (dependent
     * reads' too), put in the frame's list */
    uint32_t texture_mask;
    uint32_t texture[POULSBACK_FRAME_FRAGMENT_ITERATIONS][3];
    uint32_t texture_bo_count;
    uint32_t texture_bo[POULSBACK_FRAME_FRAGMENT_TEXTURES];
    /* HAS_VIEWPORT: the draw's viewport, the MTE's words (Tx, Sx, Ty, Sy, Tz,
     * Sz), sent with its pixel state after the group's STATE (the window's);
     * a record past sixteen dwords goes as two state tasks */
    bool has_viewport;
    uint32_t viewport[6];
    /* changes whenever program state (including mode) or constants do: the
     * writer reuses the last draw's pixel state while it holds */
    uint32_t generation;
    uint32_t per_instance; /* shader task mode, part of the pixel-state identity */
    /* The program iterates COL0 from the vertex's BASE colour (V0) as one U8 dword: the draw's
     * colour, four dwords right after POSITION (the group's TC0, or the first of TC), goes out
     * as BASE (output selects bit 11, as EMGD's 0x08001800) and the texture coordinates follow */
    bool base;
};
struct sgx535_fs_variant;
/* The program's own fields. The caller supplies constants, iterations, textures and ISP state
 * before the preparation. */
void poulsback_frame_fragment_init(const struct sgx535_fs_variant *, uint64_t id,
                                   const uint32_t *constants, struct poulsback_frame_fragment *);
/* What a draw's pixels are when every one of them is the sample of one texture at the draw's
 * interpolated coordinates, written as sampled: the texture's DOUTT0-2 (DOUTT2 its address), and
 * the coordinates at the target's edges, U left, U right, V top, V bottom
 * (sgx535_background_sample_request). */
struct poulsback_frame_sample {
    uint32_t words[3];
    float uv[4];
};
struct poulsback_frame_gpu_draw {
    const struct poulsback_frame_gpu_program *program;
    /* NULL: the group's program, which interpolates its colour, a flat draw's too */
    const struct poulsback_frame_fragment *fragment;
    uint32_t element_count;
    struct poulsback_frame_gpu_element element[POULSBACK_FRAME_GPU_ELEMENTS];
    const uint32_t *constants; /* the SA block, sa0 first */
    uint32_t constant_count;
    /* 0, or what names CONSTANTS among PROGRAM's draws: the frame holds a repeated block once */
    uint32_t constants_serial;
    uint32_t index_handle; /* the BO holding the indices */
    uint64_t index_address;
    uint32_t count; /* indices: a triangle list, or a points or lines list */
    bool index32, color, flat;
    /* A POINTS list: its vertex ends with the point size, after the texture
     * coordinates (the output selects' point size, as EMGD's). */
    bool points;
    bool lines; /* a LINES list (strips and loops converted), width 1 */
    /* An EDGETRIS list (VDM type 5, polygon mode LINE or POINT): COUNT shorts, four per
     * triangle [i0 i1 i2 flags], flags bit 8 + k the edge from i_k to the next vertex visible
     * (0x0700 all three); 16-bit indices only. */
    bool edges;
    /* The texture coordinates after POSITION when they are not the group's
     * (TC0 of four with COLOR, else none): TC[t] components (1-4) for each of
     * TC_COUNT, a backend program's varyings; its state record selects them. */
    uint32_t tc_count;
    uint8_t tc[POULSBACK_FRAME_TCS];
    /* User clip planes: K packed dwords end the vertex, after the texture coordinates and
     * the point size (the program's clip dwords, in plane order); the output selects name
     * them as PLANE0..K-1. At most 8; needs FRAGMENT, whose record carries the selects. */
    uint8_t clip_planes;
    /* The BOs the vertex program samples (its units' images), once each: the TA reads them, so the
     * job must order after their writers and hold them until it ends. */
    uint32_t texture_bo_count;
    uint32_t texture_bo[POULSBACK_FRAME_VERTEX_TEXTURES];
    /* The target pixels the frame's draw mask leaves the draw, for the frame's use
     * (poulsback_frame_use); NULL: any. It counts only for a draw with viewport words of its own
     * (FRAGMENT's HAS_VIEWPORT): a region frame replaces the group's viewport. */
    const struct sgx535_rect *cover;
    /* Non-NULL: the draw covers the whole target with that sample (its texture among the
     * fragment's BOs). A frame of this one draw that began cleared, with no depth, a region or
     * a chain, ends as a raster-only job of the sampled background object
     * (docs/internals/mesa/frames.md#raster-only-utility-frames). */
    const struct poulsback_frame_sample *sample;
};
/* One GPU draw of the open frame (SHAPE as for poulsback_frame_draw, without vertices). -EOPNOTSUPP
 * also when the TA window, the PDS area, the code chunks or the BO list are full. A refusal leaves
 * the frame as it was. */
int poulsback_frame_draw_gpu(struct poulsback_frame_writer *, const poulsback_frame_shape *,
                             const struct poulsback_frame_gpu_draw *);
/* BYTES at ALIGNMENT in the open frame's stream, for a draw of this frame. */
int poulsback_frame_stream(struct poulsback_frame_writer *, uint32_t bytes, uint32_t alignment,
                           void **cpu, uint64_t *address, uint32_t *handle);
/* The u16 sequence 0, 1, ..., POULSBACK_FRAME_SEQUENCE - 1. */
void poulsback_frame_sequence(const struct poulsback_frame_writer *, uint64_t *address,
                              uint32_t *handle);
/* Drops the open frame's draws; it stays open (a full clear replaces them). */
void poulsback_frame_discard(struct poulsback_frame_writer *);
/* The open frame's render loads the depth and stencil its attachment stored:
 * it does not start with a full clear. A discard or the next frame ends it. */
void poulsback_frame_load(struct poulsback_frame_writer *, const struct poulsback_frame_bo *code,
                          const struct poulsback_frame_bo *object);
/* The open frame's continuation background (SUBMIT's `continuation`) goes to
 * these slot buffers (CODE and PARAMETER class, 4096 bytes, no running job
 * reads them) unless the frame has a sampled load, whose own background is its
 * continuation. Without this call such a frame has none. */
void poulsback_frame_continuation(struct poulsback_frame_writer *,
                                  const struct poulsback_frame_bo *code,
                                  const struct poulsback_frame_bo *object);
/* The open frame's draws (GPU draws and frame objects), 0 when none is open. */
uint32_t poulsback_frame_draws(const struct poulsback_frame_writer *);
/* What a frame's draws and clears use: the one record a caller sizes the frame's region from and
 * decides its depth and stencil by (docs/internals/mesa/frames.md#region-frames, #z-free-frames).
 * The writer adds every draw it appends. The caller starts it over (all zero) where its frame
 * starts and marks a clear that the frame carries without a draw, which may precede the first
 * append; begin, discard and end leave the record alone. */
struct poulsback_frame_use {
    /* the bounding box of the draws that named their cover, in target pixels; empty: none did */
    struct sgx535_rect box;
    /* the frame may write any pixel: a clear of the whole target, a draw without a cover, or a
     * GPU draw without viewport words of its own */
    bool whole;
    /* the frame reads or writes depth or stencil: a draw's ISP words (sgx535_isp_uses_zs; the
     * group's count as used) or a clear of either */
    bool zs;
    /* ZS was set when a caller asked for the uses until then (poulsback_ws_render_zs_taken) */
    bool zs_before;
    /* the frame may write depth or stencil: a draw's ISP words (sgx535_isp_writes_zs; the
     * group's count as writing), a GPU draw without fragment words, or a clear of either
     * (docs/internals/mesa/frames.md#unchanged-depth) */
    bool zs_written;
    bool bo_pressure; /* at least 85% of the available extra BOs are in use */
};
struct poulsback_frame_use *poulsback_frame_use(struct poulsback_frame_writer *);
/* Drops the open frame. */
void poulsback_frame_abort(struct poulsback_frame_writer *);
int poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *,
                                  const poulsback_frame_shape *const shape[2],
                                  const struct poulsback_frame_gpu_draw draw[2]);

#endif
