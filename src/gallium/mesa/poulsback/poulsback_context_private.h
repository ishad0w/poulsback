// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the poulsback_context*.c and poulsback_vertex.c files share of a context. */
#ifndef POULSBACK_CONTEXT_PRIVATE_H
#define POULSBACK_CONTEXT_PRIVATE_H
#include "poulsback_context.h"
#include "nir.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "poulsback_engine.h"
#include "poulsback_fence.h"
#include "poulsback_fragment.h"
#include "poulsback_image.h"
#include "poulsback_lost.h"
#include "poulsback_metrics.h"
#include "poulsback_nir.h"
#include "poulsback_resource.h"
#include "poulsback_sampler.h"
#include "poulsback_scene_color.h"
#include "util/u_math.h"
#include "poulsback_selfcheck.h"
#include "poulsback_surface.h"
#include "poulsback_vertex.h"
#include "indices/u_indices.h"
#include "tgsi/tgsi_scan.h"
#include "util/format/u_format.h"
#include "util/u_framebuffer.h"
#include "util/list.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"
#include "util/os_time.h"
#include "poulsback_refuse.h"
#include "sgx535_draw_mask.h"
#include "sgx_frame_core.h"
#include "sgx535_loop_budget.h"
#include <errno.h>
#include <limits.h>

/* st gives a culled face the surviving face's mode; a face culled here has no fragments either
 * way. */
static inline bool poulsback_polygon_fill_only(const struct pipe_rasterizer_state *r)
{
    return (r->fill_front == PIPE_POLYGON_MODE_FILL && r->fill_back == PIPE_POLYGON_MODE_FILL) ||
           (r->cull_face == PIPE_FACE_FRONT && r->fill_back == PIPE_POLYGON_MODE_FILL) ||
           (r->cull_face == PIPE_FACE_BACK && r->fill_front == PIPE_POLYGON_MODE_FILL);
}
/* Whether GL's edge flags count in a draw of MODE: every edge of a strip's or a fan's is a boundary
 * (GL 2.1 2.6.2). */
static inline bool poulsback_edge_flags_apply(enum mesa_prim mode)
{
    return mode == MESA_PRIM_TRIANGLES || mode == MESA_PRIM_QUADS || mode == MESA_PRIM_POLYGON;
}
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PB_VERTEX_BUFFERS SGX535_VERTEX_INPUTS
static inline bool poulsback_rect_holds(const struct sgx535_rect *out, const struct sgx535_rect *in)
{
    return in->x0 >= out->x0 && in->y0 >= out->y0 && in->x1 <= out->x1 && in->y1 <= out->y1;
}
/* The pixels of a target that S holds, NULL: all. */
static inline struct sgx535_rect poulsback_scissor_rect(const struct pipe_scissor_state *s,
                                                        uint32_t width, uint32_t height)
{
    if (!s)
        return (struct sgx535_rect){0, 0, (int32_t)width, (int32_t)height};
    return (struct sgx535_rect){(int32_t)MIN2(s->minx, width), (int32_t)MIN2(s->miny, height),
                                (int32_t)MIN2(s->maxx, width), (int32_t)MIN2(s->maxy, height)};
}
/* Texts by their hash, each named once; full, it takes and names no more. */
struct poulsback_reasons {
    uint32_t hash[16];
    unsigned count;
};
/* A CSO: one reference of its creator, one per binding or draw that uses it. */
enum state_kind { RASTER, BLEND, DEPTH, ELEMENTS, VS, FS, STATE_KINDS };
#define POULSBACK_FOLD_SLOTS 12u /* the uniform-value variants a program keeps */
#define POULSBACK_FOLD_NOTES 128u
/* the programs of a state that are made again for constants (room_make) */
enum { ROOM_BOUND, ROOM_UNGUARDED, ROOM_POLYGONS, ROOM_LINES, ROOM_SPRITE, ROOMS };
/* A program made again with more constant words left (room_make): the TRIES made, and of the first
 * program and the last one the one that is not in place, NULL once a later one has drawn. ON: a
 * later one is in place for the open call, with the first one's PROJ_MASK kept here. */
struct poulsback_room {
    struct poulsback_fragment *other;
    uint8_t tries, proj_mask;
    bool on;
};
struct state {
    struct list_head link; /* in the context's states */
    struct poulsback_context *owner;
    enum state_kind kind;
    unsigned refs;
    bool caller;
    uint64_t made; /* its number among the context's, from 1; 0: a copy for one draw */
    union {
        struct pipe_rasterizer_state raster;
        struct pipe_blend_state blend;
        struct pipe_depth_stencil_alpha_state depth;
        struct {
            unsigned count;
            struct pipe_vertex_element element[PIPE_MAX_ATTRIBS];
            uint8_t components[PIPE_MAX_ATTRIBS]; /* poulsback_vertex_element's */
            uint8_t bytes[PIPE_MAX_ATTRIBS];
            uint32_t unorm8; /* the elements of unsigned normalized bytes */
        } ve;
        struct {
            struct poulsback_vertex_shader *gpu; /* NULL: refused, its draws are skipped */
            char refusal[96];                    /* when GPU is NULL: the backend's reason */
            /* Of a program whose colours share inputs with other outputs: its shader, and the
             * program that splits them, made of it at the first draw that needs it (SPLIT_TRIED).
             * SPLIT NULL: refused, GPU draws. */
            nir_shader *nir;
            struct poulsback_vertex_shader *split;
            bool split_tried;
            /* of a program made for one draw: the bound program's GPU */
            const struct poulsback_vertex_shader *origin;
        } vs;
        struct {
            nir_shader *nir;
            bool solid;
            /* the program's backend form, or NULL */
            struct poulsback_fragment *backend;
            /* REFUSED: at creation (REFUSAL why), without BACKEND; only variants for its uniforms'
             * values draw, if it has FOLDS. SKIPPED: the reasons that a line on stderr named for
             * its draws. */
            bool refused;
            char refusal[64];
            struct poulsback_reasons skipped;
            /* the program with GL_POLYGON_STIPPLE's discard and with GL_LINE_STIPPLE's (1), made at
             * the first draw that needs it (TRIED); NULL with REFUSAL. Both read the pattern on
             * STIPPLE_UNIT. */
            struct {
                struct poulsback_fragment *fragment;
                bool tried;
                char refusal[64];
            } stipple[2];
            uint8_t stipple_unit;
            struct poulsback_room room[ROOMS]; /* of BACKEND, UNGUARDED, STIPPLE and SPRITE */
            /* the program with GL_COORD_REPLACE's reads for the units of SPRITE_MASK, or with a
             * smooth point's edge (0: none made yet); NULL with SPRITE_REFUSAL */
            struct poulsback_fragment *sprite;
            uint16_t sprite_mask;
            char sprite_refusal[64];
            /* Variants without the texture projector of units whose bound TEXk.w is known to be
             * 1.0. */
            struct {
                struct poulsback_fragment *fragment;
                uint8_t mask;
                bool tried;
            } unproj[4];
            uint8_t proj_mask;
            uint16_t sprite_units; /* poulsback_nir_sprite_units */
            uint8_t unproj_next;
            /* the program without an if round its per-pixel loops, for the draws that test alpha or
             * write stencil, made at the first of them (TRIED); NULL: refused */
            struct poulsback_fragment *unguarded;
            bool unguarded_tried;
            /* a form of the program has such an if (poulsback_fragment_guarded) */
            bool guarded;
            /* Uniform-value variants (docs/internals/mesa/draw-state.md#uniform-value-variants):
             * the FOLDS dwords that key them, the FOLD_HELD cached variants (FRAGMENT NULL:
             * not made, or refused at a draw that the program drew: the program draws, where it is
             * not refused), the compile budget (FOLD_FRAME: the context's FRAMES at the last
             * compile, 0: none), and FOLD_CURRENT, set only while a draw is prepared. */
            struct sgx535_fs_fold fold[SGX535_FS_FOLDS];
            uint8_t folds, fold_held, fold_last, fold_spent;
            struct {
                uint32_t key[SGX535_FS_FOLDS];
                struct poulsback_fragment *fragment;
                uint64_t used;
                struct poulsback_room room;
                /* it had too few constant words for a draw that the program drew, and the program
                 * draws first */
                bool aside;
            } fold_slot[POULSBACK_FOLD_SLOTS];
            uint64_t fold_uses, fold_refill, fold_frame;
            struct poulsback_fragment *fold_current;
            /* Coordinates of their own (docs/internals/mesa/resources.md#coordinates-of-their-own):
             * the last two unit groupings' variants (FRAGMENT NULL: refused, the program draws) and
             * TWIN_CURRENT, set only while a draw is prepared. */
            struct {
                uint8_t group[SGX535_FS_MAX_SAMPLERS];
                struct poulsback_fragment *fragment;
                /* the vertex program that does not link with its coordinates */
                const struct poulsback_vertex_shader *refused_vs;
                bool used;
            } twin[2];
            uint8_t twin_next;
            struct poulsback_fragment *twin_current;
        } fs;
    } u;
};
#define POULSBACK_CONTEXT_FRAME_TEXTURES 160u
#define POULSBACK_CONTEXT_FRAME_HOLDS 512u /* a power of two */
/* every unit of both stages, and the target's loads */
#define POULSBACK_OPERATION_TEXTURES (2u * SGX535_FS_MAX_SAMPLERS + 2u)
struct poulsback_texture_capture {
    uint32_t count;
    struct pipe_resource *resource[POULSBACK_OPERATION_TEXTURES];
    struct poulsback_ws_image *image[POULSBACK_OPERATION_TEXTURES];
    struct poulsback_ws_depth *depth[POULSBACK_OPERATION_TEXTURES];
    bool shadow[POULSBACK_OPERATION_TEXTURES]; /* the image is the resource's POT or apron copy */
    uint64_t shadow_gen[POULSBACK_OPERATION_TEXTURES];
    /* memory for the resource's copy was refused: the form serves this frame */
    bool no_memory;
    bool move_due; /* the last texture's words are for this picture alone, as below */
};
/* Whether B is an NPOT one-level 2D BGRA8 or BGRX8 stride image under REPEAT and LINEAR, or two
 * filters of which the LOD clamps leave LINEAR, which a draw that stays inside the texel-centre box
 * reads without its apron copy or USE (docs/internals/mesa/resources.md#npot-repeat-inside-the-box);
 * its size into *WIDTH and *HEIGHT. False where the unit wraps B's shadow at its own size. */
bool poulsback_context_box_texture(const struct poulsback_sampler_binding *b, uint32_t *width,
                                   uint32_t *height);
