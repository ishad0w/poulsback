// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the frame writer asks of its core: the words that differ between the SGX535 and the SGX545
 * and the functions that write them (docs/architecture/gpu-cores.md#the-frames-core). A name with
 * sgx535_ is a type of both. */
#ifndef SGX_FRAME_CORE_H
#define SGX_FRAME_CORE_H
#include "poulsback_frame.h"
#include "poulsback_frame_desc.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_texture_words.h"
#include "sgx535_use_encode.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SGX_FRAME_CODE_VA 0x40000000u
/* A PDS program at VA as a record names it: 24 bits of 16-byte units from PDS_EXEC_BASE, under its
 * data size. */
#define SGX535_FRAME_PDS_EXEC_BASE 0x20000000u
static inline uint32_t sgx535_frame_pds_word(uint64_t va, uint32_t data_words)
{
    return (uint32_t)((va - SGX535_FRAME_PDS_EXEC_BASE) >> 4 & 0xffffffu) | data_words / 4u << 26;
}

/* The memory that a frame's lasting words take: PDS programs with the records they send, vertex and
 * fragment programs, and a frame state's vertices. */
enum sgx535_frame_memory {
    SGX535_FRAME_PDS,
    SGX535_FRAME_VERTEX_CODE,
    SGX535_FRAME_FRAGMENT_CODE,
    SGX535_FRAME_VERTICES,
    SGX535_FRAME_MEMORIES
};
#define SGX535_FRAME_STATE_BYTES 4096u /* a frame state's BO of each memory */
#define SGX535_FRAME_ENTRY_WORDS 2u    /* a TA STATE entry */
#define SGX535_FRAME_LIST_WORDS 5u     /* an INDEXLIST */
#define SGX535_FRAME_HEADER_WORDS (SGX535_FRAME_ENTRY_WORDS + SGX535_FRAME_LIST_WORDS + 1u)
#define SGX535_FRAME_END_WORDS 3u
/* The most words of a stream before and after its draws, on either core. */
#define SGX_FRAME_HEADER_WORDS 10u
#define SGX_FRAME_END_WORDS 5u
/* The most words of a stream between points and the draw after them, on either core. */
#define SGX_FRAME_AFTER_POINTS_WORDS 10u
/* What all frames of one size share, as the words and links that name it. */
struct sgx535_frame_state {
    bool colours;         /* COPY takes a position and a colour, else a position alone */
    uint32_t copy;        /* the vertex program that passes a CPU draw's input on */
    uint32_t draw_emit;   /* the emit of a draw's record */
    uint32_t terminate;   /* the emit of the TERMINATE record */
    uint32_t pass_end;    /* the pixel event's on a PTOFF */
    uint32_t tile_out[2]; /* its two PIXELBE messages, the final one with SRCSEL 0 or 1 */
    uint32_t halt;        /* the PDS program of no constants, as a record names it */
    /* what a pixel state without constants names for them */
    uint32_t no_constants;
    uint32_t idle[SGX535_FRAME_ENTRY_WORDS]; /* the STATE entry of a draw without constants */
    /* the SGX545's: the emit of the opening's record and the clip rectangle, in tiles less one */
    uint32_t open_emit, clip[2];
    /* A TA stream's first words, a fullscreen object's: the one that sets the ISP's draw mask, or
     * the one that clears depth to 1. */
    uint32_t mask[SGX_FRAME_HEADER_WORDS], clear[SGX_FRAME_HEADER_WORDS];
    uint32_t after_points[SGX_FRAME_AFTER_POINTS_WORDS]; /* sgx_frame_core.after_points_words */
    uint32_t end[SGX_FRAME_END_WORDS]; /* the end of a scene rendered from the origin */
};
/* The parts of the state that a kind of draw keeps (sgx535_frame_kind). */
enum sgx535_frame_part {
    SGX535_FRAME_COPY,
    SGX535_FRAME_PROGRAM,
    SGX535_FRAME_NO_PROGRAM,
    SGX535_FRAME_PIXEL_PDS,
    SGX535_FRAME_TASK,
    SGX535_FRAME_RECORD,
    SGX535_FRAME_CONSTANTS,
    SGX535_FRAME_PARTS
};
struct sgx535_frame_place {
    const struct poulsback_frame_bo *bo;
    uint32_t offset;
};
#define SGX535_FRAME_VERTEX_PDS_WORDS 16u
struct sgx535_frame_kind {
    uint32_t entry[SGX535_FRAME_ENTRY_WORDS]; /* the TA STATE entry that sends its state */
    /* without inputs: a CPU draw's vertex PDS program, but for the address of its vertices */
    uint32_t vertex_pds[SGX535_FRAME_VERTEX_PDS_WORDS];
};
/* Where a job's per-frame words lie: the TA stream and the pixel event's program in the BO at PDS,
 * the background's object at the start of the one at OBJECT. */
struct sgx535_frame_places {
    uint32_t pds, stream_at, event_at, object;
};

/* A part of a kind: its memory, its bytes for draws without and with inputs (0: they have none) and
 * its alignment. */
struct sgx_frame_part {
    uint8_t memory, bytes[2], alignment;
};
/* The most words of a CPU draw's part of the stream after its state, on either core. */
#define SGX_FRAME_CPU_LIST_WORDS 7u
/* The bytes of the end-of-tile event's program with the target's words, on either core. */
#define SGX_FRAME_EVENT_BYTES 176u

/* The dwords of an input vertex, in whole vec4s, and of an output vertex, the program's
 * temporaries, and the vertex PDS program with its data size. */
struct sgx535_frame_vertex_task {
    uint32_t inputs, outputs, temps, data_words;
    uint64_t pds;
};

/* A draw's constants: their program and its data size. */
struct sgx_frame_constants {
    uint64_t pds;
    uint32_t data_words;
};
/* The words of a draw's outputs that its state record sends: the selection, the sizes, and the
 * control word where that one depends on the outputs, else 0. */
enum { SGX_FRAME_SELECTION, SGX_FRAME_SIZES, SGX_FRAME_CONTROL, SGX_FRAME_OUTPUT_WORDS };
/* The most words of a GPU draw's part of the stream after its state, on either core. */
#define SGX_FRAME_GPU_LIST_WORDS 9u
/* The most instructions of end_program, on either core. */
#define SGX_FRAME_END_INSTRUCTIONS 5u
/* What use_link gives for a program that no task can start. */
#define SGX_FRAME_NO_LINK UINT32_MAX

/* What a core cannot draw yet. A client refuses it by name before a frame takes it. */
enum sgx_frame_lack {
    SGX_FRAME_LACKS_LEVEL_PARTS = 4, /* a twiddled target below 16 x 16, or larger than the frame:
                                      * the store puts whole tiles of 16 x 16 in rows as long as the
                                      * frame. Mesa draws into a copy */
    SGX_FRAME_LACKS_DISCARDS = 64,   /* a discard, an alpha test or a depth that the program writes
                                      * in a polygon mode (sgx535_isp_words) */
};
struct sgx_frame_core {
    enum sgx_use_core use;
    uint32_t lacks; /* enum sgx_frame_lack */
    /* A render in parts keeps the draw mask in the depth it stores, so that a job which cuts the mask
     * names no scratch for it. */
    bool mask_in_depth;
    /* Depth in memory is a 32-bit float a pixel in rows, and stencil a plane of its own, one byte a
     * pixel. Else one word a pixel has both, in rows or tiles. */
    bool stencil_apart;
    /* The polygon offset is in the frame's registers, or an object's, and counts steps of the depth's
     * own float. Else it is in the draw's words and its viewport. */
    bool offset_apart;
    /* The visibility counters leave out a program that answers the test: an object of its own counts
     * before such a draw (sgx535_isp_counting). */
    bool counts_apart;
    /* In a bottom-up target, too, flag k of an outline's index list is the edge from vertex k. Else
     * it is the edge before that one there. */
    bool edges_stay;
    /* A job without a TA may name the order of its tiles (POULSBACK_FRAME_ORDERED). */
    bool orders_tiles;
    /* The second word of a STATE entry, over the record's size in fours. */
    uint32_t state_entry;
    /* The core keeps a draw's state and its vertex program's constants for the scene's draws after it,
     * so that the stream leaves out what a draw has as the one before. */
    bool keeps_draw;
    /* The groups of a state record that OUTPUT_WORDS fill. */
    uint32_t output_groups;
    /* A draw with a colour sends them, too, and has a fragment program: its group has none that
     * takes the colour. */
    bool sends_colour;
    /* The programs that send a state record: one for each number of dwords, EMIT_STEP apart in a
     * link, or, with 0, one that sends the most of a record whatever its length. */
    uint32_t emit_instructions, emit_step;
    void (*emit_programs)(uint32_t *words);
    /* The program of a task that takes constants to their registers, and of pixels without one. */
    uint32_t end_instructions, end_program[2u * SGX_FRAME_END_INSTRUCTIONS];
    /* The first word that the program WORDS has at VA. NULL: its own, a program is the same at every
     * place. */
    uint32_t (*first_word)(const uint32_t *words, uint64_t va);
    /* A task's address fields for the USE program at OFFSET of BO, a vertex task's or, with PIXEL
     * 1, a pixel task's. */
    uint32_t (*use_link)(const struct poulsback_frame_bo *bo, uint32_t offset, uint32_t pixel);
    void (*vertex_task)(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3]);
    /* The dwords of D's output vertex, with the words that select them. 0: refused. */
    uint32_t (*outputs)(const struct poulsback_frame_shape *s,
                        const struct poulsback_frame_gpu_draw *d,
                        uint32_t words[SGX_FRAME_OUTPUT_WORDS]);
    /* D's part of the stream after its state, and the words it takes. CONSTANTS: NULL when the core
     * still has them, which only one with KEEPS_DRAW is told. */
    uint32_t (*gpu_draw)(const struct poulsback_frame_gpu_draw *d,
                         const struct sgx535_frame_vertex_task *v,
                         const struct sgx_frame_constants *constants,
                         uint32_t list[SGX_FRAME_GPU_LIST_WORDS]);
    /* The word that iterates IT, a colour where COLOR says so. */
    uint32_t (*iterate)(const struct sgx535_fs_iteration *it, bool color);
    /* Beside that word for the coordinate that a sprite's pixels get; 0: the object alone says it. */
    uint32_t point_place;
    /* A pixel state's program and its middle word. false: refused. */
    bool (*pixel_pds)(const struct sgx535_pixel_pds_request *request,
                      struct sgx535_pixel_pds *program);
    /* Whether a vertex with OUTPUTS, NULL for its position alone, has all that the COUNT ITERATION
     * words take, asked where the two programs of a pixel state meet. NULL: not asked. */
    bool (*pixel_inputs)(const uint32_t *iteration, uint32_t count, const uint32_t *outputs);
    bool (*pixel_word)(uint32_t primary, uint32_t temps, uint32_t secondary, uint32_t *word);

    /* ---- once a frame ---- */

    /* The words of a stream before and after its draws, and of a CPU draw's part after its state. */
    uint8_t header_words, end_words, cpu_list_words;
    /* The words of a stream before the first draw of lines or triangles after points, which the frame
     * state holds: a triangle that shows nowhere, for a core that cuts triangles wrongly after a
     * point. The draw after it sends its whole state and its vertex program's constants. 0: the core
     * needs none. Only for a core with KEEPS_DRAW. */
    uint8_t after_points_words;
    struct sgx_frame_part part[SGX535_FRAME_PARTS];
    /* The state of WIDTH x HEIGHT frames into BO, one of each memory. COLOURS: the draws that share
     * its vertex program have a colour. false: a program has no link. */
    bool (*state)(const struct poulsback_frame_bo bo[SGX535_FRAME_MEMORIES], uint32_t width,
                  uint32_t height, bool colours, struct sgx535_frame_state *s);
    /* The state of SHAPE's draws in frames of state S, at the places of its parts; a solid colour is
     * finite. false: a program has no link, the core has no such kind, or POULSBACK_SELFCHECK found
     * a part out of place. */
    bool (*kind)(const struct sgx535_frame_state *s, const struct poulsback_frame_shape *shape,
                 const struct sgx535_frame_place at[SGX535_FRAME_PARTS],
                 struct sgx535_frame_kind *kind);
    /* A draw of COUNT clip positions at VERTICES, 16 bytes each, in the order of the 16-bit indices
     * at INDICES, of a KIND without inputs: its vertex PDS program, to lie at PDS, and its part of
     * the stream after its state. */
    void (*cpu_draw)(const struct sgx535_frame_state *s, const struct sgx535_frame_kind *kind,
                     uint32_t count, uint64_t vertices, uint64_t indices, uint64_t pds,
                     uint32_t program[SGX535_FRAME_VERTEX_PDS_WORDS],
                     uint32_t list[SGX_FRAME_CPU_LIST_WORDS]);
    /* The stream's words before its draws, which clear depth with DEPTH_CLEAR. LOADED: the
     * background is the target's old picture, which they leave. PDS_AT: where the background's
     * programs will lie in PDS, with room for what belongs to them. */
    void (*open)(const struct sgx535_frame_state *s, bool depth_clear, bool loaded,
                 const struct poulsback_frame_bo *pds, uint32_t pds_at,
                 uint32_t header[SGX_FRAME_HEADER_WORDS]);
    /* The end of a WIDTH x HEIGHT scene, rendered from tile (TILE_X, TILE_Y) on: the state task at
     * TASK and its record at RECORD of PDS, and the stream's last words, which run it. NULL: the core
     * renders whole frames only. */
    void (*terminate)(const struct sgx535_frame_state *s, uint32_t width, uint32_t height,
                      uint32_t tile_x, uint32_t tile_y, const struct poulsback_frame_bo *pds,
                      uint32_t task, uint32_t record, uint32_t end[SGX_FRAME_END_WORDS]);
    /* What the end of a tile runs, which stores the pixels in D's target: its program and words at
     * EVENT_AT of PDS, a multiple of 32, SGX_FRAME_EVENT_BYTES of them; a program that names the
     * target goes into CODE, which the job lists. false: no such target. */
    bool (*tile_end)(const struct sgx535_frame_state *s, const struct poulsback_frame_desc *d,
                     const struct poulsback_frame_bo *pds, uint32_t event_at,
                     const struct poulsback_frame_bo *code);
    /* The background B of a WIDTH x HEIGHT render: its program at CODE_AT of CODE, its PDS programs
     * at PDS_AT of PDS, its object at the start of OBJECT. false, and nothing is written: the core has
     * no such background, the program has no link, a part is out of place
     * (sgx_frame_background_placed), or the texture does not start on a multiple of 4 bytes. */
    bool (*background)(const struct sgx535_frame_state *s,
                       const struct poulsback_frame_background *b, uint32_t width, uint32_t height,
                       const struct poulsback_frame_bo *code, uint32_t code_at,
                       const struct poulsback_frame_bo *pds, uint32_t pds_at,
                       const struct poulsback_frame_bo *object);
    /* JOB's register tables. false: D loads or stores what the core cannot yet. */
    bool (*registers)(const struct poulsback_frame_desc *d, const struct sgx535_frame_places *at,
                      struct poulsback_frame_job *job);

    /* ---- textures ---- */

    /* How the core stores a texture (sgx535_texture_layout_init, sgx545_texture_layout_init), rows
     * of a given pitch (sgx535_texture_layout_pitched), and the words of its reads
     * (sgx535_texture_words, sgx545_texture_words). */
    enum sgx535_texture_status (*texture_layout)(struct sgx535_texture_layout *layout,
                                                 enum sgx535_texture_target target,
                                                 enum sgx535_texel_format format, uint32_t width,
                                                 uint32_t height, uint32_t depth,
                                                 uint32_t last_level, bool stride);
    enum sgx535_texture_status (*texture_rows)(struct sgx535_texture_layout *layout,
                                               enum sgx535_texel_format format, uint32_t width,
                                               uint32_t height, uint32_t pitch);
    enum sgx535_texture_status (*texture_words)(const struct sgx535_texture_layout *layout,
                                                const struct sgx535_texture_sampler *sampler,
                                                const struct sgx535_texture_view *view,
                                                uint32_t address, struct sgx_texture_words *words);
    /* The least address of a texture that X samples: where the kernel's class of images begins
     * (docs/internals/kernel/memory.md); 0: any. */
    uint32_t texture_from;
    /* The words of B8G8R8A8 rows of WIDTH texels at VA, rounded up to 32, which a background
     * samples. */
    void (*background_rows)(uint64_t va, uint32_t width, uint32_t height,
                            struct sgx_texture_words *words);
};
/* The most instructions of emit_programs, on either core. */
#define SGX_FRAME_EMIT_INSTRUCTIONS 80u
extern const struct sgx_frame_core sgx535_frame_core, sgx545_frame_core;
static inline const struct sgx_frame_core *sgx_frame_core_of(enum sgx_use_core core)
{
    return core == SGX_USE_SGX545 ? &sgx545_frame_core : &sgx535_frame_core;
}

