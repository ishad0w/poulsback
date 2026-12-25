// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's own state (poulsback_frame.h), shared by its two files:
 * poulsback_frame.c (frame state, templates, CPU draws, the frame's end) and
 * poulsback_frame_gpu.c (program places, pixel state, GPU draws). */
#ifndef POULSBACK_FRAME_PRIVATE_H
#define POULSBACK_FRAME_PRIVATE_H
#include "poulsback_frame.h"
#include "poulsback_selfcheck.h"
#include "poulsback_bo_uapi.h"
#include "sgx535_mesh.h"
#include "sgx535_mte_state.h"
#include "sgx535_background_object.h"
#include "sgx535_vertex.h"
#include <stdbool.h>
#include <stdint.h>

/* The engine's fixed layout (kernel/engine/poulsback_engine.c): the kernel owns the scene buffer,
 * DPM tables and parameter buffer and programs them itself. The builders only need them placed; no
 * user word refers to them. */
#define KERNEL_STORAGE (UINT64_C(1) << 32)
#define PARAMETER_VA 0x30000000u
#define PARAMETER_BYTES 0x02000000u
#define TABLES_VA 0x48000000u
#define ZLSCTL 0x480u  /* ISP_ZLSCTL in the raster stage */
#define IPFMISC 0x414u /* ISP_IPFMISC; PROCESSEMPTY (8) shades empty tiles with the background */
#define IPFMISC_PROCESSEMPTY 0x100u
#define SCENE_VA 0x4c000000u
#define CODE_VA 0x40000000u
#define PDS_EXEC_BASE 0x20000000u
/* Stand-ins for the frame state's one bind: each frame relocates its target and depth (PBE word,
 * depth registers), and each job's background object replaces BGOBJTAG, so the state's own
 * background is never fetched; its object's stand-in lies in the RASTGEOM window above the
 * parameter buffer. */
#define TARGET_STAND_IN 0xc0000000u
#define DEPTH_STAND_IN 0x50000000u
#define BACKGROUND_STAND_IN 0x3f000000u

/* The ordered constructor's TA stream: the mask and clear draws, 28 bytes per
 * draw, then the last-task STATE and TERMINATE (sgx535_mesh.c). */
#define TA_VIEW_HEADER 56u
#define TA_DEPTH_CLEAR 28u /* the view's second entry: the depth clear */
#define TA_ENTRY 28u
#define TA_TRAILER 12u
#define TA_COUNT 8u /* INDEXLIST word 0: 0x81400000 | index count */
/* A frame's stream opens with one of the view's two entries, and its INDEXLIST, the stream's first,
 * also carries IDXPRES3 (word 0 bit 23) and the WRAPCOUNT word (21:0, all ones: no wrap inside a
 * list's 22-bit count) after word 2. The draws' lists, all later, stay at five words without it;
 * what the hardware does with the counter in a list that omits the word is not measured. EMGD's
 * captured streams all start with the word. */
#define TA_WRAP 4u
#define TA_HEADER (TA_ENTRY + TA_WRAP)
#define INDEXLIST_PRES3 (UINT32_C(1) << 23)
#define INDEXLIST_WRAPCOUNT UINT32_C(0x003fffff)
#define TA_WRAP_AT (TA_COUNT + 12u) /* after word 0, 1 and 2 of the first list */
/* A CPU draw's list: words 2, 4 and 5 in its 28-byte entry. The template's zeros there mean one
 * input instance and one vertex per output partition. The partition is EMGD's for the draw's output
 * vertex, a 64-dword output partition holding 64 / dwords vertices: w4 PARTSIZE 31:28 is that minus
 * 1, w5 VERTEXSIZE 31:25 the vertex in 16-byte units, w5 VTXADVANCE 24:23 is min(PARTSIZE, 3), and
 * w2 max input instances - 1 (31:28) is 15 (16 instances, the maximum), since a partition larger
 * than the declared instances stalls the TA and overruns pixel attributes (HW-SHADER-013).
 *
 * The output vertex is the draw's input stride: position alone (4 dwords, PARTSIZE 15) or position
 * and colour (8 dwords, PARTSIZE 7). The MTE reads the vertices at the output selects' size, so
 * VERTEXSIZE and PARTSIZE must name the same size or every vertex after the first of a partition is
 * read at the wrong offset. */
#define TA_LIST_W2 (TA_COUNT + 8u)
#define TA_LIST_W4 (TA_COUNT + 12u)
#define TA_LIST_W5 (TA_COUNT + 16u)
#define CPU_PARTITION_DWORDS 64u
#define CPU_ADVANCE_MAX 3u
#define CPU_INSTANCES 15u /* the w2 field: instances - 1 */
_Static_assert(CPU_PARTITION_DWORDS / 4u - 1u <= CPU_INSTANCES,
               "a list's output partition holds no more vertices than its input instances");
/* A GPU draw's entry: the template's STATE, then TA_GPU_TAIL words: a
 * SECONDARY STATE per USE pipe and the INDEXLIST (words 0, 1, 2, 4, 5). */
#define TA_STATE 8u
#define TA_GPU_TAIL 9u
#define TA_GPU_ENTRY (TA_STATE + 4u * TA_GPU_TAIL)
/* A vertex PDS section holds the draw's program, then the mask draw's. */
#define VERTEX_PDS_DRAW 64u
/* The TA window: from offset 0 of the frame's PDS buffer the frame objects' vertex PDS sections,
 * then the pixel event, the PBE words and the TA stream, each after a 16-byte alignment. A draw's
 * charge holds its part at its largest, the fixed part the rest. */
#define TA_WINDOW                                                                                  \
    (POULSBACK_FRAME_GPU_PDS - (EVENT_BYTES + PBE_BYTES + 30u + TA_HEADER + TA_TRAILER))
#define WINDOW_GPU_DRAW (TA_GPU_ENTRY + DRAW_STATES * TA_STATE)
#define WINDOW_CPU_DRAW (VERTEX_PDS_DRAW + TA_ENTRY + TA_STATE)
/* A frame's foreground indices start after the six mask indices. */
#define FOREGROUND_INDICES 12u

/* Frame-state buffers: the roles of one bound single-draw frame. */
enum { FS_PDS, FS_USE_VERTEX, FS_USE_FRAGMENT, FS_VERTICES, FS_BOS };
/* Arenas of draw programs. A code chunk is one 32 KiB block: a PDS links to a
 * USE program in the block its owner starts in (sgx535_pds_use_link.c). */
enum { ARENA_PDS, ARENA_USE_VERTEX, ARENA_USE_FRAGMENT, ARENAS };
#define ARENA_CHUNKS 5u /* a code arena's: a first page (CODE_FIRST_CHUNK), then four code pages */
#define ARENA_PDS_CHUNKS 4u
#define ARENA_CODE_CHUNK 32768u
/* GPU draws' programs: chunks of one 32 KiB block each, placed once per program for the writer's
 * life (a full set empties between frames). A frame starts with PROGRAM_RESERVE places free
 * (programs_room) beside the programs placed before it; a frame that needs more places ends at a
 * boundary. */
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
enum { JOB_SLOT_PDS, JOB_SLOT_VERTICES, JOB_FS, JOB_INDICES = JOB_FS + FS_BOS, JOB_ARENAS };
_Static_assert(JOB_ARENAS + ARENAS * ARENA_CHUNKS + PROGRAM_CHUNKS + POULSBACK_FRAME_EXTRA_BOS +
                       5u + 2u + 1u + 1u <=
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
#define BACKGROUND_PDS_LEAF (SGX535_BACKGROUND_BYTES + 31u)
#define BACKGROUND_PDS_RESERVE (2u * BACKGROUND_PDS_LEAF)
#define EVENT_BYTES 256u
#define EVENT_SRCSELS 3u
#define PBE_BYTES 16u
/* The terminate PDS program as a frame copies it (task_copy): its slot, its record after it. */
#define TASK_PDS_BYTES 64u
/* The TERMINATE record (the TA control word TERMINATE, then the render clip box): its
 * first word, and the box's first tile column (31:24) and row (15:8) in its second. */
#define TERMINATE_WORD 0x2000u
#define TERM_START 0xff00ff00u

/* A relocation resolved per draw: the draw's vertices or vertex PDS. */
enum late_kind { LATE_VERTICES, LATE_VERTEX_PDS };
struct late {
    struct sgx535_task_packet_reloc r;
    uint32_t at, delta, kind;
};
#define LATES 4u
struct template
{
    bool built;
    uint8_t vertex_pds[VERTEX_PDS_DRAW], entry[TA_ENTRY];
    struct late vertex_pds_late[LATES], entry_late[LATES];
    uint32_t vertex_pds_lates, entry_lates, count_base;
};
struct group {
    poulsback_frame_shape shape; /* uniforms points at the copy */
    uint32_t key[64], key_words;
    uint32_t uniforms[SGX535_FRAGMENT_UNIFORM_WORDS];
    uint32_t stride; /* vertex bytes: 16 without inputs, else 32 */
    bool inputs, flat, normalized, clip;
    bool gpu_flat;        /* a GPU draw's flat colour: the fragment PDS iterates vertex 2 */
    struct template t[2]; /* the legacy (primary colour) and generic F32 families */
};
struct arena {
    struct poulsback_frame_bo bo[ARENA_CHUNKS];
    uint32_t count, current, used; /* chunks allocated; the one being filled */
};
struct state {
    uint32_t version, width, height, no_depth, stride;
    uint64_t depth_bytes;
    struct group *groups[GROUPS];
    struct group *last_group;
    uint32_t group_count;
    bool built;
    struct poulsback_frame_bo bo[FS_BOS];
    struct arena arena[ARENAS];
    /* The bound single-draw frame: draw templates check shared sections against its view. */
    struct sgx535_depth_window_mesh_ordered *source;
    const struct sgx535_depth_window_mesh_ordered_view *view;
    /* The frame's possible stream headers: the mask entry, the depth clear */
    uint8_t ta_mask[TA_HEADER], ta_clear[TA_HEADER], ta_trailer[TA_TRAILER];
    uint8_t event[EVENT_BYTES], pbe[PBE_BYTES];
    uint32_t event_bytes;
    struct late event_pbe[LATES];
    uint32_t event_pbes;
    /* The event PDS's link to its two PIXELBE messages (one word, three masks), and where
     * FS_USE_FRAGMENT holds copies of that pair whose final emit selects SRCSEL 1..3
     * (EVENT_SRCSELS 16-byte copies; 0: none built). */
    struct late event_use[3];
    uint32_t event_uses, srcsel_at;
    struct sgx535_task_packet_reloc pbe_target;
    uint32_t pbe_target_at;
    /* The terminate PDS program and its 2-word TERMINATE record (the TERMINATE word, then the
     * render clip's tile box), copied per region frame whose box starts away from the origin:
     * the program's DMA address of the record and the TA trailer's address of the program.
     * term_pds_bytes 0: the state's terminate did not match (state_terminate), so its region
     * frames render every tile from the origin. */
    uint8_t term_pds[TASK_PDS_BYTES], term[8];
    uint32_t term_pds_bytes;
    struct late term_record, term_trailer;
    struct poulsback_submit_reg ta[POULSBACK_SUBMIT_MAX_REGS], raster[POULSBACK_SUBMIT_MAX_REGS];
    uint32_t ta_count, raster_count, ta_stream_reg, event_reg, depth_regs;
    uint64_t last_use;
};
/* A draw's own TA STATE entries: one, or two when its record does not fit one
 * state task (record_split). */
#define DRAW_STATES 2u
struct draw_state {
    uint32_t word[DRAW_STATES * TA_STATE / 4u], count;
};
struct draw {
    struct group *g;
    uint32_t offset, count;
    bool gpu, pixel; /* pixel: the draw's own TA state follows the group's */
    uint32_t tail[TA_GPU_TAIL];
    struct draw_state state;
};
static inline uint32_t own_state_bytes(const struct draw *d)
{
    return d->pixel ? TA_STATE * d->state.count : 0;
}
static inline uint32_t draw_ta_bytes(const struct draw *d)
{
    return (d->gpu ? TA_GPU_ENTRY : TA_ENTRY) + own_state_bytes(d);
}
/* Every draw takes at least TA_GPU_ENTRY of the window. */
_Static_assert((POULSBACK_FRAME_MAX_DRAWS + 1u) * TA_GPU_ENTRY > TA_WINDOW,
               "the TA window is full before the draw table");
_Static_assert(POULSBACK_FRAME_WINDOW_DRAWS == TA_WINDOW / WINDOW_GPU_DRAW,
               "an empty window's draws");
struct program_place {
    uint64_t id;
    uint32_t chunk, offset;
};
/* A pixel state of the open frame by what makes it (pixel_state): a draw
 * that has an earlier draw's names that draw's state task, as EMGD sends a
 * state only when it changes. */
#define PIXEL_STATES 64u
#define MEMO_KEY                                                                                   \
    (11u + POULSBACK_FRAME_FRAGMENT_ITERATIONS + 6u + 128u + 2u +                                  \
     3u * POULSBACK_FRAME_FRAGMENT_ITERATIONS + POULSBACK_FRAME_FRAGMENT_TEXTURES + 7u)
struct pixel_memo {
    uint32_t epoch, words;
    uint32_t key[MEMO_KEY];
    struct draw_state state;
};
struct poulsback_frame_writer {
    struct poulsback_frame_bo_ops ops;
    struct poulsback_frame_bo indices;
    struct state *states[STATES];
    uint64_t state_code; /* the states' CODE bytes (STATE_CODE_BYTES) */
    uint64_t frames;
    struct poulsback_frame_bo program[PROGRAM_CHUNKS];
    uint32_t program_chunks, program_current, program_used, places;
    struct program_place place[PROGRAMS];
    uint16_t place_hash[PLACE_HASH];
    /* The open frame. */
    bool open, f32, load, prepared, prepared_f32;
    const struct poulsback_frame_bo *load_code, *load_object;
    const struct poulsback_frame_bo *cont_code, *cont_object;
    struct state *fs;
    struct poulsback_frame_bo pds, vertices, background_code, background_object;
    bool clear_captured;
    uint32_t clear_argb;
    /* the frame's first draw's sample; a later draw drops it */
    bool sampled;
    struct poulsback_frame_sample sample;
    uint32_t draw_count, vertex_bytes, gpu_pds_bytes, extra_count;
    /* a draw's vertex program samples textures: SUBMIT without TA_NO_TEXTURES */
    bool ta_samples;
    uint32_t window_bytes; /* the draws' part of the TA window */
    /* only the caller starts it over */
    struct poulsback_frame_use use;
    /* POULSBACK_SELFCHECK: the last preparation's ends (draw count, stream and PDS cursors,
     * program places) its planned draws stay within */
    struct {
        uint32_t draws, stream, pds, places;
    } plan;
    uint32_t extra[POULSBACK_FRAME_EXTRA_BOS];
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
        const poulsback_frame_shape *shape; /* NULL once taken */
        struct group *g;
        bool gpu_flat;
    } resolved[POULSBACK_FRAME_MAX_DRAWS];
    uint32_t resolved_count, resolved_next;
    /* A region frame's groups, draw by draw, while poulsback_frame_end builds them */
    struct group *region[POULSBACK_FRAME_MAX_DRAWS];
    /* the frame's last pixel state, its fragment's id and generation and its
     * outputs: a draw that has them all sends it again with no key built */
    const struct poulsback_frame_fragment *last_fragment;
    uint64_t last_id;
    uint32_t last_generation, last_outputs[2];
    struct draw_state last_state;
    bool last_outputs_set;
    /* the SECONDARY program of the frame's last named vertex constants (constants_serial, 0:
     * none) */
    struct {
        uint64_t program, va;
        uint32_t serial, data_words;
    } secondary;
};

static inline uint32_t align(uint32_t n, uint32_t a)
{
    return (n + a - 1u) & ~(a - 1u);
}
static inline uint32_t code_bank(uint64_t va, uint32_t data_master)
{
    return 3u + 2u * (uint32_t)((va - CODE_VA) / 0x80000u) + data_master;
}
/* POULSBACK_SELFCHECK: a planned draw about to be appended, with BYTES more stream, uses no more
 * than the plan reserved. */
static inline bool within_plan(const struct poulsback_frame_writer *w, uint32_t bytes)
{
    return !w->prepared || w->draw_count >= w->plan.draws ||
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
/* The frame state and group of a draw of SHAPE for the draw writers: resolved by the last prepare,
 * else found or made. 0, or a negative errno (the draw is refused). */
int poulsback_frame_group_for(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                              bool gpu_flat, struct state **fs, struct group **g);
bool poulsback_frame_space_plan(const struct poulsback_frame_writer *,
                                const struct poulsback_frame_space *,
                                struct poulsback_frame_space *);
/* Whether one more GPU draw in a frame with draws fits even by the most it can use, its programs
 * placed already: then poulsback_frame_space_plan, whose sums and searches cost far more, could only
 * agree and there is no program to prepare. *STREAM_BYTES and *GPU_PDS_BYTES: that most. False says
 * nothing: ask the plan. */
bool poulsback_frame_space_quick(const struct poulsback_frame_writer *,
                                 const struct poulsback_frame_space *, uint32_t *stream_bytes,
                                 uint32_t *gpu_pds_bytes);
/* POULSBACK_SELFCHECK: the plan of a draw taken so needs no more and no program to place. */
bool poulsback_frame_quick_agrees(const struct poulsback_frame_writer *,
                                  const struct poulsback_frame_space *planned,
                                  uint32_t stream_bytes, uint32_t gpu_pds_bytes);
int poulsback_frame_programs_prepare(struct poulsback_frame_writer *,
                                     const struct poulsback_frame_space *);
/* A CPU draw's own ISP state record (IN's ISP groups) into X. */
int poulsback_frame_cpu_state(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_vertices *in, struct draw *x);
#endif