/* That image, or level 0 of a texture of an 8-bit format of
 * docs/internals/mesa/resources.md#npot-textures-corrected, in rows or in tiles, under CLAMP_TO_EDGE
 * with an NPOT axis: the unit filters it LINEAR, the one that the LOD clamps leave of two in a
 * fragment read, on the coordinate as given. */
bool poulsback_context_bias_texture(const struct poulsback_sampler_binding *b, uint32_t *width,
                                    uint32_t *height);
/* The one-level BGRA8 or BGRX8 image under CLAMP_TO_EDGE and the same filters at any size, POT ones
 * too. */
bool poulsback_context_stride_bias_texture(const struct poulsback_sampler_binding *b,
                                           uint32_t *width, uint32_t *height);
/* The kept form of B's texture when it is a container whose axes each clamp, wrap in the unit or
 * REPEAT in USE, read at the unit's LOD; else NULL. A draw that stays within one period of the last
 * kind reads it without USE (docs/internals/mesa/resources.md#npot-chain-within-one-period). */
const struct poulsback_fragment_texture *
poulsback_context_container_kept(const struct poulsback_context *,
                                 const struct poulsback_sampler_binding *b);
/* Makes such a T the unit's own read at coordinates that the vertex program scaled. False: T is no
 * container. */
bool poulsback_context_container_direct(struct poulsback_fragment_texture *t);
/* Appends the images of the units of MASK of STAGE to the capture, whose count the caller has set
 * to 0; the capture owns them until it is adopted whole (operation_commit, texture_capture_adopt)
 * or released.
 * BOX_UNITS: the fragment units read inside their texel-centre box. -EOPNOTSUPP sets the
 * refusal. */
int poulsback_context_textures_capture(struct poulsback_context *, mesa_shader_stage stage,
                                       uint32_t mask, uint32_t box_units,
                                       struct poulsback_fragment_texture *, const char **refusal,
                                       struct poulsback_texture_capture *);
int poulsback_context_stipple_capture(struct poulsback_context *,
                                      struct poulsback_fragment_texture *, const char **refusal,
                                      struct poulsback_texture_capture *);
int poulsback_context_target_texture_capture(struct poulsback_context *,
                                             struct poulsback_fragment_texture *,
                                             const char **refusal,
                                             struct poulsback_texture_capture *);
bool poulsback_context_texture_capture_room(const struct poulsback_context *,
                                            const struct poulsback_texture_capture *);
int poulsback_context_texture_capture_adopt(struct poulsback_context *,
                                            struct poulsback_texture_capture *);
int poulsback_context_texture_capture_release(struct poulsback_texture_capture *);
/* Appends HELD's images to the capture with references of their own. */
int poulsback_context_texture_capture_share(struct poulsback_texture_capture *,
                                            const struct poulsback_texture_capture *held);
struct poulsback_rect_object {
    struct poulsback_frame_shape shape;
    struct sgx535_rect rect;
    float z;
    uint32_t colour[4], isp[3], isp_groups;
    /* a draw-mask object (sgx535_draw_mask.h) or a polygon offset's: it sets the ISP's per-pixel
     * mask or its offset alone and adds nothing to the frame's use */
    bool mask, offset;
};
/* What a draw wants of the objects before it, beside its mask. */
enum { POULSBACK_WANTS_STENCIL = 1, POULSBACK_WANTS_OFFSET = 2 };
#define POULSBACK_PLAN_OFFSET 0x80u
struct poulsback_object_plan {
    /* a mask change, or the four of a stencil set-up under a cut: the mask set, the stencil, a cut;
     * and an offset */
    struct poulsback_rect_object object[SGX535_MASK_OBJECTS + 1u];
    uint32_t count;
    bool mask_cut, stencil_ready, stencil_dirty;
    uint8_t stencil_value;
    /* object_plan_mask's changes, counted when emitted, and POULSBACK_PLAN_OFFSET */
    uint8_t changes;
    struct sgx535_rect mask, mask_box;        /* the box only with a change of the mask */
    uint32_t offset[SGX545_ISP_OFFSET_WORDS]; /* only with POULSBACK_PLAN_OFFSET */
    /* the draw's pixel mask, the whole target included: its cover in the frame's use
     * (poulsback_frame_gpu_draw) */
    struct sgx535_rect cover;
};
/* WANTS: POULSBACK_WANTS_ bits. */
int poulsback_context_objects_draw_prepare(struct poulsback_context *, uint8_t wants, bool scissor,
                                           bool loaded, struct poulsback_object_plan *);
/* Whether a draw's pixel mask (the viewport, and the scissor when SCISSOR) is smaller than the
 * target. */
bool poulsback_context_draw_mask_cut(const struct poulsback_context *, bool scissor);
/* The bound state's draw mask (viewport and scissor inside the target, a band's rows when banded),
 * and its pixels. For wide points and lines range_draw has grown the viewport. */
void poulsback_context_draw_mask(const struct poulsback_context *, struct sgx535_rect *);
uint64_t poulsback_context_draw_pixels(const struct poulsback_context *);
int poulsback_context_full_clear_objects(struct poulsback_context *, const union pipe_color_union *,
                                         double depth);
int poulsback_context_initial_clear_objects(struct poulsback_context *, unsigned buffers,
                                            uint8_t stencil_mask, const union pipe_color_union *,
                                            double depth, unsigned stencil);
int poulsback_context_objects_emit(struct poulsback_context *,
                                   const struct poulsback_object_plan *);
enum poulsback_attachment_action {
    POULSBACK_ATTACHMENT_DISCARD,
    POULSBACK_ATTACHMENT_LOAD,
    POULSBACK_ATTACHMENT_CLEAR
};
struct poulsback_attachment_plan {
    enum poulsback_attachment_action color, depth, stencil;
    uint32_t store_mask, packed_color;
    double clear_depth;
    uint8_t clear_stencil;
};
/* How a frame's first operation loads its target. NEEDED: the frame is neither cleared nor loaded
 * yet. SAMPLED: by the background object, else by a load draw. COVERED: the first draw writes every
 * pixel (docs/internals/mesa/frames.md#covering-first-draw). SHAPE, GPU and VERTICES are the load
 * draw's, unset without one. */
struct poulsback_load_plan {
    bool needed, sampled, no_color_load, covered;
    struct poulsback_frame_shape shape;
    struct poulsback_frame_gpu_draw gpu;
    float vertices[6][6];
};
int poulsback_context_load_prepare(struct poulsback_context *, struct poulsback_texture_capture *,
                                   bool cover, struct poulsback_load_plan *);
int poulsback_context_load_commit(struct poulsback_context *, const struct poulsback_load_plan *);
int poulsback_context_load_begin(struct poulsback_context *, struct poulsback_texture_capture *,
                                 bool cover, struct poulsback_load_plan *);
int poulsback_context_batch_continue(struct poulsback_context *, unsigned attempt);
/* The errors of an operation that had no room and appended nothing: the caller reclaims, retries,
 * splits, then skips it (docs/internals/mesa/frames.md#capacity-reclaim-and-split). Only a device
 * error or unknown GPU state stops the context. */
static inline bool poulsback_context_capacity(int e)
{
    return e == -ENOSPC || e == -ENOMEM || e == -E2BIG || e == POULSBACK_PREPARE_NO_FIT;
}
/* A job that holds work is over its budget when COST would pass LIMIT: the frame splits before that
 * draw (docs/internals/compiler/index.md#splits-and-depth-precision). */
static inline bool poulsback_loop_job_over(uint64_t job, uint64_t cost, uint64_t limit)
{
    return job && job + cost > limit;
}
/* The charge of a draw whose UNITS of TEXTURES hold a mip-filtered padded volume, else 0: PIXELS
 * times its faces' instructions (BACK 0 without a polygon pair) times 11/4, SGX535_LOOP_RATE over
 * that read's rate on GMA 500
 * (docs/internals/compiler/index.md#mip-filtered-padded-volume-reads). */
static inline uint64_t poulsback_volume_mip_cost(const struct poulsback_fragment_texture *textures,
                                                 uint32_t units, uint64_t pixels, uint32_t front,
                                                 uint32_t back)
{
    bool mip = false;
    for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        mip |= (units >> u & 1u) && textures[u].form.padded_volume == SGX535_FS_VOLUME_MIP;
    return mip ? pixels * ((uint64_t)front + back) * 11u / 4u : 0;
}
/* Whether that charge with the draw's LOOPS passes one draw's budget. */
static inline bool poulsback_volume_mip_refused(uint64_t loops, uint64_t volume)
{
    return volume && (volume > SGX535_LOOP_BUDGET || loops > SGX535_LOOP_BUDGET - volume);
}
enum poulsback_capacity {
    CAPACITY_RECLAIM,
    CAPACITY_SPLIT,
    CAPACITY_SKIP,
    CAPACITY_DROP,
    CAPACITY_LOOP, /* a job started early by the loop budget */
    CAPACITY_KINDS
};
/* Submits the open frame, waits for the context's last job and has the screen give back what it
 * keeps idle (poulsback_resource_reclaim). Zero when a retry may find room; after a failed job
 * nothing is given back. */
int poulsback_context_reclaim(struct poulsback_context *);
/* A frame dropped with refusal E: counted, named once per context. */
void poulsback_context_frame_dropped(struct poulsback_context *, int e);
/* Ends an open split chain without its last part: the attachment keeps the planes from before the
 * chain (chain_depth). */
void poulsback_context_chain_given_up(struct poulsback_context *);
/* Appends the load and the helper objects. The frame takes over the capture's textures; NULL: the
 * caller lets it take them later. */
int poulsback_context_operation_commit(struct poulsback_context *,
                                       struct poulsback_texture_capture *,
                                       const struct poulsback_load_plan *,
                                       const struct poulsback_object_plan *);
int poulsback_context_operation_prepare(struct poulsback_context *,
                                        const struct poulsback_load_plan *,
                                        const struct poulsback_object_plan *,
                                        const struct poulsback_frame_prepare *,
                                        uint32_t stream_bytes, uint32_t anonymous_bos);
int poulsback_context_operation_prepare_pair(struct poulsback_context *,
                                             const struct poulsback_load_plan *,
                                             const struct poulsback_object_plan *,
                                             const struct poulsback_frame_prepare foreground[2],
                                             uint32_t stream_bytes, uint32_t anonymous_bos);