/* PART's memory, bytes and alignment for draws with or without INPUTS; false: they have none.
 * OWN_COPY: their vertices are not those of the frame state's copy. */
static inline bool sgx_frame_part(const struct sgx_frame_core *core, enum sgx535_frame_part part,
                                  bool inputs, bool own_copy, enum sgx535_frame_memory *memory,
                                  uint32_t *bytes, uint32_t *alignment)
{
    const struct sgx_frame_part *p = &core->part[part];
    *memory = (enum sgx535_frame_memory)p->memory;
    *bytes = p->bytes[inputs];
    *alignment = p->alignment;
    return *bytes && (part != SGX535_FRAME_COPY || own_copy);
}
/* POULSBACK_SELFCHECK: every part of SHAPE's kind has a place of its own, and the cull mode
 * exists. */
bool sgx_frame_kind_placed(const struct sgx_frame_core *core,
                           const struct poulsback_frame_shape *shape, bool own_copy,
                           const struct sgx535_frame_place at[SGX535_FRAME_PARTS]);
/* CODE_BYTES at CODE_AT of CODE, PDS_BYTES at PDS_AT of PDS and the start of OBJECT hold a
 * background: each buffer is whole pages in its role's address window, with a handle of its own. */
bool sgx_frame_background_placed(const struct poulsback_frame_bo *code, uint32_t code_at,
                                 uint32_t code_bytes, const struct poulsback_frame_bo *pds,
                                 uint32_t pds_at, uint32_t pds_bytes,
                                 const struct poulsback_frame_bo *object);

