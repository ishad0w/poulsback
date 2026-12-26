// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_SCENE_H
#define SGX535_SCENE_H
#include "sgx535_mesh.h"
#include "sgx535_window_programs.h"
#include <stdbool.h>
#include <stdint.h>

/* The words of a scene of one triangle: a fullscreen mask object and a depth clear, of which a
 * frame takes one; then the draw, the terminate and the pixel event. A frame's constant parts and
 * each draw's programs come from it (poulsback_frame.c). sgx535_scene_build fills every word but
 * the addresses, which sgx535_scene_link writes once each section has its place. */

enum sgx535_scene_buffer {
    SGX535_SCENE_PDS,
    SGX535_SCENE_USE_VERTEX,
    SGX535_SCENE_USE_FRAGMENT,
    SGX535_SCENE_VERTICES,
    SGX535_SCENE_BUFFERS
};
/* The solid scene's USE and PDS programs read four uniforms, the colour scene's the vertex colour
 * as TC0's four F32 components. */
enum sgx535_scene_section {
    SCENE_VERTICES,      /* the triangle; a draw brings its own */
    SCENE_MASK_VERTICES, /* the fullscreen quad of the mask and the clear */
    SCENE_INDICES,       /* the quad's six, then the triangle's three */
    SCENE_VERTEX_USE,    /* the draw's vertex program, then the quad's */
    SCENE_FRAGMENT_USE,
    SCENE_STATE_USE,  /* the state emits of 11, 16 and 2 words */
    SCENE_EVENT_USE,  /* the PTOFF end task, the two PIXELBE messages; solid: an empty program */
    SCENE_VERTEX_PDS, /* the draw's, then the quad's */
    SCENE_FRAGMENT_PDS,
    SCENE_EMPTY_PDS, /* a HALT: the SECONDARY program of a draw without uniforms */
    SCENE_STATE_PDS, /* the mask's state task, then the draw's */
    SCENE_TERMINATE_PDS,
    SCENE_EVENT_PDS,
    SCENE_STATE, /* the draw's state record, then the mask's */
    SCENE_TERMINATE,
    SCENE_PBE,
    SCENE_CLEAR_USE,
    SCENE_CLEAR_PDS,
    SCENE_CLEAR_STATE_PDS,
    SCENE_CLEAR_STATE,
    SCENE_SECONDARY, /* solid: the SECONDARY program and the uniforms it uploads */
    SCENE_STREAM,
    SCENE_SECTIONS
};
/* A draw's own sections, which a frame's later draws repeat; its vertices, vertex PDS program and
 * stream entry are made per draw. A solid draw also takes SCENE_EVENT_USE, its empty program, and
 * SCENE_SECONDARY. */
#define SCENE_DRAW_SECTIONS                                                                        \
    (1u << SCENE_FRAGMENT_USE | 1u << SCENE_FRAGMENT_PDS | 1u << SCENE_STATE_PDS |                 \
     1u << SCENE_STATE)

/* Word offsets inside the sections. */
enum {
    SCENE_QUAD_PDS = 16,       /* the quad's program in SCENE_VERTEX_PDS */
    SCENE_DRAW_STATE_PDS = 16, /* the draw's task in SCENE_STATE_PDS */
    SCENE_MASK_STATE = 16,     /* the mask's record in SCENE_STATE */
    SCENE_STREAM_CLEAR = 7,    /* the depth clear's entry in SCENE_STREAM; the mask's is first */
    SCENE_STREAM_DRAW = 14,
    SCENE_STREAM_END = 21,
    SCENE_PIXELBE = 4,       /* the PIXELBE pair in SCENE_EVENT_USE */
    SCENE_EVENT_PBE = 2,     /* the PBE words' address in SCENE_EVENT_PDS */
    SCENE_EVENT_PIXELBE = 4, /* the link of the PIXELBE pair there */
    SCENE_ITERATION = 9      /* the colour's DOUTI word in SCENE_FRAGMENT_PDS */
};