/* The flat cache: per draw shape whose colour inputs may differ within a primitive, the scan's
 * verdict and, from the shape's second draw on, its canonical list and gathered rows
 * (docs/internals/mesa/draw-state.md#constants-flat-shading-and-ownership). A key names buffers by
 * serial and write count and holds no reference: a deleted buffer's entries are only given up
 * later. A miss drops every entry that names one of its buffers at another count. */
#define POULSBACK_FLAT_ENTRIES 64u
#define POULSBACK_FLAT_SCAN 64u /* the rows compared in every draw, without an entry */
#define POULSBACK_FLAT_ROW_BYTES (8u << 20)
#define POULSBACK_FLAT_CANONICAL_BYTES (4u << 20)
struct poulsback_flat_key {
    uint64_t hash;
    uint32_t mode, index_size, start, count, elements, buffers;
    uint32_t inputs, shared; /* the colours' own, and a split draw's others (0: no split draw) */
    int32_t bias;
    bool first;
    uint64_t index_serial; /* 0: no index buffer */
    uint32_t index_writes;
    struct {
        uint64_t serial; /* 0: no element reads the slot */
        uint32_t writes, offset;
    } buffer[PB_VERTEX_BUFFERS];
    struct {
        uint32_t offset, stride, divisor, format;
        uint8_t buffer, bytes;
    } element[SGX535_VERTEX_INPUTS];
};
/* Every row lies in the box from LOW to HIGH and in the ball of RADIUS about its centre. */
struct poulsback_flat_bounds {
    float low[4], high[4], radius;
};
struct poulsback_flat_entry {
    struct poulsback_flat_key key;
    uint64_t used; /* the cache clock at its last lookup */
    uint32_t hits;
    /* Once SCANNED: 0, every colour input is equal within each primitive; else the provoking mask,
     * with CANONICAL and ROWS once kept. */
    uint32_t provoking;
    bool scanned;
    int bounded; /* the position's input + 1 whose rows BOUNDS holds; 0: not yet */
    struct poulsback_flat_bounds bounds;
    uint32_t *canonical;
    uint64_t canonical_bytes;
    struct pipe_resource *rows;
    uint64_t row_bytes;
};
struct poulsback_flat_cache {
    struct poulsback_flat_entry entry[POULSBACK_FLAT_ENTRIES];
    uint32_t count;
    uint64_t clock, row_bytes, canonical_bytes;
};
void poulsback_vertex_flat_release(struct poulsback_flat_cache *);
struct poulsback_index_plan {
    const void *indices;
    uint32_t *canonical;    /* owned by the parent plan; a slice borrows it */
    void *snapshot;         /* owned: a robust context's copy, which INDICES then points at */
    const uint32_t *gather; /* borrowed: a slice's original source rows */
    struct pipe_resource *resource;
    u_generate_func generate;
    u_translate_func translate;
    uint32_t start, input_count, output_count, count, size, low, high, stream_bytes;
    uint32_t first_vertex;
    uint32_t span;  /* GATHER's highest row, counted from first_vertex */
    uint32_t limit; /* a capacity split's vertices per slice; 0: the index range's */
    enum mesa_prim list;
    bool sequence, direct;
    bool strip; /* Mesa's converters take a strip's winding from the parity of START */
    /* Polygon mode LINE or POINT: an EDGETRIS list (VDM type 5) of four shorts [i0 i1 i2 0x0700] a
     * triangle. LOW, HIGH, COUNT and the slices count vertex indices only. */
    bool edges;
    /* EDGETRIS of GL_QUADS: pairs (v0 v1 v3)(v1 v2 v3) with the diagonal 1-3 hidden (flags 0x0500,
     * 0x0300), never split. */
    bool quads;
    bool polygon; /* a rotated fan; its boundary edges stay known in canonical slices */
    uint32_t polygon_first, polygon_triangles;
    const uint8_t *edge_data; /* the edge flag input, read from original vertex edge_first */
    uint32_t edge_stride, edge_first;
    bool edge_float;
    /* a mask of the elements every corner takes from the primitive's last vertex: the slices are
     * gathered */
    uint32_t provoking;
    /* The flat cache's entry, or NULL; a slice keeps it only when it is the whole plan.
     * CANONICAL_KEPT: CANONICAL is the entry's. */
    struct poulsback_flat_entry *flat;
    bool canonical_kept;
    /* A merged plan's sub-draws, borrowed: their lists one after another. PART_ROWS: the sum of
     * their vertex spans. SPREAD: these may lie apart, as the GPU reads the rows in place
     * (poulsback_vertex_rows_in_place). APART: they do. */
    struct poulsback_index_plan *parts;
    uint32_t part_count, part_rows;
    bool spread, apart;
};
#define POULSBACK_MERGE_PARTS 32u
/* The open draw: sub-draws of draw_vbo calls since the last pipe hook, not drawn yet
 * (docs/internals/mesa/draw-state.md#open-calls). ctx() draws it before any state changes. */
#define POULSBACK_OPEN_DRAWS 128u
/* The longest list that an open draw's run copies into the stream though the shared index sequence
 * would take it alone, and that a run of rows apart copies though the GPU would read it from that
 * sequence or its index buffer. A frame with runs holds POULSBACK_FRAME_WINDOW_DRAWS sub-draws: that
 * many such lists take about 1 MiB of the stream. */
#define POULSBACK_OPEN_SEQUENCE 512u
/* An open draw of user pointers holds at most this many rows (its indices are u16) and indices. A
 * call joins only when its copy is cheap: rows within 4 per index plus 32, and
 * POULSBACK_OPEN_CALL_BYTES. */
#define POULSBACK_OPEN_ROWS 65536u
#define POULSBACK_OPEN_INDICES (3u * POULSBACK_OPEN_ROWS)
#define POULSBACK_OPEN_CALL_BYTES 65536u
#define POULSBACK_USER_LONE 8u
#define POULSBACK_USER_REST 63u
struct poulsback_open_draw {
    struct pipe_draw_info info; /* the first call's; its mode gives the primitive class */
    unsigned first; /* the sub-draw at which a part of the COUNT begins (shared_flat_draw) */
    unsigned count;
    uint64_t key; /* POULSBACK_SELFCHECK: the bound state's digest */
    /* the vertices by which the absorbed vertex-buffer calls moved the opening binding; vb_offset,
     * the latest offsets, are bound by poulsback_context_draw_close */
    unsigned shift;
    unsigned vb_offset[PB_VERTEX_BUFFERS];
    /* INDEXED: user indices, valid only during their call, are copied as u16 when a call joins, and
     * drawn as one indexed call. USER: the vertices are user pointers, too: their rows (ROW[i],
     * ROWS rows of buffer i) are copied, always INDEXED, and LATEST, the latest binding, is bound
     * afterwards. The copies stay allocated. */
    bool user, indexed;
    uint32_t rows, indices, calls;
    struct pipe_vertex_buffer latest[PB_VERTEX_BUFFERS];
    uint8_t *row[PB_VERTEX_BUFFERS];
    size_t row_room[PB_VERTEX_BUFFERS];
    uint16_t *index;
    size_t index_room;
    /* Of the members from here on poulsback_context_draw_close copies the COUNT sub-draws alone. */
    uint8_t mode[POULSBACK_OPEN_DRAWS];
    /* INDEXED: the lowest and highest of each sub-draw's indices, both among them */
    struct {
        uint16_t low, high;
    } bounds[POULSBACK_OPEN_DRAWS];
    struct pipe_draw_start_count_bias draw[POULSBACK_OPEN_DRAWS];
    /* per vertex buffer the bytes [hull[i][0], hull[i][1]) every sub-draw's fetch lies in (empty:
     * none). No open transfer's box may meet it, unless the transfer names its writes
     * (POULSBACK_RESOURCE_MAP_FLUSHES): checked by map_buffer, by a joining call and by the draw.
     * Aligned, as every joined call reads and writes them whole and i386 aligns a
     * uint64_t to 4. */
    _Alignas(16) uint64_t hull[PB_VERTEX_BUFFERS][2];
};
struct poulsback_element_source {
    uint64_t first, end;
    uint32_t bytes, dma_bytes, stride, column;
    uint8_t buffer;
    bool staged;
};
struct poulsback_element_buffer {
    struct poulsback_resource_gpu storage;
    struct pipe_resource *resource;
    uint64_t from, to, stream_offset;
    bool user;
};
struct poulsback_vertex_plan {
    struct poulsback_element_source source[SGX535_VERTEX_INPUTS];
    struct poulsback_element_buffer buffer[PB_VERTEX_BUFFERS];
    struct poulsback_frame_gpu_element element[POULSBACK_FRAME_GPU_ELEMENTS];
    uint8_t descriptor_source[POULSBACK_FRAME_GPU_ELEMENTS];
    uint32_t count, vb_count, element_count, low, vertices, row, fixed, stream_bytes;
    uint64_t upload_bytes;
    struct pipe_resource *upload; /* the coalesced rows, owned until release */
    uint32_t upload_offset;
    const uint32_t *gather;
    uint32_t gather_base;
    uint32_t provoking, per;
    struct poulsback_flat_entry *flat; /* where its gathered rows are kept */
    bool coalesced;
};
/* Whether the window positions XY of a MODE draw of two triangles are the corners of LOW..HIGH,
 * split along a diagonal; each vertex's corner (bit 0: high x, bit 1: high y) into CORNER. */
bool poulsback_vertex_rect_corners(enum mesa_prim mode, const float xy[][2], const float low[2],
                                   const float high[2], unsigned corner[6]);
/* An axis-aligned rectangle drawn as two triangles: its window corners and each element's values at
 * three of them, affine over it. */
#define POULSBACK_RECT_ROW_BYTES 512u /* one vertex buffer's four rows, at most */
struct poulsback_vertex_rect {
    float x0, y0, x1, y1;
    unsigned elements, position;
    float w;
    bool reversed; /* its first triangle wound negatively in window coordinates */
    /* at corners (x0, y0), (x1, y0) and (x0, y1) */
    float value[SGX535_VERTEX_INPUTS][3][4];
};
/* The rectangle of D under viewport VP, from POSITION's xy over the constant W (0: its own w).
 * -EOPNOTSUPP where the two triangles form none, an element is not a float one without a divisor or
 * not affine, a buffer's four rows pass POULSBACK_RECT_ROW_BYTES, an element of CLAMPED differs outside [0, 1],
 * or one of SAME differs at all. */
int poulsback_vertex_rect_read(struct poulsback_context *, const struct pipe_draw_info *info,
                               const struct pipe_draw_start_count_bias *d, unsigned position,
                               float w, uint32_t clamped, uint32_t same,
                               const struct pipe_viewport_state *vp,
                               struct poulsback_vertex_rect *out);