/* The kind of D's primitives, 29:26 of an index list's first word, and D's count under it. */
static inline uint32_t sgx_frame_list_kind(const struct poulsback_frame_gpu_draw *d)
{
    const uint32_t kind = d->points ? 2u : d->lines ? 1u : d->edges ? 5u : 0u;
    return kind << 26 | d->count;
}
/* The first four words of an index list at INDICES: a task of the vertices V takes INSTANCES of them,
 * an output partition PARTITION. */
static inline void sgx_frame_list(uint32_t head, uint32_t options, uint64_t indices,
                                  const struct sgx535_frame_vertex_task *v, uint32_t instances,
                                  uint32_t partition, uint32_t list[4])
{
    list[0] = head;
    list[1] = (uint32_t)indices;
    list[2] = (instances - 1u) << 28 | options;
    list[3] = (partition - 1u) << 28 | (uint32_t)(v->pds >> 4);
}
/* The viewport of a frame of WIDTH x HEIGHT, as F32 words: for x, y and z the translation, then the
 * scale; y is flipped. */
static inline void sgx_frame_viewport(uint32_t width, uint32_t height, uint32_t words[6])
{
    const uint32_t x = width - 0x00800000u, y = height - 0x00800000u, half = 0x3f000000u;
    const uint32_t viewport[6] = {x, x, y, 0x80000000u | y, half, half};
    memcpy(words, viewport, sizeof(viewport));
}
/* KIND's vertex PDS program for the vertices at VERTICES. */
static inline void sgx_frame_vertex_pds(const struct sgx535_frame_kind *kind, uint64_t vertices,
                                        uint32_t program[SGX535_FRAME_VERTEX_PDS_WORDS])
{
    memcpy(program, kind->vertex_pds, sizeof(kind->vertex_pds));
    program[0] = (uint32_t)vertices;
}
/* A job's registers: one of a plain value, one of an address in a buffer object, and the array ROWS
 * of them as JOB's TABLE, ta or raster. The kernel checks each value against its own table, in no
 * particular order. */