struct sgx535_scene {
    bool colour;
    uint32_t vertices[24], mask_vertices[16], indices[5];
    uint32_t vertex_use[8], fragment_use[SGX535_WINDOW_PROGRAM_WORDS], state_use[12];
    uint32_t event_use[10], vertex_pds[32], fragment_pds[15], empty_pds[1], state_pds[31];
    uint32_t terminate_pds[15], event_pds[37], state[27], terminate[2], pbe[4];
    uint32_t clear_use[2], clear_pds[14], clear_state_pds[15], clear_state[11];
    uint32_t secondary[29], stream[24];
};
struct sgx535_scene_layout {
    uint32_t buffer, offset, bytes, alignment; /* bytes 0: the scene has no such section */
};
/* Where a section lies: AT bytes into a buffer object of BYTES at VA whose code bank is BANK (a
 * code buffer's; the DOUTU link of a program names it). */
struct sgx535_scene_place {
    uint64_t va, bytes;
    uint32_t at, bank;
};

/* The words of REQUEST's scene, the addresses 0. The vertices are a placeholder: a draw brings its
 * own. false: a request the scene does not have. */
bool sgx535_scene_build(const struct sgx535_depth_window_mesh_request *request,
                        struct sgx535_scene *scene);
struct sgx535_scene_layout sgx535_scene_layout(bool colour, enum sgx535_scene_section s);
uint32_t *sgx535_scene_words(struct sgx535_scene *scene, enum sgx535_scene_section s);
/* The addresses in the sections of the bit mask SECTIONS, by every section's PLACE. false: a USE
 * program that its task cannot name. */
bool sgx535_scene_link(struct sgx535_scene *scene, uint32_t sections,
                       const struct sgx535_scene_place place[SCENE_SECTIONS]);

/* The DOUTU link (bits 18:0 of TASK) of the USE program WORD words into PLACE, vertex code or PIXEL
 * code. false: no link reaches it. */
bool sgx535_scene_use_link(const struct sgx535_scene_place *place, uint32_t word, bool pixel,
                           uint32_t *task);

/* A TA stream or MTE state word's PDS address: 16-byte units under the word's own bits. */
static inline uint32_t sgx535_scene_pds_address(uint32_t word, uint32_t mask, uint64_t va)
{
    return (word & ~mask) | ((uint32_t)(va >> 4) & mask);
}
#define SCENE_STREAM_PDS UINT32_C(0x0fffffff)
#define SCENE_STATE_RECORD_PDS UINT32_C(0x00ffffff)

/* The launch registers. The TA stream's, the pixel event's and the depth bases' values are each
 * job's, and so is BGOBJTAG: 0 here. */
struct sgx535_scene_register {
    uint32_t offset, value;
};
#define SCENE_TA_REGISTERS 7u
#define SCENE_TA_STREAM 6u /* the stream's address */
extern const struct sgx535_scene_register sgx535_scene_ta[SCENE_TA_REGISTERS];
#define SCENE_RASTER_REGISTERS 26u
#define SCENE_RASTER_ZLSCTL 10u
#define SCENE_RASTER_DEPTH (31u << 11) /* bit n: register n is a depth base */
#define SCENE_RASTER_EVENT 23u
extern const struct sgx535_scene_register sgx535_scene_raster[SCENE_RASTER_REGISTERS];
/* ISP_ZLSCTL of a render with D24S8 planes. */
struct sgx535_scene_zls {
    uint32_t pitch; /* pixels per row of the planes, padded to 32 */
    bool load, store, tiled;
    /* FORCEZSTORE: every tile stores, an untouched one too */
    bool force_store;
    /* A side on a depth chain's scratch is F32Z; without a stencil plane there it moves no
     * stencil, which would read or write the scratch's depth plane as stencil. */
    bool load_scratch, store_scratch, scratch_stencil;
};
uint32_t sgx535_scene_zlsctl(const struct sgx535_scene_zls *);
#endif