/* R's vertices over window rectangle WIN (inside R) as a fan of R's winding, each element
 * interpolated into ROWS[its vertex buffer]; the buffers written into *USED. The program runs at
 * the new corners: exact only where its outputs are affine in its inputs, as Mesa's pass-through
 * programs are. */
void poulsback_vertex_rect_rows(const struct poulsback_context *,
                                const struct poulsback_vertex_rect *r,
                                const struct pipe_viewport_state *vp, const float win[4],
                                uint8_t rows[][POULSBACK_RECT_ROW_BYTES], uint32_t *used);
/* The range of INPUT's x and y over every vertex DRAWS can fetch (infinite for a NaN), the vertices
 * read into *SCANNED. -E2BIG past CAP vertices; -EOPNOTSUPP for an element other than
 * R32G32[B32[A32]]_FLOAT without a divisor, or data the CPU cannot read. */
int poulsback_vertex_input_bounds(struct poulsback_context *, const struct pipe_draw_info *info,
                                  const struct pipe_draw_start_count_bias *draws, unsigned n,
                                  unsigned input, uint32_t cap, float low[2], float high[2],
                                  uint32_t *scanned);
/* Whether a primitive that DRAWS list has VALUE in INPUT's component AXIS (0 or 1) at every vertex,
 * or may: the modes are INFO's, or MODES[i], filled triangles or points. */
bool poulsback_vertex_input_level(struct poulsback_context *, const struct pipe_draw_info *info,
                                  const uint8_t *modes,
                                  const struct pipe_draw_start_count_bias *draws, unsigned n,
                                  unsigned input, unsigned axis, float value);
static inline uint32_t poulsback_index_at(const void *indices, unsigned size, size_t i)
{
    uint32_t v = 0;
    if (size == 1)
        return ((const uint8_t *)indices)[i];
    if (size == 2) {
        uint16_t word;
        memcpy(&word, (const uint8_t *)indices + i * 2u, sizeof(word));
        return word;
    }
    memcpy(&v, (const uint8_t *)indices + i * 4u, sizeof(v));
    return v;
}
/* INPUT's x and y at D's COUNT (at most 6) vertices in fetch order; errors as
 * poulsback_vertex_input_bounds. */
int poulsback_vertex_input_xy(struct poulsback_context *, const struct pipe_draw_info *info,
                              const struct pipe_draw_start_count_bias *d, unsigned input,
                              unsigned count, float xy[][2]);
/* The lowest and highest of COUNT indices, one or more, at any alignment. */
void poulsback_index_bounds(const void *indices, unsigned size, unsigned count, uint32_t *low,
                            uint32_t *high);
/* The same for indices that another thread may write meanwhile. OUT takes the low 16 bits of each;
 * those, LOW and HIGH are of the same reading. */
void poulsback_index_take(uint16_t *out, const void *indices, unsigned size, unsigned count,
                          uint32_t *low, uint32_t *high);
/* INFO's index bounds, when it calls them valid, are the draw's own, found by a scan: never what
 * an application or Mesa states (gpu_draw).
 * 0, 1 for no complete primitive, or a negative error. The plan owns its canonical list and
 * snapshot until poulsback_vertex_indices_release; slices borrow them. */
int poulsback_vertex_indices_prepare(struct poulsback_context *, const struct pipe_draw_info *,
                                     const struct pipe_draw_start_count_bias *,
                                     struct poulsback_index_plan *);
/* Whether the GPU will read the bound vertices in place, so that rows no index names cost nothing. A
 * forecast of poulsback_vertex_elements_prepare: where it copies after all, it copies the span. */
bool poulsback_vertex_rows_in_place(const struct poulsback_context *);
/* Appends the prepared sub-draw Q to RUN (zero but for SPREAD and PARTS, which holds
 * POULSBACK_MERGE_PARTS) when one list takes them all and, unless SPREAD, spans no more rows than
 * the parts alone. False leaves RUN unchanged. The caller keeps one bias per run and joins no edge
 * list. */
bool poulsback_vertex_indices_join(struct poulsback_index_plan *run,
                                   const struct poulsback_index_plan *q);
int poulsback_vertex_indices_emit(struct poulsback_context *, const struct poulsback_index_plan *,
                                  uint64_t sequence, struct poulsback_frame_gpu_draw *);
int poulsback_vertex_indices_slice(const struct poulsback_index_plan *, uint32_t offset,
                                   struct poulsback_index_plan *);
/* Makes a canonical slice fetch its own source rows, one uploaded row per index. */
void poulsback_vertex_indices_gather(struct poulsback_index_plan *slice);
/* G's count, index size and primitive for a plan. */
void poulsback_vertex_indices_list(const struct poulsback_index_plan *,
                                   struct poulsback_frame_gpu_draw *);
/* Whether the program reads st's per-vertex edge flag, which st adds only while a polygon mode
 * shows it. */
bool poulsback_vertex_shader_edge_flags(const struct poulsback_vertex_shader *);
int poulsback_vertex_shader_edge_input(const struct poulsback_vertex_shader *);
/* Halves the primitives a slice takes, after a capacity miss; -E2BIG at one primitive. */
int poulsback_vertex_indices_split(struct poulsback_index_plan *, const struct pipe_draw_info *);
int poulsback_vertex_indices_per_primitive(struct poulsback_index_plan *,
                                           const struct pipe_draw_info *);
/* Whether one of the INPUTS can differ within a primitive. */
bool poulsback_vertex_inputs_moving(const struct poulsback_context *, uint32_t inputs);
/* Whether the clipper may cut a primitive of a flat draw whose colours share the moving inputs
 * SHARED with other outputs: then it needs the program that splits them
 * (poulsback_vertex_shader_create_split). *ENTRY: the draw's in the flat cache, for that program's
 * draw (cut_entry), or NULL. */
bool poulsback_vertex_draw_cut(struct poulsback_context *, const struct pipe_draw_info *info,
                               const struct pipe_draw_start_count_bias *d, uint32_t shared,
                               struct poulsback_flat_entry **entry);
/* The stippled lines of the N sub-draws, whose modes are MODES or INFO's, as a list of separate ones
 * (docs/internals/mesa/draw-state.md#line-stipple): COUNT rows, at most CORNERS, in the vertex
 * buffer after the bound ones, which the caller releases, and ELEMENTS for them and the bound
 * program's poulsback_vertex_shader_lined. The CPU finds each line's place in a target of HEIGHT
 * rows by the position matrix of ORIGIN. NULL, or why the draw is skipped. */
const char *poulsback_vertex_stipple_lines(struct poulsback_context *,
                                           const struct pipe_draw_info *info, const uint8_t *modes,
                                           const struct pipe_draw_start_count_bias *draws,
                                           unsigned n, const struct poulsback_vertex_shader *origin,
                                           uint32_t height, uint64_t corners,
                                           struct state *elements, uint32_t *count);
/* A flat draw whose colours read INPUTS (poulsback_vertex_shader_flat_inputs): makes P canonical
 * with PROVOKING the elements that can differ within a primitive. P stays as it is when none does,
 * for points, and on -ENOMEM. */
int poulsback_vertex_indices_flat(struct poulsback_context *, const struct pipe_draw_info *info,
                                  const struct pipe_draw_start_count_bias *d,
                                  struct poulsback_index_plan *p, uint32_t inputs);
void poulsback_vertex_indices_release(struct poulsback_index_plan *);
/* Plans the fetches of rows LOW to HIGH, from the source buffers or a staged copy. FIRST_VERTEX is
 * what the emitted indices were rebased by. GATHER: a slice's row indices, borrowed, each from
 * FIRST_VERTEX to FIRST_VERTEX + GATHER_SPAN, with LOW 0; elements of PROVOKING take the last row
 * of each PER. Appends nothing and marks no use; -ENOMEM is a capacity miss. The plan owns its
 * upload until poulsback_vertex_elements_release; emit allocates only the reserved frame stream. */
int poulsback_vertex_elements_prepare(struct poulsback_context *, int32_t bias, uint32_t low,
                                      uint32_t high, uint32_t first_vertex, const uint32_t *gather,
                                      uint32_t gather_span, uint32_t provoking, uint32_t per,
                                      struct poulsback_flat_entry *flat,
                                      struct poulsback_vertex_plan *);
int poulsback_vertex_elements_emit(struct poulsback_context *, const struct poulsback_vertex_plan *,
                                   uint64_t sequence, struct poulsback_frame_gpu_draw *);
/* A zeroed or released plan is a no-op. */
void poulsback_vertex_elements_release(struct poulsback_vertex_plan *);
struct blitter_context;
/* One utility draw, or the draws of a mipmap tail pass: its job's outcome, kept until the
 * framebuffer is restored. */
struct poulsback_mipmap_pass {
    struct pipe_resource *resource;
    unsigned level;
    uint64_t tail_offset;
    uint64_t tail_span;
    unsigned expected_draws;
    uint64_t job_id;
    int draw_error;
    bool tail_open;
    bool submit_attempted; /* SUBMIT was called: no proof of publication or completion */
};
struct poulsback_slice;
/* A unit's kept texture words T, valid for the resource's image at GPU address VA (for a POT or
 * apron copy, SHADOW, its generation SHADOW_GEN instead) and for box verdict BOX, until a texture
 * changes its layout (poulsback_resource_layouts). */
struct poulsback_texture_kept {
    bool shadow, box;
    /* The words last until the picture ends: the storage may move in a later one, or a mipmap pass
     * derived them, which does not ask for a move. */
    bool move_due;
    uint64_t shadow_gen, va;
    struct poulsback_ws_image *image;
    struct poulsback_fragment_texture t;
};
/* A whole colour clear held for its target instead of a job of its own
 * (docs/internals/mesa/frames.md#pending-clears). FB, the framebuffer it was made in, is
 * referenced. */
#define POULSBACK_PENDING_CLEARS 4u
struct poulsback_pending_clear {
    struct pipe_framebuffer_state fb;
    union pipe_color_union value;
};
/* The wide stage (docs/internals/mesa/frames.md#wide-window-stage): a colour buffer past 2048 on an
 * axis, the PBE's line stride and render size, is drawn through a stage image of at most 2048 x
 * 2048 at origin (X, Y) of the drawable. The 2D core copies between the two. */
