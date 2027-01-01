// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's own state (poulsback_frame.h), shared by its two files:
 * poulsback_frame.c (frame states, kinds of draw, CPU draws, the frame's end) and
 * poulsback_frame_gpu.c (program places, pixel state, GPU draws). */
#ifndef POULSBACK_FRAME_PRIVATE_H
#define POULSBACK_FRAME_PRIVATE_H
#include "poulsback_frame.h"
#include "poulsback_selfcheck.h"
#include "poulsback_bo_uapi.h"
#include "sgx535_frame_emit.h"
#include "sgx535_mte_state.h"
#include "sgx535_vertex.h"
#include "sgx535_vertex_pds.h"
#include <stdbool.h>
#include <stdint.h>

/* The TA stream: its header, the draws' entries and the scene's end. An entry is the kind's STATE,
 * the draw's own STATEs and its list; a CPU draw's list is one INDEXLIST. */
#define TA_HEADER (4u * SGX535_FRAME_HEADER_WORDS)
#define TA_STATE (4u * SGX535_FRAME_ENTRY_WORDS)
#define TA_ENTRY (TA_STATE + 4u * SGX535_FRAME_LIST_WORDS)
#define TA_TRAILER (4u * SGX535_FRAME_END_WORDS)
#define TA_GPU_ENTRY (TA_STATE + 4u * SGX_FRAME_GPU_LIST_WORDS)
#define VERTEX_PDS_DRAW (4u * SGX535_FRAME_VERTEX_PDS_WORDS)
/* The TA window: from offset 0 of the frame's PDS buffer the vertex PDS programs of the CPU draws,
 * then the program of a tile's end with the core's words for the target, then the TA stream. A
 * draw's charge holds its part at its largest, the fixed part the rest. */
#define PBE_BYTES 16u
#define EVENT_RESERVE 256u /* the pixel event at its largest */
#define TA_WINDOW                                                                                  \
    (POULSBACK_FRAME_GPU_PDS - (EVENT_RESERVE + PBE_BYTES + 30u + TA_HEADER + TA_TRAILER))
_Static_assert(SGX_FRAME_EVENT_BYTES +
                       4u * (SGX_FRAME_HEADER_WORDS + SGX_FRAME_END_WORDS +
                             SGX_FRAME_AFTER_POINTS_WORDS) +
                       30u <=
                   POULSBACK_FRAME_GPU_PDS - TA_WINDOW,
               "the fixed part on either core, and the words after points that pass the window");
#define WINDOW_GPU_DRAW (TA_GPU_ENTRY + DRAW_STATES * TA_STATE)

/* Arenas of the kinds' parts, one of each memory but the vertices'. A code chunk is one 32 KiB
 * block: a PDS links to a USE program in the block its owner starts in (sgx535_pds_use_link.c). */
#define ARENAS SGX535_FRAME_VERTICES
#define ARENA_CHUNKS 5u /* a code arena's: a first page (CODE_FIRST_CHUNK), then four code pages */
#define ARENA_PDS_CHUNKS 4u
#define ARENA_CODE_CHUNK 32768u
/* GPU draws' programs: chunks of one 32 KiB block each, placed once per program for the writer's
 * life (a full set empties between frames). A frame starts with PROGRAM_RESERVE places free
 * (poulsback_frame_programs_prepare) beside the programs placed before it; a frame that needs more
 * places ends at a boundary. */
#define PROGRAM_CHUNKS 5u /* a first page (CODE_FIRST_CHUNK), then four code pages */
#define PROGRAM_CHUNK 32768u
/* The first chunk of a code arena and of the GPU programs is one page, the later ones a whole 32
 * KiB code page: a file's CODE range is six 512 KiB windows (3 MiB), which many contexts share. A
 * CODE BO is aligned to its power-of-two size, so a page chunk lies inside one code page, as the
 * PDS-to-USE link requires (sgx535_pds_use_link.c). A program larger than the first chunk goes to
 * the second. */
#define CODE_FIRST_CHUNK 4096u
static inline uint32_t code_chunk_bytes(uint32_t chunk, uint32_t whole)
{
    return chunk ? whole : CODE_FIRST_CHUNK;
}
#define PROGRAMS 1024u
#define PROGRAM_RESERVE 512u
_Static_assert(PROGRAMS > PROGRAM_RESERVE, "a frame's reserve of places");
/* The places by program ID: open addressing over place index + 1, at most half full. */
#define PLACE_HASH 2048u
_Static_assert(PLACE_HASH >= 2u * PROGRAMS && !(PLACE_HASH & (PLACE_HASH - 1u)), "the place hash");
#define NOP_END_ID UINT64_MAX
#define STATE_EMIT_ID (UINT64_MAX - 1u) /* the TA state records' copy-and-emit program */
/* SUBMIT's BO list, in order: the slot's two, the frame state's, the index buffer, the arenas'
 * chunks, the program chunks, the GPU draws' buffers, a sampled background's code and object, then
 * depth and target (both written) and a split chain's scratch; after them the continuation's code
 * and object, the engine's query BO and its frame slot's witness BO, whose places every frame
 * keeps. */
enum {
    JOB_SLOT_PDS,
    JOB_SLOT_VERTICES,
    JOB_FS,
    JOB_INDICES = JOB_FS + SGX535_FRAME_MEMORIES,
    JOB_ARENAS
};
/* Only the kinds' arenas share places with extra BOs. Keep every program chunk, depth,
 * continuation, query and witness place even if a frame has not used it yet. */
#define FRAME_BO_POOL (POULSBACK_FRAME_EXTRA_BOS + ARENAS * ARENA_CHUNKS)
_Static_assert(JOB_ARENAS + PROGRAM_CHUNKS + FRAME_BO_POOL + 5u + 2u + 1u + 1u <=
                   POULSBACK_SUBMIT_MAX_BOS,
               "BO list");

/* Frame states by frame size (state_is): a mipmap chain's levels, the texture it was copied into
 * and the window each have one, and a cache shorter than such a frame sequence would rebuild every
 * state each time. Their CODE BOs stay within STATE_CODE_BYTES, four states' arenas at their most:
 * a state's CODE allocation first evicts the least recently used other states (state_alloc). */
#define STATES 16u
#define STATE_CODE_BYTES (4u * 2u * (CODE_FIRST_CHUNK + (ARENA_CHUNKS - 1u) * ARENA_CODE_CHUNK))
#define GROUPS 256u
/* Two placed background leaves at the dynamic PDS tail, including
 * alignment: the frame's background, then its continuation. */
#define BACKGROUND_PDS_SECOND 192u
#define BACKGROUND_PDS_RESERVE (2u * (BACKGROUND_PDS_SECOND + 31u))
/* A region frame's own terminate state task: its slot, its record after it. */
#define TASK_PDS_BYTES 64u
struct group {
    struct poulsback_frame_shape shape;
    /* INPUTS: a colour, four F32 components in TC0, which a backend program iterates (V0 exchanges
     * R and B; docs/internals/compiler/fragment.md#window-integration). */
    bool inputs, built;
    struct sgx535_frame_kind kind;
};
struct arena {
    struct poulsback_frame_bo bo[ARENA_CHUNKS];
    uint32_t count, current, used; /* chunks allocated; the one being filled */
};
struct state {
    uint32_t width, height, stride;
    bool no_depth;
    struct group *groups[GROUPS];
    struct group *last_group;
    uint32_t group_count;
    bool built;
    struct poulsback_frame_bo bo[SGX535_FRAME_MEMORIES];
    struct arena arena[ARENAS];
    struct sgx535_frame_state words;
    uint64_t last_use;
};
/* A draw's own TA STATE entries: one, or two when its record does not fit one
 * state task (record_split). */
#define DRAW_STATES 2u
struct draw_state {
    uint32_t word[DRAW_STATES * TA_STATE / 4u];
    uint16_t count, groups; /* GROUPS: that the record has, sgx535_mte_group's bits */
};
/* The state that the stream leaves out of a GPU draw because the core still has it from the draw
 * before (sgx_frame_core.keeps_draw). */
enum {
    KEPT_KIND = 1,   /* the group's, under a state of its own that sends all that changed */
    KEPT_STATE = 2,  /* the group's and its own, both as before */
    AFTER_POINTS = 4 /* nothing: the frame state's words after points stand before it */
};
struct draw {
    struct group *g;
    uint32_t offset, count;
    bool gpu, pixel; /* pixel: the draw's own TA state follows the group's */
    uint8_t kept;    /* KEPT_* or AFTER_POINTS, 0: all is in the stream */
    uint32_t tail_words;
    uint32_t tail[SGX_FRAME_GPU_LIST_WORDS];
    struct draw_state state;
};
static inline uint32_t own_state_bytes(const struct draw *d)
{
    return d->pixel ? TA_STATE * d->state.count : 0;
}
/* The most of the stream that D takes. */
static inline uint32_t draw_ta_bytes(const struct sgx_frame_core *core, const struct draw *d)
{
    return (d->gpu ? TA_GPU_ENTRY : TA_STATE + 4u * core->cpu_list_words) + own_state_bytes(d);
}
/* The most of the window that a CPU draw takes. */
static inline uint32_t window_cpu_draw(const struct sgx_frame_core *core)
{
    return VERTEX_PDS_DRAW + 2u * TA_STATE + 4u * core->cpu_list_words;
}
/* Every draw takes at least TA_GPU_ENTRY of the window. */
_Static_assert((POULSBACK_FRAME_MAX_DRAWS + 1u) * TA_GPU_ENTRY > TA_WINDOW,
               "the TA window is full before the draw table");
_Static_assert(POULSBACK_FRAME_WINDOW_DRAWS == TA_WINDOW / WINDOW_GPU_DRAW,
               "an empty window's draws");
struct program_place {
    uint64_t id;
    uint32_t chunk, offset;
    uint32_t link[2]; /* a vertex task's and a pixel task's */
};
/* A pixel state of the open frame by what makes it (pixel_state): a draw
 * that has an earlier draw's names that draw's state task, as EMGD sends a
 * state only when it changes. */
#define PIXEL_STATES 64u
#define MEMO_KEY                                                                                   \
    (12u + POULSBACK_FRAME_FRAGMENT_ITERATIONS + 6u + 128u + 2u +                                  \
     4u * POULSBACK_FRAME_FRAGMENT_ITERATIONS + POULSBACK_FRAME_FRAGMENT_TEXTURES + 7u)
struct pixel_memo {
    uint32_t epoch, words;
    uint32_t key[MEMO_KEY];
    struct draw_state state;
};
struct poulsback_frame_writer {
    struct poulsback_frame_bo_ops ops;
    const struct sgx_frame_core *core;
    struct poulsback_frame_bo indices;
    struct state *states[STATES];
    uint64_t state_code; /* the states' CODE bytes (STATE_CODE_BYTES) */
    uint64_t frames;
    uint32_t state_builds; /* frame states built, those built again among them */
    struct poulsback_frame_bo program[PROGRAM_CHUNKS];
    uint32_t program_chunks, program_current, program_used, places;
    struct program_place place[PROGRAMS];
    uint16_t place_hash[PLACE_HASH];
    /* The open frame. */
    bool open, load, prepared;
    const struct poulsback_frame_bo *load_code, *load_object;
    const struct poulsback_frame_bo *cont_code, *cont_object;
    struct state *fs;
    struct poulsback_frame_bo pds, vertices, background_code, background_object;
    bool clear_captured;
    uint32_t clear_argb;
    uint32_t offset[3]; /* poulsback_frame_offset */
    /* the frame's first draw's sample; a later draw drops it */
    bool sampled;
    struct poulsback_frame_sample sample;
    uint32_t draw_count, vertex_bytes, gpu_pds_bytes, extra_count;
    /* a draw's vertex program samples textures: SUBMIT without TA_NO_TEXTURES */
    bool ta_samples;
    /* The draws' part of the TA window. Nobody asks for the words after points beforehand: the last
     * draw may pass the window's end by them, for which the fixed part has room. */
    uint32_t window_bytes;
    uint32_t after_points_bytes; /* of all words after points in the frame */
    bool points;                 /* the last GPU draw was one of points; only with KEEPS_DRAW */
    /* only the caller starts it over */
    struct poulsback_frame_use use;
    /* POULSBACK_SELFCHECK: the last preparation's ends (draw count, stream and PDS cursors,
     * program places) its planned draws stay within */
    struct {
        uint32_t draws, stream, pds, places;
    } plan;
    uint32_t extra[FRAME_BO_POOL];
    uint16_t extra_slot[16]; /* where a handle was in EXTRA, by its low bits: a hint */
    struct draw draws[POULSBACK_FRAME_MAX_DRAWS];
    struct pixel_memo memo[PIXEL_STATES];
    uint32_t memo_epoch;
#define VPDS_MEMOS 16u
    struct {
        bool valid;
        struct sgx535_vertex_pds_layout layout;
        struct sgx535_vertex_pds vpds;
    } vpds_memo[VPDS_MEMOS];
    /* What the last prepare resolved for its operation's draws: each draw takes its item's group
     * instead of finding it again. Valid while the frame is prepared. Every entry before
     * resolved_next is taken. */
    struct {
        const struct poulsback_frame_shape *shape; /* NULL once taken */
        struct group *g;
    } resolved[POULSBACK_FRAME_MAX_DRAWS];
    uint32_t resolved_count, resolved_next;
    /* A region frame's groups, draw by draw, while poulsback_frame_end builds them */
    struct group *region[POULSBACK_FRAME_MAX_DRAWS];
    /* the frame's last pixel state, its fragment's id and generation and its
     * outputs: a draw that has them all sends it again with no key built */
    const struct poulsback_frame_fragment *last_fragment;
    uint64_t last_id;
    uint32_t last_generation, last_outputs[SGX_FRAME_OUTPUT_WORDS];
    struct draw_state last_state;
    bool last_outputs_set;
    /* the SECONDARY program of the last draw's vertex constants, which a draw of the same program
     * and constants_serial takes again; serial 0: the constants had no name, none does */
    struct {
        uint64_t program;
        uint32_t serial;
        struct sgx_frame_constants at;
    } secondary;
};

/* The first draw may still build kinds. A following reservation beyond the
 * guaranteed places may use only kinds already built for this frame state. */
static inline uint32_t frame_extra_limit(const struct poulsback_frame_writer *w)
{
    if (!w->fs || !w->draw_count)
        return POULSBACK_FRAME_EXTRA_BOS;
    uint32_t free = FRAME_BO_POOL;
    for (unsigned i = 0; i < ARENAS; i++)
        free -= w->fs->arena[i].count;
    return free;
}

static inline uint32_t align(uint32_t n, uint32_t a)
{
    return (n + a - 1u) & ~(a - 1u);
}
/* POULSBACK_SELFCHECK: a draw about to be appended, with BYTES more stream, uses no more
 * than the plan reserved. */
static inline bool within_plan(const struct poulsback_frame_writer *w, uint32_t bytes)
{
    return w->draw_count >= w->plan.draws ||
           (w->vertex_bytes + bytes <= w->plan.stream && w->gpu_pds_bytes <= w->plan.pds &&
            w->places == w->plan.places);
}
/* An appended draw in the frame's use: its ISP words use (ZS) or may write (WRITTEN) depth or
 * stencil, and COVER is the target pixels it can write (NULL: any). */
static inline void use_draw(struct poulsback_frame_writer *w, bool zs, bool written,
                            const struct sgx535_rect *cover)
{
    struct sgx535_rect *b = &w->use.box;
    w->use.zs |= zs;
    w->use.zs_written |= written;
    if (!cover)
        w->use.whole = true;
    else if (cover->x0 < cover->x1 && cover->y0 < cover->y1) {
        if (b->x0 >= b->x1 || b->y0 >= b->y1)
            *b = *cover;
        else
            *b = (struct sgx535_rect){
                cover->x0 < b->x0 ? cover->x0 : b->x0, cover->y0 < b->y0 ? cover->y0 : b->y0,
                cover->x1 > b->x1 ? cover->x1 : b->x1, cover->y1 > b->y1 ? cover->y1 : b->y1};
    }
}
/* The group the last prepare resolved for a draw of SHAPE, taken once; NULL: none, and the draw is
 * refused. */
struct group *poulsback_frame_resolved(struct poulsback_frame_writer *w,
                                       const struct poulsback_frame_shape *s);
/* The most an operation can take of the frame, the caller's stream bytes included: STREAM and PDS
 * with every alignment gap, its draws' BOs and programs, each once, the programs in placement order,
 * nop and emit programs included. */
#define FRAME_PLAN_PROGRAMS 8u
struct poulsback_frame_plan {
    uint32_t stream_bytes, gpu_pds_bytes;
    uint32_t bo_count, program_count, total_extra;
    uint32_t bo[POULSBACK_FRAME_EXTRA_BOS];
    struct poulsback_frame_gpu_program program[FRAME_PLAN_PROGRAMS];
};
/* The plan of an operation, and whether the frame has room for it; false may leave the plan half
 * made. */
bool poulsback_frame_space_plan(const struct poulsback_frame_writer *,
                                const struct poulsback_frame_space *,
                                struct poulsback_frame_plan *);
/* Whether one more GPU draw in a frame with draws fits even by the most it can use, its programs
 * placed already: then poulsback_frame_space_plan, whose sums and searches cost far more, could only
 * agree and there is no program to prepare. *STREAM_BYTES and *GPU_PDS_BYTES: that most. False says
 * nothing: ask the plan. */
bool poulsback_frame_space_quick(const struct poulsback_frame_writer *,
                                 const struct poulsback_frame_space *, uint32_t *stream_bytes,
                                 uint32_t *gpu_pds_bytes);
/* POULSBACK_SELFCHECK: the plan of a draw taken so needs no more and no program to place. */
bool poulsback_frame_quick_agrees(const struct poulsback_frame_writer *,
                                  const struct poulsback_frame_plan *planned, uint32_t stream_bytes,
                                  uint32_t gpu_pds_bytes);
int poulsback_frame_programs_prepare(struct poulsback_frame_writer *,
                                     const struct poulsback_frame_plan *);
/* A CPU draw's own ISP state record (IN's ISP groups) into X. */
int poulsback_frame_cpu_state(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_vertices *in, struct draw *x);
#endif