#define SGX_FRAME_VALUE(offset, value) {offset, value, 0, 0}
#define SGX_FRAME_ADDRESS(offset, bo, at) {offset, 0, bo, at}
#define SGX_FRAME_REGISTERS(job, table, rows)                                                      \
    do {                                                                                           \
        _Static_assert(sizeof(rows) <= sizeof((job)->table), "SUBMIT's register table");           \
        memcpy((job)->table, rows, sizeof(rows));                                                  \
        (job)->table##_count = sizeof(rows) / sizeof((rows)[0]);                                   \
    } while (0)
/* How many of its colours D's program iterates, MOST at the most, and then that D has them: four
 * words each, the first of the coordinates that D names; one may be D's colour without a name. */
static inline bool sgx_frame_base(const struct poulsback_frame_gpu_draw *d, uint32_t most,
                                  uint32_t *base)
{
    *base = d->fragment ? d->fragment->base : 0u;
    return !*base || (*base <= most && d->color && (d->tc_count ? d->tc[0] == 4u : *base == 1u) &&
                      (*base == 1u || (d->tc_count > 1u && d->tc[1] == 4u)));
}

/* A TA STATE entry's first word, over its PDS program's address in sixteens */
#define SGX_FRAME_STATE_ENTRY 0x40000000u
/* The STATE entry that runs the state task at TASK with a record of COUNT dwords; LAST: the
 * scene's. */
static inline void sgx_frame_state_entry(const struct sgx_frame_core *core, uint64_t task,
                                         uint32_t count, bool last, uint32_t words[2])
{
    words[0] = SGX_FRAME_STATE_ENTRY | (last ? 0x20000000u : 0u) | (uint32_t)(task >> 4);
    words[1] = core->state_entry | (count + 3u) / 4u;
}
#endif