struct poulsback_wide_view {
    uint32_t width, height;             /* the drawable */
    uint32_t stage_width, stage_height; /* at most 2048 each */
    uint32_t x, y;                      /* the stage's origin in the drawable */
};
/* The stage's depth planes, one per origin. */
#define POULSBACK_WIDE_PLANES 4u
struct poulsback_wide_plane {
    struct pipe_resource *plane; /* stage-sized, the drawable's depth format */
    uint32_t x, y;
    /* a whole depth (stencil) clear this plane still has to take, before its next frame */
    bool clear_z, clear_s;
    /* drawable pixels whose depth (stencil) this plane alone holds, used since the last whole
     * clear; empty as all zero */
    struct sgx535_rect z_drawn, s_drawn;
};
/* A clear's part outside the stage (poulsback_context_wide_clear), applied by its commit. */
struct poulsback_wide_clear {
    struct poulsback_engine_copy fill; /* FILLS 0: none */
    double depth_value;
    uint8_t stencil;
    bool depth, stencil_whole; /* a whole depth (stencil) clear, which the other planes take too */
    bool planned;              /* its commit is due */
};
struct poulsback_wide {
    struct poulsback_wide_view view;
    struct poulsback_wide_clear plan;
    /* a clear's fills whose job was refused for capacity */
    struct poulsback_engine_copy fill;
    /* the colour buffer and depth attachment (referenced), the stage image */
    struct pipe_resource *window, *depth, *stage;
    struct poulsback_wide_plane planes[POULSBACK_WIDE_PLANES];
    unsigned plane, next_plane;
    /* the caller's, in drawable pixels; the context's own are the stage's */
    struct pipe_viewport_state viewport;
    struct pipe_scissor_state scissor;
    /* the last whole depth (stencil) clear since the attachment was bound, for planes that take an
     * origin later; without one a new plane is undefined */
    bool has_clear_z, has_clear_s;
    /* false: the binding has no depth, which is kept with its planes */
    bool depth_bound;
    /* the depth's write count (poulsback_resource_depth_writes) when the planes last matched
     * it; another: another context wrote it since */
    uint32_t depth_seen;
    double clear_depth;
    uint8_t clear_stencil;
    /* drawable pixels whose depth (stencil) left with a replaced plane: no plane holds them */
    struct sgx535_rect z_lost, s_lost;
    bool active; /* the bound framebuffer draws through the stage */
    bool loaded; /* the stage holds the drawable's pixels at its origin */
    bool moved;  /* the context's viewport and scissor are the stage's */
    /* the stage's store was refused for capacity: it holds the newest pixels, stored before any
     * other use of the stage or the drawable */
    bool pending;
    /* a tile of a rectangle larger than the stage is being drawn (poulsback_context_wide_draw), its
     * pixels TILE */
    bool replay;
    /* the stage followed the last draw's vertices, not its viewport: no later draw joins it */
    bool narrowed;
    struct sgx535_rect tile, tiles[4];
    unsigned tile_count;
    struct poulsback_vertex_rect rect;
    uint8_t rows[PB_VERTEX_BUFFERS][POULSBACK_RECT_ROW_BYTES];
};
/* Whether a WIDTH x HEIGHT drawable takes the stage: over 2048 on an axis, at most 4064 wide and
 * 4095 high. */
bool poulsback_wide_view_init(uint32_t width, uint32_t height, struct poulsback_wide_view *out);
/* The drawable pixels a draw may write (viewport, and SCISSOR when not NULL); empty as all zero. */
struct sgx535_rect poulsback_wide_mask(const struct poulsback_wide_view *,
                                       const struct pipe_viewport_state *,
                                       const struct pipe_scissor_state *scissor);
bool poulsback_wide_inside(const struct poulsback_wide_view *, const struct sgx535_rect *r);
/* Moves the stage over R, which is at most its size: the origin aligned down to 32 pixels (whole
 * tiles) where R still fits. Also keeps REACH, the pixels the draw's vertices may reach, at
 * -1024 to 2048 from the origin, inside the SGX535's vertex range, where an origin over R can. */
void poulsback_wide_place(struct poulsback_wide_view *, const struct sgx535_rect *r,
                          const struct sgx535_rect *reach);
/* Whether some origin over R keeps REACH in the vertex range (R empty: true). */
bool poulsback_wide_reachable(const struct poulsback_wide_view *, const struct sgx535_rect *r,
                              const struct sgx535_rect *reach);
/* Whether a draw over R needs no move. */
bool poulsback_wide_settled(const struct poulsback_wide_view *, const struct sgx535_rect *r,
                            const struct sgx535_rect *reach);
/* R's parts outside the stage, disjoint: their count. */
unsigned poulsback_wide_outside(const struct poulsback_wide_view *, const struct sgx535_rect *r,
                                struct sgx535_rect out[4]);
void poulsback_wide_viewport(const struct poulsback_wide_view *,
                             const struct pipe_viewport_state *in, struct pipe_viewport_state *out);
void poulsback_wide_scissor(const struct poulsback_wide_view *, const struct pipe_scissor_state *in,
                            struct pipe_scissor_state *out);
/* The refusal's name when a depth (stencil) use over MASK meets pixels that another origin's plane
 * holds or that a replaced plane took away, else NULL. */
const char *poulsback_wide_plane_shadowed(const struct poulsback_wide *,
                                          const struct sgx535_rect *mask, bool depth, bool stencil);
/* Gives SLOT's plane the stage's origin: its drawn pixels are lost, and it takes the last whole
 * clears before its first frame. */
void poulsback_wide_plane_take(struct poulsback_wide *, unsigned slot, bool stencil);
/* The bound plane's buffers still to clear before its frame, without those of SKIP, which the frame
 * clears itself. */
unsigned poulsback_wide_plane_pending(const struct poulsback_wide *, unsigned skip);
void poulsback_wide_plane_drawn(struct poulsback_wide *, const struct sgx535_rect *mask, bool depth,
                                bool stencil);
/* WRITES other than the count this context last saw: another context wrote the depth, so all of it
 * is lost here until a whole clear. */
void poulsback_wide_depth_sync(struct poulsback_wide *w, uint32_t writes);
/* Counts this context's own write of the depth in *WRITES; a value it did not expect loses the
 * depth as poulsback_wide_depth_sync does. */
void poulsback_wide_depth_written(struct poulsback_wide *w, uint32_t *writes);
/* A committed whole depth (stencil) clear: the bound plane holds it, the others take it before
 * their next frame, and nothing is lost any more. */
void poulsback_wide_plane_cleared(struct poulsback_wide *, const struct poulsback_wide_clear *plan);
/* The slot at origin (X, Y), else an empty one, else the next to replace. */
unsigned poulsback_wide_plane_slot(const struct poulsback_wide *, uint32_t x, uint32_t y);

enum {
    DECLINED_PERIOD = 1,
    DECLINED_TWIN = 2,
    DECLINED_FOLD = 4,
    DECLINED_ROOM = 8,
    DECLINED_FOLD_ROOM = 16,
    DECLINED_FACES = 32
};
#define POULSBACK_KEPT_DRAWS 4u
struct poulsback_context {
    struct pipe_context base;
    enum sgx_use_core core; /* the screen's: its programs and words are for it */
    /* POULSBACK_TRACE figures; the clock (ns) is read only while tracing, as on HPET a read is a
     * syscall. */
    uint64_t t_frame_begin;
    unsigned t_draws, t_vertices;
    const char *refusal; /* the last refusal, named by the skip */
    const char *blit_refusal;
    /* While util_blitter draws a blit, where the reason goes for which that draw is skipped: the
     * CPU may still make the copy, so blit_other counts and names it. NULL: told at once. */
    const char **blitter_refusal;
    struct blitter_context *blitter; /* made at the first blit it takes */
    void *mipmap_tail_fs[4];         /* the k = 2, 4, 8 and 16 box filters' CSOs, owned by states */
    struct poulsback_ws_render *render;
    /* the rows a draw uploads, up to its buffer's size (coalesced_upload). Not
     * base.stream_uploader: Mesa holds no reference to a buffer it has from there until a later
     * hook binds it, and the hooks before may draw the open draw. */
    struct u_upload_mgr *row_uploader;
#define POULSBACK_ROW_UPLOADER_BYTES (1u << 20)
    struct poulsback_slice *slice;
    struct poulsback_sampler_bank *samplers;
    struct list_head states;
    /* Robust buffer access: the GPU reads no index a CPU write could change after its range was
     * checked. */
    bool robust_access;
    /* from here to state_serial: the bound state as one block (open_key) */
    struct state *bound[STATE_KINDS];
    struct pipe_vertex_buffer vb[PB_VERTEX_BUFFERS];
    unsigned vb_count;
    struct pipe_framebuffer_state fb;
    struct pipe_framebuffer_state pending_fb;
    bool framebuffer_pending;
    /* the framebuffer as st gave it (referenced) */
    struct pipe_framebuffer_state bound_fb;
    /* The open frame holds a whole colour clear of CLEAR_VALUE and nothing else; the held clears.
     * PENDING_BUSY: one is being committed or replayed, and no frame is held meanwhile. */
    bool clear_only, pending_busy;
    union pipe_color_union clear_value;
    struct poulsback_pending_clear pending_clear[POULSBACK_PENDING_CLEARS];
    unsigned pending_clears;
    /* GL_FRONT_AND_BACK's targets, of which fb holds the first: draws and clears replay per
     * target */
    struct pipe_framebuffer_state fanout;
    /* The first target's depth for draws that write depth or stencil, or NULL. CURRENT: it holds
     * the attachment's values while the attachment's write count is WRITES, which counts this
     * context's own frames since the copy. Whatever else of this context may write the attachment
     * clears it. */
    struct pipe_resource *fanout_depth;
    bool fanout_current;
    uint32_t fanout_writes;
    struct pipe_viewport_state viewport;
    bool viewport_past; /* its clip band leaves the vertex range (POULSBACK_VERTEX_LOW, _HIGH) */
    /* range_draw may have to send another: VIEWPORT_PAST, or it leaves a part of the target out */
    bool viewport_apart;
    /* The pixels that a draw under it can touch without a draw mask, the whole target when they are
     * more than half of it (docs/internals/mesa/draw-state.md#the-box-of-a-draw-mask). */
    struct sgx535_rect mask_reach;
    const struct pipe_viewport_state *sent_viewport; /* range_draw's for the hardware, or NULL */
    struct pipe_scissor_state scissor;
    struct pipe_blend_color blend_color;
    struct pipe_stencil_ref stencil_ref;
    unsigned sample_mask, min_samples;
    /* bumped by every bind and setter of the state above */
    uint32_t state_serial;
    /* those of a RASTER, BLEND or DEPTH bind */
    uint32_t object_serial;
    /* the bound state's check at SERIAL */
    struct poulsback_supported {
        uint32_t serial;
        bool valid, ok;
        const char *refusal;
    } supported;
    /* unproj_mask's answer, dropped when a VS, FS or ELEMENTS is bound */
    bool unproj_known;
    uint8_t unproj_mask;
    uint64_t vertex_unorm; /* poulsback_vertex_shader_passed of the bound VS and byte ELEMENTS */
    uint32_t scene_color_format;
    struct pipe_resource *scene_target;
    struct pipe_resource *scene_depth_target;
    /* a frame is open: from its clear or first draw until its flush */
    bool frame, frame_cleared;
    /* the frames opened, the open one included: known before the open one has its number
     * (poulsback_ws_render_frame_sequence) */
    uint64_t frames;
    /* FRAME_CLEARED by a load of the target's contents or a first draw over all of them, not by a
     * clear of its colour */
    bool frame_loaded;
    /* the open frame began cleared for cover_copy and stores nothing until that copy's draw joins
     * it */
    bool frame_cover;
    /* a slice frame kept open once after a capacity refusal before its submit */
    bool frame_refused;
    /* the open frame's summed charges, in instance-instructions */
    uint64_t loop_job;
    /* gpu_banded's band, which cuts the draw mask while BANDED, and the band height gpu_operation
     * asked for */
    struct sgx535_rect band;
    bool banded;
    bool band_partial;  /* some bands are drawn, a later one is not */
    bool vertex_sliced; /* gpu_operation's -E2BIG was vertex code past what one operation takes */
    unsigned band_rows;
    uint64_t band_pixels; /* of the whole draw, while BANDED */
    /* the open frame's sub-draws beyond one per GPU draw, from merged runs */
    uint32_t run_extra;
    /* the backend refused the current call's fragment program, undrawn (0: it did not): its
     * containers within one period read without USE, else the twin or the uniform-value variant, or
     * the program for a value that waits, or for its constants, or one list for two faces
     * (DECLINED_*) */
    uint8_t declined;
    bool faces_apart; /* the current call is an ordered pair for its stencil (polygon_pair) */
    /* of the draw being prepared (docs/internals/mesa/draw-state.md#cache-and-compile-budget): the
     * program draws a value that it has not seen in an earlier frame, unless it proves unable to;
     * a uniform-value variant was chosen, whether or not the backend then refused it, and it was
     * refused for its constants */
    bool fold_waits, folded, fold_short;
    /* the values without a variant, of all programs, by their hash, with the first and the last
     * frame that drew them; LAST 0: none */
    struct poulsback_fold_note {
        uint32_t hash, first, last;
    } fold_note[POULSBACK_FOLD_NOTES];
    /* the compiles that refused programs took in frame REFUSED_FRAME (FRAMES), all together */
    uint64_t refused_frame;
    uint32_t refused_compiles;
    /* an operation of the current call drew */
    bool call_drawn;
    /* a program made with more room is in place for the open call (rooms_settle) */
    bool rooms_on;
    /* Of a flat draw whose colours share inputs (shared_flat_draw): the clipper cuts none of it, or
     * the flat cache's entry of a shape that it cuts. */
    bool uncut;
    struct poulsback_flat_entry *cut_entry;
    struct poulsback_open_draw open;
    /* Cached memory where rewritten index lists are finished before one copy into the
     * write-combined stream. Grows only. */
    uint8_t *index_scratch;
    size_t index_scratch_room;
    struct poulsback_flat_cache *flat;
    /* Copying a call nothing joins costs a second pass over its rows or indices: after
     * POULSBACK_USER_LONE INDEXED open draws of one call each (USER_LONE) the next
     * POULSBACK_USER_REST such calls are drawn at once (USER_REST). Indices copied for a call that
     * then cannot open count, too. A second skipped call on USER_SKIP_SERIAL's state would have
     * joined the first, so it opens a draw. */
    uint32_t user_lone, user_rest, user_skip_serial;
    bool user_skipped;
    /* the frame's bound set (PIPE_CLEAR_COLOR0, _DEPTH, _STENCIL), and whether its colour is loaded
     * rather than cleared */
    uint32_t store_mask;
    bool color_load;
    bool no_depth_load;
    bool frame_stencil_cleared;
    uint8_t frame_zs_entry_valid;
    /* SWAP_FLUSH: the flush in progress ends a frame at a swap. ZS_DISCARD: st invalidated the
     * frame's depth attachment after ZS_DISCARD_DRAWS draws; a clear, a later draw or the flush
     * ends that (docs/internals/mesa/frames.md#discarded-window-depth). */
    bool swap_flush, zs_discard;
    uint32_t zs_discard_draws;
    /* The window depth that GLX swaps need not store (poulsback_context_swap_depth.c). */
    struct poulsback_swap_depth {
        uint32_t frame;    /* the frame's number among those of all contexts */
        bool stencil_used; /* the open part tested or wrote stencil */
        bool partial;      /* the frame cleared a rectangle of a plane: it counts where a draw may
                            * use them, by the draw mask */
        bool covers;       /* the swap in progress shows a window over the whole screen */
        bool keep;         /* every swap stores: the driconf option, or old depth was needed once */
        bool drop;         /* no test of the program needs old depth: its name, or the option */
        uint16_t depth_frames, stencil_frames; /* swaps in a row whose frame cleared the plane */
        uint64_t drawable; /* the depth buffer that they are of (its serial), 0: none */
        int64_t last;      /* the time of the last of them */
    } swap_depth;
    /* The open split chain's attachment (referenced from its first published part to its last) and
     * that entry's valid mask before the chain. A chain that ends early only clears bits the mask
     * lacks, never sets one. */
    struct pipe_resource *chain_depth;
    uint8_t chain_zs_entry;
    uint32_t frame_clear;
    uint64_t states_made;
    /* The last resolved draws, whose state a later draw may take again (kept_draw): DRAW is NULL
     * until the first one is stored; ORDER has the last used first. ARMED: the next operation may be
     * stored. NEXT: what the next operation draws with. PAUSE: so many calls do not search, REST at
     * the last time, after MISSED searches in a row (kept_missed). */
    struct {
        struct poulsback_kept_draw *draw;
        uint16_t missed, pause, rest;
        uint8_t order[POULSBACK_KEPT_DRAWS];
        bool armed;
        uint32_t generation; /* of all copies' pixel state: never given twice */
        struct poulsback_kept_use *next;
    } kept;
    /* the resource layer's callbacks, which the context's own hooks wrap */
    void *(*resource_map)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                          const struct pipe_box *, struct pipe_transfer **);
    void *(*buffer_map)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                        const struct pipe_box *, struct pipe_transfer **);
    void (*resource_copy)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                          unsigned, unsigned, struct pipe_resource *, unsigned,
                          const struct pipe_box *);
    struct {
        uint8_t *data;
        unsigned bytes;
        uint32_t serial; /* of DATA, from 1 */
        bool lost;       /* the last update found no host memory: the stage's draws are refused */
    } constant[2];
    struct pipe_fence_handle *last_fence, *failed_fence, *signalled_fence;
    bool have_viewport, scene_depth_ready;
    /* The value of the last stencil clear; DIRTY: a draw may have written since. READY: the open
     * frame has set it. */
    uint8_t stencil_value;
    bool stencil_dirty, stencil_ready;
    /* The ISP's draw mask in the open render: the whole target, or (CUT) MASK alone inside
     * MASK_BOX, which holds all that a draw under a cut can reach (MASK_REACH), and every pixel
     * outside it. */
    bool mask_cut;
    struct sgx535_rect mask, mask_box;
    /* The SGX545's polygon offset for the open frame's next object, once a draw of it had one, and
     * the one that the frame began with. */
    bool offset_set;
    uint32_t offset[SGX545_ISP_OFFSET_WORDS], offset_first[SGX545_ISP_OFFSET_WORDS];
    /* The open frame's job cut the mask at some point: its partial renders keep it only through the
     * engine's mask scratch (docs/internals/mesa/frames.md#draw-mask-across-partial-renders). */
    bool job_mask_cut;
    /* The last first cut found no mask scratch and ended its job: the retry cuts without ending the
     * next one. */
    bool mask_cut_ended;
    struct poulsback_fragment *load_fragment;
    struct sgx535_vertex_code load_code;
    struct poulsback_frame_gpu_program load_program;
    /* What the open frame samples, held until it is submitted; each entry is an image or depth
     * planes. */
    uint32_t frame_texture_count;
    uint64_t frame_renamed_bytes; /* storage its texture renames took */
    /* A picture ends at its swap, or after PICTURE_FRAMES frames without one. */
    struct poulsback_texture_moves moves;
    uint32_t picture_frames;
    struct pipe_resource *frame_texture[POULSBACK_CONTEXT_FRAME_TEXTURES];
    struct poulsback_ws_image *frame_image[POULSBACK_CONTEXT_FRAME_TEXTURES];
    struct poulsback_ws_depth *frame_depth[POULSBACK_CONTEXT_FRAME_TEXTURES];
    /* By a hash of the image or depth, its place in those lists. A hint: what stands there decides,
     * so one of an earlier frame, or of another object of that hash, only costs a search. */
    uint8_t frame_texture_at[POULSBACK_CONTEXT_FRAME_HOLDS];
    /* Each fragment unit's last colour texture and its words, valid while the sampler bank's BINDS
     * and the image are the same; the resource is referenced. */
    struct poulsback_texture_unit {
        uint32_t binds;
        struct pipe_resource *resource;
        struct poulsback_texture_kept kept;
    } texture_unit[SGX535_FS_MAX_SAMPLERS];
#define POULSBACK_TEXTURE_CACHE_SIZE 64u
    struct poulsback_texture_cache_entry {
        bool valid;
        uint64_t resource_serial;
        struct poulsback_sampler_binding key;
        struct poulsback_texture_kept kept;
    } texture_cache[POULSBACK_TEXTURE_CACHE_SIZE];
    /* Some of these words read a texture without the copy it had no memory for: they last until the
     * frame ends, and the next frame asks again. */
    bool texture_no_memory;
    uint32_t texture_layouts; /* poulsback_resource_layouts as these words were kept */
    bool texture_move_due;    /* some of them are kept with MOVE_DUE */
    /* A container was read (SGX535_FS_APRON_CONTAINER): only then do draws look for one that they
     * read within one period (docs/internals/mesa/resources.md#npot-chain-within-one-period). */
    bool container_seen;
    /* The containers that the draw reads within one period, held from the choice of its vertex
     * program until its last operation. OFF: this draw could not take them. */
    struct {
        struct poulsback_texture_capture capture;
        struct poulsback_fragment_texture t[SGX535_FS_MAX_SAMPLERS];
    } period;
    bool period_off;
    /* The packed fragment states and frame shapes of the last two sets of RASTER, BLEND
     * and DEPTH at SERIAL of the rest of the bound state, last found at state_serial SEEN; OK: the
     * state has a form. */
    struct poulsback_packed {
        const struct state *raster, *blend, *depth;
        uint32_t serial, seen;
        struct poulsback_packed_state {
            bool valid, ok, flat;
            struct poulsback_fragment_state state;
        } state;
        struct poulsback_packed_shape {
            bool valid, solid, flat, depth, unculled;
            uint32_t clear;
            int status;
            const char *refusal;
            struct poulsback_frame_shape shape;
        } shape;
    } packed[2];
    uint32_t packed_at; /* the last draw's */
    int error;
    /* outcomes by enum poulsback_capacity, printed at destroy */
    unsigned capacity[CAPACITY_KINDS];
    /* draws, clears, blits and maps skipped by name */
    unsigned skipped;
    bool writer_named; /* a draw skipped for the frame writer's refusal had its line */
    struct poulsback_reasons debug_sent; /* the skip messages sent to GL's debug output */
    /* the GPU's loss as this context reports it */
    struct poulsback_lost_view lost;
    /* Occlusion queries: the active one, the open frame's counters (the query each counts for), the
     * active query's (+ 1; 0: none yet), the blitter's pause, and the submitted frames' counters by
     * query slot. */
    struct poulsback_query *query_active, *frame_query[8];
    uint8_t frame_query_mask, query_vistest;
    bool query_paused;
    uint32_t query_next;
    struct poulsback_query_frame *query_frames;
    struct poulsback_mipmap_pass *mipmap_pass;
    /* GL_POLYGON_STIPPLE's pattern, and the 32 x 32 A8 texture that holds it for a height of ROWS
     * mod 32, or GL_LINE_STIPPLE's in every row: LINE is its 16 bits and bit 16 (CURRENT: it
     * does) */
    struct {
        uint32_t pattern[32], rows, line;
        struct pipe_resource *texture;
        bool current;
    } stipple;
    bool target_refused; /* a bound colour target without a form: fb is empty */
    /* borrowed during the packed-depth utility draw only */
    const struct pipe_blit_info *depth_copy;
    /* borrowed during a blit whose draw writes every texel of its level opaquely: the frame begins
     * cleared, not loaded */
    const struct pipe_blit_info *cover_copy;
    bool small_blit; /* during a blit's draw over less than wide_blit(), which leaves rows */
    /* the PBE's target in depth-only jobs, never a cbuf */
    struct pipe_resource *depth_only_sink;
    struct {
        struct pipe_resource *canonical, *native;
        unsigned level;
        bool active, submitted, resolving;
    } depth_mip;
    /* A colour level or face without target words, drawn through IMAGE: loaded before a frame draws
     * there and stored back after (docs/internals/mesa/index.md#cpu-routes). SURFACE, the caller's,
     * holds a reference. */
    struct {
        struct pipe_surface surface;
        struct pipe_resource *image;
        int error;
        bool loaded, written, leased, held, named;
    } colour_copy;
    struct pipe_resource *read_stage; /* the staged read's write-back image, grow-only */
    struct poulsback_wide wide;
    const uint32_t *buffers_in_parts; /* poulsback_resource_buffers_in_parts */
    /* per vertex buffer the bytes a draw fetches of one written in parts (copied_buffers), from its
     * preparation until it is in the frame */
    uint8_t copied[PB_VERTEX_BUFFERS][POULSBACK_COPIED_BYTES];
};
/* Binds the stage for a wide drawable of FB, the framebuffer to use into *STAGED: 1; 0 unbinds it
 * for any other framebuffer; negative without a stage or plane image. */
int poulsback_context_wide_bind(struct poulsback_context *, const struct pipe_framebuffer_state *fb,
                                struct pipe_framebuffer_state *staged);
/* Sets the context's viewport and scissor from the caller's, and what the viewport and the target
 * decide (VIEWPORT_PAST, VIEWPORT_APART, MASK_REACH). */
void poulsback_context_wide_states(struct poulsback_context *);
/* Sets S's gl_FragCoord offsets for the stage's origin. */
void poulsback_context_wide_fragment(const struct poulsback_context *,
                                     struct poulsback_fragment_state *s);
/* Before a draw: moves the stage over its mask, or over the pixels its vertices cover when the mask
 * is larger, submitting the open frame first. POULSBACK_WIDE_REPLAY: a rectangle no one stage
 * holds, to draw once per tile of W->tiles. Anything else is refused by name, never clipped at the
 * stage's edge. */
#define POULSBACK_WIDE_REPLAY 1
/* R in tiles of at most the stage's size: their count, 0 past four. */
unsigned poulsback_wide_tiles(const struct poulsback_wide_view *, const struct sgx535_rect *r,
                              struct sgx535_rect out[4]);
int poulsback_context_wide_draw(struct poulsback_context *, const struct pipe_draw_info *info,
                                const struct pipe_draw_start_count_bias *draws, unsigned n);
/* MASK's pixels inside the vertices' drawable bounds into *OUT; whether one stage holds them with
 * every vertex at -1024 to 2048 from the origin, inside the range past which the SGX535 clamps
 * positions without moving varyings. */
bool poulsback_wide_vertex_rect(const struct poulsback_wide_view *, const struct sgx535_rect *mask,
                                const float low[2], const float high[2], struct sgx535_rect *out);
/* Plans a clear inside S (NULL: the drawable), or refuses it before anything changes: *INNER is the
 * stage's part in stage pixels, *EMPTY when it has none; the 2D core fills the colour outside at
 * the commit. */
int poulsback_context_wide_clear(struct poulsback_context *, unsigned buffers, uint32_t colors,
                                 uint8_t stencil_mask, const struct pipe_scissor_state *s,
                                 const union pipe_color_union *value, double depth,
                                 unsigned stencil, struct pipe_scissor_state *inner, bool *empty);
/* After the stage's part of the clear, with its STATUS: a refused one drops the plan and leaves the
 * drawable unchanged; else the fills go as one job, pending when refused for capacity. */
int poulsback_context_wide_clear_commit(struct poulsback_context *, int status);
/* A draw's or part clear's depth and stencil use over MASK: -EOPNOTSUPP, named, where another plane
 * or context holds those pixels (docs/internals/mesa/frames.md#depth), else recorded. */
int poulsback_context_wide_plane_use(struct poulsback_context *, const struct sgx535_rect *mask,
                                     bool use_z, bool use_s, bool write_z, bool write_s);
/* Loads the stage from the drawable unless it holds those pixels. */
int poulsback_context_wide_load(struct poulsback_context *);
/* Stores pending fills and the pending stage into the drawable: 0 when none is left; a capacity
 * refusal keeps them pending, any other error is the caller's to stop the context with. */
int poulsback_context_wide_store(struct poulsback_context *);
/* Stores the stage after a job into it; a capacity refusal leaves it pending and returns 0. */
int poulsback_context_wide_frame_stored(struct poulsback_context *);
void poulsback_context_wide_release(struct poulsback_context *);
/* While not bound: keeps drawable, stage and planes as long as another holder keeps the drawable (a
 * pass into an FBO keeps the window's depth); one that only the context still references is stored
 * and released. */
void poulsback_context_wide_trim(struct poulsback_context *);
/* One 2D-core job into DST from SRC (DST for a fill), after this context's jobs; its fence becomes
 * the context's last. *PUBLICATION is the job's. */
int poulsback_context_image_job(struct poulsback_context *, struct pipe_resource *dst,
                                struct pipe_resource *src, const struct poulsback_engine_copy *copy,
                                enum poulsback_publication *publication);
int poulsback_context_stage_clear(struct poulsback_context *, unsigned buffers, double depth,
                                  unsigned stencil);
/* Loads the colour copy's image from its level unless it holds it already. */
int poulsback_context_colour_copy_load(struct poulsback_context *);
/* Stores the image back into its level after the frames that drew into it. */
int poulsback_context_colour_copy_store(struct poulsback_context *);
void poulsback_context_colour_copy_hold(struct poulsback_context *, int error);
int poulsback_context_depth_mip_prepare(struct poulsback_context *);
int poulsback_context_depth_mip_finish(struct poulsback_context *, bool submitted,
                                       struct pipe_fence_handle *);
bool poulsback_context_depth_copy_draw(const struct poulsback_context *c,
                                       const struct pipe_draw_info *info,
                                       const struct pipe_draw_start_count_bias *draws, unsigned n);
/* NULL when a utility frame's draw is one plain read of unit 0, written unchanged: its sample for a
 * raster-only job into *OUT (docs/internals/mesa/frames.md#raster-only-utility-frames); else the
 * rule it fails. */
const char *poulsback_context_utility_sample(const struct poulsback_context *c,
                                             const struct poulsback_fragment *fragment,
                                             const struct poulsback_fragment_texture *unit0,
                                             uint8_t counter, struct poulsback_frame_sample *out);
/* Makes the depth-only sink fit the framebuffer. A replaced one's storage lives until the jobs that
 * hold it end. */
int poulsback_context_depth_sink_prepare(struct poulsback_context *c);
struct pipe_resource *poulsback_context_create_target(struct pipe_screen *, unsigned width,
                                                      unsigned height, unsigned bind);
int poulsback_context_slice_prepare(struct poulsback_context *);
struct pipe_resource *poulsback_context_slice_target(struct poulsback_context *);
int poulsback_context_slice_load(struct poulsback_context *, struct poulsback_fragment_texture *,
                                 struct poulsback_texture_capture *, struct poulsback_fragment **,
                                 const char **refusal);
int poulsback_context_slice_submit(struct poulsback_context *, bool split,
                                   struct pipe_fence_handle *, enum poulsback_publication,
                                   int status);
int poulsback_context_slice_resolve(struct poulsback_context *);
int poulsback_context_slice_destroy(struct poulsback_context *);
/* As poulsback_ws_render_loss_noted, for the open slice's own render. */
void poulsback_context_slice_loss_noted(struct poulsback_context *);
int poulsback_context_slice_texture(struct pipe_resource *, unsigned level,
                                    struct poulsback_fragment_texture *,
                                    struct poulsback_texture_capture *, const char **refusal);
static inline bool poulsback_context_depth_only(const struct poulsback_context *c)
{
    return !c->fb.nr_cbufs && c->fb.zsbuf.texture;
}
static inline bool poulsback_framebuffer_level(const struct pipe_framebuffer_state *fb,
                                               const struct pipe_resource *r, unsigned level)
{
    const unsigned width = MAX2(r->width0 >> level, 1u), height = MAX2(r->height0 >> level, 1u);
    return fb->nr_cbufs == 1 && fb->width == width && fb->height == height &&
           fb->cbufs[0].texture == r && fb->cbufs[0].level == level && !fb->zsbuf.texture;
}
static inline bool poulsback_context_mipmap_target(const struct poulsback_context *c)
{
    const struct poulsback_mipmap_pass *pass = c->mipmap_pass;
    return pass && poulsback_framebuffer_level(&c->fb, pass->resource, pass->level);
}
static inline bool poulsback_context_cover_target(const struct poulsback_context *c)
{
    const struct pipe_blit_info *b = c->cover_copy;
    return b && poulsback_framebuffer_level(&c->fb, b->dst.resource, b->dst.level);
}
static inline uint64_t trace_clock(void)
{
    return poulsback_trace_on() ? (uint64_t)os_time_get_nano() : 0;
}
/* Draws the open draw, if any. */
void poulsback_context_draw_close(struct poulsback_context *);
/* The stride of the elements of VE that read buffer I: 0 when none does or each reads one row,
 * UINT32_MAX when they differ. */
uint32_t poulsback_context_vertex_stride(const struct state *ve, unsigned i);
/* Every hook but draw_vbo enters through ctx(), which draws the open draw with the state its calls
 * had. The exceptions: vertex buffers the open draw absorbs (vertex_buffers_taken), a setter that
 * changes nothing, and calls that change neither that state nor bytes the open draw reads
 * (map_buffer's unsynchronised maps, an unmap, a transfer's flush). */
static inline struct poulsback_context *ctx(struct pipe_context *p)
{
    struct poulsback_context *c = (struct poulsback_context *)p;
    if (c->open.count)
        poulsback_context_draw_close(c);
    return c;
}
/* For a context that stops or reports a reset. When a loss has been counted since its creation, its
 * other failed jobs count none. With none counted (an -EIO of storage that another context's
 * teardown holds) they still do, or the context would report no reset. */
void poulsback_context_loss_noted(struct poulsback_context *);
/* The first error stops the context. */
void poulsback_context_fail_at(struct poulsback_context *, int e, const char *function, int line);
#define fail(c, e) poulsback_context_fail_at((c), (e), __func__, __LINE__)
#define refuse(c, e) ((e) ? (fail((c), (e)), (e)) : 0)

void poulsback_context_state_init(struct poulsback_context *);
int poulsback_context_framebuffer_ready(struct poulsback_context *);
/* P NULL unbinds. */
void poulsback_context_bind_state(struct poulsback_context *, void *p, enum state_kind k);
void poulsback_context_release_state(struct poulsback_context *, struct state *);
void poulsback_context_frame_init(struct poulsback_context *);
bool poulsback_context_stencil_target(const struct poulsback_context *);
bool poulsback_context_target_supported(const struct poulsback_context *);
int poulsback_context_kept_frame_submit(struct poulsback_context *);
int poulsback_context_ensure_frame(struct poulsback_context *);
int poulsback_context_frame_start(struct poulsback_context *);
void poulsback_context_outcome(struct poulsback_context *, int error,
                               enum poulsback_metrics_skip operation);
/* Tells GL's debug output, while the application has it on, that WHAT was skipped for WHY. */
void poulsback_context_debug_skip(struct poulsback_context *, const char *what, const char *why);
/* Submits the open frame, if any. */
int poulsback_context_flush_frame(struct poulsback_context *);
/* Pending clears (docs/internals/mesa/frames.md#pending-clears). _defer, before a change to NEXT:
 * holds the open frame's whole colour clear and drops the frame when it holds nothing else (true).
 * _bind, before NEXT is bound: commits the held clears of its textures that a replay would not
 * reproduce. _replay, after it: the bound target's held clear starts the frame. _commit: renders
 * R's held clear (NULL: every one) before anything reads, maps, samples, copies, presents or fences
 * it. _release, at destroy after _commit: drops what is left. */
bool poulsback_context_clear_defer(struct poulsback_context *,
                                   const struct pipe_framebuffer_state *next);
int poulsback_context_pending_bind(struct poulsback_context *,
                                   const struct pipe_framebuffer_state *next);
void poulsback_context_pending_replay(struct poulsback_context *);
int poulsback_context_pending_commit(struct poulsback_context *, const struct pipe_resource *r);
void poulsback_context_pending_release(struct poulsback_context *);
/* Submits the open frame as one part of it: the next job goes on from its colour and scratch
 * depth. */
int poulsback_context_split_frame(struct poulsback_context *);
/* OBJECT: a frame object's shape, from the window and not the bound state. COLOUR: four words, for
 * a solid SHADE. */
int poulsback_context_frame_shape(struct poulsback_context *c, enum poulsback_frame_shade shade,
                                  const uint32_t *colour, bool object,
                                  struct poulsback_frame_shape *shape);
/* The object shape of a raw render into FB, from no other state. */
int poulsback_context_raw_shape(struct poulsback_context *c,
                                const struct pipe_framebuffer_state *fb,
                                struct poulsback_frame_shape *shape);
/* The solid template's colour. */
extern const uint32_t poulsback_template_uniforms[4];
const struct poulsback_fragment_state *poulsback_context_fragment_state(struct poulsback_context *,
                                                                        bool flat);
/* FACES: triangles; points and lines are culled by no face. */
int poulsback_context_draw_shape(struct poulsback_context *, bool solid, bool flat, bool faces,
                                 const struct poulsback_frame_shape **);
int poulsback_context_load(struct poulsback_context *c);
int poulsback_context_clear_object(struct poulsback_context *c, unsigned buffers, uint32_t colors,
                                   uint8_t stencil_mask, const struct pipe_scissor_state *s,
                                   const union pipe_color_union *value, double depth,
                                   unsigned stencil);
int poulsback_context_inert_object(struct poulsback_context *c);
/* Whether the open frame samples R. */
bool poulsback_context_samples(const struct poulsback_context *c, const struct pipe_resource *r);
int poulsback_context_textures_release(struct poulsback_context *c);
void poulsback_context_picture_ended(struct poulsback_context *c);
void poulsback_context_texture_units_release(struct poulsback_context *c);
/* Occlusion queries. _peek: a draw's counter (ISPB VISTEST and VISREG + 1; 0 outside a query)
 * without its side effects. The frame's query slot is UINT32_MAX without one. After the submit only
 * publication NOT cancels the frame's counts. */
void poulsback_context_query_init(struct poulsback_context *c);
uint8_t poulsback_context_query_counter_peek(const struct poulsback_context *c);
uint8_t poulsback_context_query_counter(struct poulsback_context *c);
int poulsback_context_query_submit(struct poulsback_context *c, uint32_t *slot);
void poulsback_context_query_frame(struct poulsback_context *c, uint32_t slot,
                                   struct pipe_fence_handle *fence,
                                   enum poulsback_publication publication);
void poulsback_context_query_destroy(struct poulsback_context *c);
/* The frame pixels at which the SGX535 holds a vertex on either axis; it moves one outside them to
 * their edge (docs/internals/mesa/frames.md#why-the-origin-stays). */
#define POULSBACK_VERTEX_LOW -1024.0f
#define POULSBACK_VERTEX_HIGH 3071.9375f
/* The MTE cuts a primitive at this multiple of the viewport's half size from its centre, not at its
 * edge (docs/hardware/3d.md#geometry-and-raster-conventions). */
#define POULSBACK_CLIP_BAND 1.5f
/* No pixel of a point or line lies farther than this from its centre or centre line, which the band
 * cuts: half of the largest size, that of a smooth point one pixel more, and the edge's rounding are
 * within the whole size. */
#define POULSBACK_SHAPE_REACH MAX2((float)POULSBACK_LINE_WIDTH_MAX, POULSBACK_POINT_SIZE_MAX)
/* Whether the viewport reaches the framebuffer. */
bool poulsback_context_viewport_reaches(const struct poulsback_context *c);
void poulsback_context_frame_closed(struct poulsback_context *c);
void poulsback_context_swapped(struct poulsback_context *c);
void poulsback_context_swap_depth_init(struct poulsback_context *c);
void poulsback_context_swap_depth_used(struct poulsback_context *c);
void poulsback_context_swap_depth_stencil(struct poulsback_context *c);
void poulsback_context_swap_depth_cleared(struct poulsback_context *c,
                                          const struct pipe_scissor_state *s, unsigned buffers,
                                          uint8_t stencil_mask);
void poulsback_context_swap_depth_accessed(struct poulsback_context *c, struct pipe_resource *r);
bool poulsback_context_swap_depth_unneeded(struct poulsback_context *c, bool window);
void poulsback_context_swap_depth_next(struct poulsback_context *c, struct pipe_resource *zs);
/* The bounds of EGL's partial-update damage on the bound window back buffer (top-down, half-open);
 * false: none (docs/internals/mesa/frames.md#region-frames). */
bool poulsback_context_damage(const struct poulsback_context *c, struct pipe_scissor_state *out);
const uint32_t *poulsback_context_draw_viewport(const struct poulsback_context *c, float units,
                                                uint32_t words[6]);
int poulsback_context_target_place(const struct poulsback_context *c,
                                   struct poulsback_ws_target *out);
int poulsback_context_level_target(const struct poulsback_context *c, struct pipe_resource *r,
                                   unsigned level, unsigned layer);
bool poulsback_context_copied_target(const struct poulsback_context *c,
                                     const struct pipe_framebuffer_state *fb);

/* Whether a split keeps the frame's depth exact: the engine has the attachment's F32Z scratch.
 * False for a frame without a depth attachment, which needs none. */
static inline bool depth_split_ready(struct poulsback_context *c)
{
    struct poulsback_ws_depth *depth = NULL;
    struct poulsback_ws_target place;
    bool ready = false;
    if (c->scene_depth_target &&
        !poulsback_resource_depth_acquire(c->scene_depth_target, c->render, &depth) && depth) {
        ready = !poulsback_context_target_place(c, &place) &&
                !poulsback_ws_render_split_ready(c->render, depth, &place,
                                                 poulsback_context_stencil_target(c));
        poulsback_ws_depth_unref(depth);
    }
    return ready;
}
#endif
