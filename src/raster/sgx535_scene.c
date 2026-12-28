// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_scene.h"
#include "sgx535_bytes.h"
#include "sgx535_limm_fields.h"
#include "sgx535_mte_state.h"
#include "sgx535_pbe_state.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_pixel_event.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_secondary_upload_internal.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_vertex_use.h"
#include "sgx535_zls.h"
#include <stddef.h>
#include <string.h>

#define F32_ONE UINT32_C(0x3f800000)
#define HALT UINT32_C(0xaf000000)
#define MAX_DIMENSION 2048u
/* The window programs' temporaries (sgx535_window_programs.c). */
#define TEMPS 7u
#define MASK_RECORD 11u /* words of the mask's and the clear's state records */

/* Each section's words in struct sgx535_scene and its place in the frame state's buffers, for the
 * solid and the colour scene. A PDS program and a USE program start on 32 bytes. */
#define ROW(field, buffer, alignment, solid_at, colour_at, solid_words, colour_words)              \
    {offsetof(struct sgx535_scene, field),                                                         \
     SGX535_SCENE_##buffer,                                                                        \
     alignment,                                                                                    \
     {solid_at, colour_at},                                                                        \
     {(solid_words) * 4u, (colour_words) * 4u}}
struct section {
    uint16_t words, buffer, alignment, at[2], bytes[2];
};
static const struct section sections[SCENE_SECTIONS] = {
    [SCENE_VERTICES] = ROW(vertices, VERTICES, 16, 0, 0, 12, 24),
    [SCENE_MASK_VERTICES] = ROW(mask_vertices, VERTICES, 16, 48, 96, 16, 16),
    [SCENE_INDICES] = ROW(indices, VERTICES, 2, 112, 160, 5, 5),
    [SCENE_VERTEX_USE] = ROW(vertex_use, USE_VERTEX, 32, 0, 0, 8, 8),
    [SCENE_FRAGMENT_USE] = ROW(fragment_use, USE_FRAGMENT, 32, 0, 0, 4, 36),
    [SCENE_STATE_USE] = ROW(state_use, USE_VERTEX, 32, 32, 32, 12, 12),
    [SCENE_EVENT_USE] = ROW(event_use, USE_FRAGMENT, 32, 32, 160, 10, 8),
    [SCENE_VERTEX_PDS] = ROW(vertex_pds, PDS, 32, 0, 0, 32, 32),
    [SCENE_FRAGMENT_PDS] = ROW(fragment_pds, PDS, 32, 128, 128, 14, 15),
    [SCENE_EMPTY_PDS] = ROW(empty_pds, PDS, 32, 192, 192, 1, 1),
    [SCENE_STATE_PDS] = ROW(state_pds, PDS, 32, 224, 224, 31, 31),
    [SCENE_TERMINATE_PDS] = ROW(terminate_pds, PDS, 32, 352, 352, 15, 15),
    [SCENE_EVENT_PDS] = ROW(event_pds, PDS, 32, 416, 416, 37, 37),
    [SCENE_STATE] = ROW(state, PDS, 16, 576, 576, 27, 27),
    [SCENE_TERMINATE] = ROW(terminate, PDS, 16, 208, 208, 2, 2),
    [SCENE_PBE] = ROW(pbe, PDS, 16, 688, 688, 4, 4),
    [SCENE_CLEAR_USE] = ROW(clear_use, USE_FRAGMENT, 32, 1568, 1568, 2, 2),
    [SCENE_CLEAR_PDS] = ROW(clear_pds, PDS, 32, 896, 896, 14, 14),
    [SCENE_CLEAR_STATE_PDS] = ROW(clear_state_pds, PDS, 32, 960, 960, 15, 15),
    [SCENE_CLEAR_STATE] = ROW(clear_state, PDS, 16, 1024, 1024, 11, 11),
    [SCENE_SECONDARY] = ROW(secondary, PDS, 32, 1184, 1184, 29, 0),
    [SCENE_STREAM] = ROW(stream, PDS, 16, 1312, 1184, 24, 24)};

struct sgx535_scene_layout sgx535_scene_layout(bool colour, enum sgx535_scene_section s)
{
    return (struct sgx535_scene_layout){sections[s].buffer, sections[s].at[colour],
                                        sections[s].bytes[colour], sections[s].alignment};
}
uint32_t *sgx535_scene_words(struct sgx535_scene *scene, enum sgx535_scene_section s)
{
    return (uint32_t *)((uint8_t *)scene + sections[s].words);
}

/* The requests a scene exists for: a single-sampled window with the default viewport, clip-space
 * triangles, and either a solid colour of four uniforms or a vertex colour. */
static bool admitted(const struct sgx535_depth_window_mesh_request *q)
{
    const struct sgx535_window_mesh_request *r = &q->scene.foreground;
    const bool solid = r->interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    if (q->version != SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION ||
        q->format != SGX535_DEPTH_D24S8 || q->no_depth > 1u || q->reserved ||
        q->scene.version != SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION ||
        q->scene.reserved[0] || q->scene.reserved[1] ||
        r->version != SGX535_WINDOW_MESH_CLIP_VERSION || r->profile != SGX535_WINDOW_MESH_PROFILE ||
        r->core_id != SGX535_ENGINE121_CORE_ID || r->revision != SGX535_ENGINE121_REVISION ||
        r->order != SGX535_WINDOW_MESH_DEINDEXED || r->reserved[0] || r->reserved[1] ||
        r->reserved[2] || r->cull > SGX535_WINDOW_MESH_CULL_CCW || !r->width || !r->height ||
        r->width > MAX_DIMENSION || r->height > MAX_DIMENSION)
        return false;
    if (!solid && r->interpolation != SGX535_VARYING_SMOOTH &&
        r->interpolation != SGX535_VARYING_FLAT_REPLICATED)
        return false;
    if (r->uniform_word_count != (solid ? SGX535_WINDOW_SOLID_UNIFORMS : 0u) ||
        !!r->uniforms != solid)
        return false;
    for (uint32_t i = 0; i < r->uniform_word_count; i++)
        if (!finite(r->uniforms[i]))
            return false;
    return true;
}

/* The state task for a record of COUNT words: DMA them, then start the emit program. */
static void state_task(uint32_t count, uint32_t words[SGX535_MTE_TASK_WORDS])
{
    words[1] = 0x80000000u | (count - 1u) << 21 | (count - 1u);
    words[2] = 0x00200000u;
    words[12] = 0x07030223u;
    words[13] = 0x07042345u;
    words[14] = HALT;
}
static bool vertex_programs(uint32_t dwords, uint32_t use[4], uint32_t pds[SCENE_QUAD_PDS])
{
    struct sgx535_vertex_use_projection u;
    struct sgx535_vertex_pds_program p;
    if (sgx535_vertex_use_project(dwords, &u) != SGX535_VERTEX_USE_OK || u.instruction_count != 2 ||
        sgx535_vertex_pds_project(dwords, dwords, &p) != SGX535_VERTEX_DMA_OK ||
        p.word_count != SCENE_QUAD_PDS)
        return false;
    memcpy(use, u.words, 16);
    memcpy(pds, p.words, SCENE_QUAD_PDS * 4u);
    return true;
}
/* The pixel task of a program with TEMPORARIES that iterates TC0's four F32 components (COLOUR),
 * waiting for them, or nothing. */
static void pixel_task(uint32_t temporaries, bool colour, uint32_t *words)
{
    words[0] = colour ? 1u << 19 : 0u;
    words[1] = temporaries << 27;
    words[8] = 0x20u;
    words[12] = 0x07000345u;
    if (colour) {
        words[SCENE_ITERATION] = 0x0fd0000fu;
        words[13] = 0x070418a2u;
    }
    words[13u + colour] = HALT;
}
/* A STATE entry's words for a task of RECORD words, and an INDEXLIST of COUNT indices whose
 * vertices have DWORDS words. */
#define STATE_ENTRY(record) UINT32_C(0x40000000), (SGX535_MTE_STATE_W1 & ~7u) | ((record) + 3u) / 4u
#define INDEXLIST(count) UINT32_C(0x81400000) | (count), 0, 0, 0

bool sgx535_scene_build(const struct sgx535_depth_window_mesh_request *q, struct sgx535_scene *s)
{
    const struct sgx535_pixel_event_program *event =
        sgx535_pixel_event(SGX535_PIXEL_EVENT_PTOFF_PBE);
    static const uint32_t indices[5] = {0x00010000, 0x00030002, 0x00010002, 0x00010000, 2};
    /* ISPA, ISPC, the pixel PDS group, no region clip, position alone, the MTE's control. The mask
     * object sets the draw mask everywhere and compares nothing; the clear writes depth 1 under
     * every pixel. */
    static const uint32_t mask_state[MASK_RECORD] = {0x54c5, 0x07f00100, 0x02000000, 0, 0, 0, 0,
                                                     0,      0x04001000, 0x00010000, 0};
    static const uint32_t clear_state[MASK_RECORD] = {
        0x54c5, 0x01e00100, 0x0e000000, 0, 3u << 16, 12u << 24, 0, 0, 0x04001000, 0x00010000, 0};
    static const uint32_t stream[24] = {STATE_ENTRY(MASK_RECORD),
                                        INDEXLIST(6),
                                        0x02000103,
                                        STATE_ENTRY(MASK_RECORD),
                                        INDEXLIST(6),
                                        0x02000103,
                                        STATE_ENTRY(16),
                                        INDEXLIST(3),
                                        0x04000203,
                                        0x60000000,
                                        (SGX535_MTE_STATE_W1 & ~7u) | 1u,
                                        0xc0000000};
    if (!q || !s || !admitted(q))
        return false;
    const struct sgx535_window_mesh_request *r = &q->scene.foreground;
    memset(s, 0, sizeof(*s));
    s->colour = r->interpolation != SGX535_WINDOW_MESH_NO_INPUT;
    const uint32_t vertex = s->colour ? 8u : 4u;
    const uint32_t width = uint_f32(r->width), height = uint_f32(r->height);
    for (uint32_t i = 0; i < 3; i++) {
        s->vertices[i * vertex] = i == 1 ? F32_ONE : 0;
        s->vertices[i * vertex + 1u] = i == 2 ? F32_ONE : 0;
        s->vertices[i * vertex + 3u] = F32_ONE;
    }
    for (uint32_t i = 0; i < 4; i++) {
        s->mask_vertices[i * 4u] = i & 1u ? width : 0;
        s->mask_vertices[i * 4u + 1u] = i & 2u ? height : 0;
        s->mask_vertices[i * 4u + 2u] = s->mask_vertices[i * 4u + 3u] = F32_ONE;
    }
    memcpy(s->indices, indices, sizeof(indices));

    if (!vertex_programs(vertex, s->vertex_use, s->vertex_pds) ||
        !vertex_programs(4, s->vertex_use + 4, s->vertex_pds + SCENE_QUAD_PDS) ||
        !sgx535_window_program_words(s->colour ? SGX535_WINDOW_PROGRAM_COLOUR
                                               : SGX535_WINDOW_PROGRAM_SOLID,
                                     s->fragment_use) ||
        !sgx535_mte_emit_program(MASK_RECORD, s->state_use) ||
        !sgx535_mte_emit_program(16, s->state_use + 4) ||
        !sgx535_mte_emit_program(2, s->state_use + 8))
        return false;
    pixel_task(TEMPS, s->colour, s->fragment_pds);
    pixel_task(0, false, s->clear_pds);
    sgx535_limm_compose(1, 0, 0xff00ff00u, 1, s->clear_use);
    s->empty_pds[0] = HALT;
    state_task(MASK_RECORD, s->state_pds);
    state_task(16, s->state_pds + SCENE_DRAW_STATE_PDS);
    state_task(2, s->terminate_pds);
    state_task(MASK_RECORD, s->clear_state_pds);
    memcpy(s->event_use, event->use_words, sizeof(event->use_words));
    memcpy(s->event_pds, event->pds_words, sizeof(event->pds_words));

    /* The draw's record: its groups follow the header's bits. */
    uint32_t *m = s->state;
    m[0] = s->colour ? 0xdd41u : 0x5d41u;
    /* ISPA: LESS with depth write, or ALWAYS without */
    m[1] = q->no_depth ? 0x01d00000u : 0x00400000u;
    m[2] = s->colour ? 0 : 1u << 28;
    if (!sgx535_pixel_pds_dms(s->colour ? 4u : 0u, TEMPS,
                              s->colour ? 0u : SGX535_WINDOW_SOLID_UNIFORMS + 1u, &m[3]))
        return false;
    m[4] = 12u << 24;
    /* The viewport, translate before scale. An integer up to 2048 is an exact F32; its half has the
     * next lower exponent. */
    const uint32_t x = uint_f32(r->width) - 0x00800000u, y = uint_f32(r->height) - 0x00800000u;
    m[5] = m[6] = x;
    m[7] = y, m[8] = y | 0x80000000u;
    m[9] = m[10] = 0x3f000000u;
    m[11] = s->colour ? 0x08001000u : 0x04001000u;
    m[12] = 0x33d6bf95u; /* the W clamp, 1e-7 */
    /* Draw clipped edges (19), the shade (18:17, flat: vertex 2), the W clamp (15), the cull. */
    m[13] = 0x00088000u | (r->interpolation == SGX535_VARYING_FLAT_REPLICATED ? 3u << 17 : 0u) |
            r->cull;
    m[14] = s->colour ? 7u : 0u; /* TC0's size; then, colour only, TEXFLOAT 0 */
    memcpy(m + SCENE_MASK_STATE, mask_state, sizeof(mask_state));
    memcpy(s->clear_state, clear_state, sizeof(clear_state));
    s->terminate[0] = 0x2000u; /* the render clip: its last tile's column and row, plus one */
    s->terminate[1] = (r->width + 15u) / 16u << 16 | (r->height + 15u) / 16u;

    const uint32_t stride = (r->width * 4u + 127u) & ~127u;
    const struct sgx535_pbe_surface surface = {r->width, r->height, stride,
                                               0,        0,         (uint64_t)stride * r->height};
    struct sgx535_pbe_state pbe;
    if (sgx535_pbe_state_project(&surface, &pbe))
        return false;
    memcpy(s->pbe, pbe.words, sizeof(s->pbe));
    memcpy(s->stream, stream, sizeof(stream));
    if (!s->colour) {
        s->event_use[9] = 0xf8040140u; /* the empty program after the event's */
        if (!sgx535_ordinary_secondary_emit(SGX535_WINDOW_SOLID_UNIFORMS + 1u, r->uniforms,
                                            (uint8_t *)s->secondary, sizeof(s->secondary)))
            return false;
    }
    return true;
}

/* The words that hold an address, and the word of the section each names. */
enum link_kind {
    LINK_USE,     /* a task's DOUTU link: the code bank and the entry in its code page */
    LINK_ADDRESS, /* a whole word */
    LINK_RECORD,  /* the pixel PDS group of a state record */
    LINK_ENTRY    /* a stream entry's PDS program */
};
enum { SOLID = 1, COLOUR = 2, BOTH = 3 };
struct link {
    uint8_t scenes, section, word, kind, target, target_word;
};
static const struct link links[] = {
    {BOTH, SCENE_VERTEX_PDS, 0, LINK_ADDRESS, SCENE_VERTICES, 0},
    {BOTH, SCENE_VERTEX_PDS, 4, LINK_USE, SCENE_VERTEX_USE, 0},
    {BOTH, SCENE_VERTEX_PDS, SCENE_QUAD_PDS, LINK_ADDRESS, SCENE_MASK_VERTICES, 0},
    {BOTH, SCENE_VERTEX_PDS, SCENE_QUAD_PDS + 4, LINK_USE, SCENE_VERTEX_USE, 4},
    {BOTH, SCENE_FRAGMENT_PDS, 0, LINK_USE, SCENE_FRAGMENT_USE, 0},
    {BOTH, SCENE_STATE_PDS, 0, LINK_ADDRESS, SCENE_STATE, SCENE_MASK_STATE},
    {BOTH, SCENE_STATE_PDS, 2, LINK_USE, SCENE_STATE_USE, 0},
    {BOTH, SCENE_STATE_PDS, SCENE_DRAW_STATE_PDS, LINK_ADDRESS, SCENE_STATE, 0},
    {BOTH, SCENE_STATE_PDS, SCENE_DRAW_STATE_PDS + 2, LINK_USE, SCENE_STATE_USE, 4},
    {BOTH, SCENE_TERMINATE_PDS, 0, LINK_ADDRESS, SCENE_TERMINATE, 0},
    {BOTH, SCENE_TERMINATE_PDS, 2, LINK_USE, SCENE_STATE_USE, 8},
    {BOTH, SCENE_EVENT_PDS, 0, LINK_USE, SCENE_EVENT_USE, 0},
    {BOTH, SCENE_EVENT_PDS, SCENE_EVENT_PBE, LINK_ADDRESS, SCENE_PBE, 0},
    {BOTH, SCENE_EVENT_PDS, SCENE_EVENT_PIXELBE, LINK_USE, SCENE_EVENT_USE, SCENE_PIXELBE},
    {SOLID, SCENE_STATE, 2, LINK_RECORD, SCENE_SECONDARY, 0},
    {COLOUR, SCENE_STATE, 2, LINK_RECORD, SCENE_EMPTY_PDS, 0},
    {BOTH, SCENE_STATE, 4, LINK_RECORD, SCENE_FRAGMENT_PDS, 0},
    {BOTH, SCENE_CLEAR_PDS, 0, LINK_USE, SCENE_CLEAR_USE, 0},
    {BOTH, SCENE_CLEAR_STATE_PDS, 0, LINK_ADDRESS, SCENE_CLEAR_STATE, 0},
    {BOTH, SCENE_CLEAR_STATE_PDS, 2, LINK_USE, SCENE_STATE_USE, 0},
    {BOTH, SCENE_CLEAR_STATE, 3, LINK_RECORD, SCENE_EMPTY_PDS, 0},
    {BOTH, SCENE_CLEAR_STATE, 5, LINK_RECORD, SCENE_CLEAR_PDS, 0},
    {SOLID, SCENE_SECONDARY, 0, LINK_ADDRESS, SCENE_SECONDARY,
     SGX535_ORDINARY_SECONDARY_CAPACITY >> 2},
    {SOLID, SCENE_SECONDARY, 2, LINK_USE, SCENE_EVENT_USE, 8},
    {BOTH, SCENE_STREAM, 0, LINK_ENTRY, SCENE_STATE_PDS, 0},
    {BOTH, SCENE_STREAM, 3, LINK_ADDRESS, SCENE_INDICES, 0},
    {BOTH, SCENE_STREAM, 5, LINK_ENTRY, SCENE_VERTEX_PDS, SCENE_QUAD_PDS},
    {BOTH, SCENE_STREAM, SCENE_STREAM_CLEAR, LINK_ENTRY, SCENE_CLEAR_STATE_PDS, 0},
    {BOTH, SCENE_STREAM, SCENE_STREAM_CLEAR + 3, LINK_ADDRESS, SCENE_INDICES, 0},
    {BOTH, SCENE_STREAM, SCENE_STREAM_CLEAR + 5, LINK_ENTRY, SCENE_VERTEX_PDS, SCENE_QUAD_PDS},
    {BOTH, SCENE_STREAM, SCENE_STREAM_DRAW, LINK_ENTRY, SCENE_STATE_PDS, SCENE_DRAW_STATE_PDS},
    {BOTH, SCENE_STREAM, SCENE_STREAM_DRAW + 3, LINK_ADDRESS, SCENE_INDICES, 3},
    {BOTH, SCENE_STREAM, SCENE_STREAM_DRAW + 5, LINK_ENTRY, SCENE_VERTEX_PDS, 0},
    {BOTH, SCENE_STREAM, SCENE_STREAM_END, LINK_ENTRY, SCENE_TERMINATE_PDS, 0}};

bool sgx535_scene_use_link(const struct sgx535_scene_place *p, uint32_t word, bool pixel,
                           uint32_t *task)
{
    const struct sgx535_use_code_bank_input code = {
        (uint32_t)p->va, (uint32_t)p->bytes, (uint32_t)p->va + p->at + word * 4u, p->bank, pixel};
    struct sgx535_pds_use_link_projection link;
    if (sgx535_pds_use_link_project(&code, &link) != SGX535_PDS_USE_LINK_OK)
        return false;
    *task = (*task & ~UINT32_C(0x7ffff)) | link.bank_selector_fields | link.address_fields;
    return true;
}
bool sgx535_scene_link(struct sgx535_scene *s, uint32_t selected,
                       const struct sgx535_scene_place place[SCENE_SECTIONS])
{
    for (uint32_t i = 0; i < sizeof(links) / sizeof(*links); i++) {
        const struct sgx535_scene_place *p = &place[links[i].target];
        uint32_t *w = sgx535_scene_words(s, links[i].section) + links[i].word;
        const uint64_t va = p->va + p->at + links[i].target_word * 4u;
        if (!(selected >> links[i].section & 1u) ||
            !(links[i].scenes & (s->colour ? COLOUR : SOLID)))
            continue;
        if (links[i].kind == LINK_USE) {
            if (!sgx535_scene_use_link(
                    p, links[i].target_word,
                    sections[links[i].target].buffer == SGX535_SCENE_USE_FRAGMENT, w))
                return false;
        } else if (links[i].kind == LINK_ADDRESS) {
            *w = (uint32_t)va;
        } else {
            *w = sgx535_scene_pds_address(
                *w, links[i].kind == LINK_RECORD ? SCENE_STATE_RECORD_PDS : SCENE_STREAM_PDS, va);
        }
    }
    return true;
}

const struct sgx535_scene_register sgx535_scene_ta[SCENE_TA_REGISTERS] = {
    {0x204, 0},
    {0x218, 0x400000},
    {0x23c, 0xa2}, /* the MTE clamps W, as EMGD's */
    {0x240, 0x358637bd},
    {0x244, 0x358637bd},
    {0x250, 0x88},
    /* the stream's whole byte address, unlike the pointers inside it */
    [SCENE_TA_STREAM] = {0x238, 0}};
const struct sgx535_scene_register sgx535_scene_raster[SCENE_RASTER_REGISTERS] = {
    {0x400, 0xffff80},
    {0x404, 0},
    /* RENDBOX1/2 stay 0 with ISP_RENDER type 0, as EMGD runs
     * (docs/re/findings/runtime-render-state.md#render-state-and-memory). */
    {0x40c, 0},
    {0x410, 0},
    /* Field 19:16, 15 here, is the pass-spawn control before a tile's first object, so a first
     * object that masks colour starts no pass of its own; PROCESSEMPTY (bit 8) stays clear. EMGD
     * writes exactly 0xf0000 (every render starts from a clear or a background object). The SPM
     * chain steps still set PROCESSEMPTY, as EMGD does there. */
    {0x414, 0xf0000},
    {0x418, 1},
    {0x41c, 0x1e3ce508},
    {0x420, 0x1e3ce508},
    /* The units exponent (7:0): one polygon-offset unit is 2^(that + an exponent of the depth), on
     * flat planes the fragment's. -17 makes GL's r 2^-18 at depths from 0.5, 64 steps of Z24 (Z16's
     * planes are Z24's too), and still 16 at depths from 1/8: two surfaces of the same corners were
     * measured to need up to 10. A larger unit moves decals through what lies close before them.
     * The -23 that EMGD writes (one float32 step) leaves sloped polygons with identical vertices
     * and units +-1 equal, which GL's r forbids. The factor adjustment (15:8) is 0, as EMGD leaves
     * it: an ISPB factor field F offsets depth by F x (|dz/dx| + |dz/dy|), and sgx535_isp_words.c
     * writes GL's factor cast toward zero. */
    {0x424, 0xef},
    {0x42c, 0},
    [SCENE_RASTER_ZLSCTL] = {0x480, 0}, /* sgx535_scene_zlsctl */
    /* the depth bases */
    {0xcb0, 0},
    {0x484, 0},
    {0x488, 0},
    {0x48c, 0},
    {0x490, 0},
    {0x494, 0xff},
    /* the background object: its tag, MASK (it sets the draw mask) with ENABLEBGTAG, depth 1 */
    {0x4c4, 0},
    {0x4bc, 0x300},
    {0x4b8, F32_ONE},
    {0x4c8, 0x88},
    {0x4dc, 0},
    {0x800, 1}, /* single-sampled: 1, 0x88, 1 with 0x418 and 0x4c8 */
    [SCENE_RASTER_EVENT] = {0xa5c, 0},
    /* The event program's data is 16 dwords; the register counts groups of four. The kernel's
     * register table admits only 4 here and only 0x4fff in the task word below. */
    {0xa60, 4},
    {0xa64, 0x4fff}};

uint32_t sgx535_scene_zlsctl(const struct sgx535_scene_zls *z)
{
    uint32_t word = ((z->pitch + 31u) / 32u * 2u - 1u) << 8 |
                    sgx535_zls_formats(z->load_scratch ? SGX535_ZLS_F32Z : SGX535_ZLS_I24ZI8S,
                                       z->store_scratch ? SGX535_ZLS_F32Z : SGX535_ZLS_I24ZI8S);
    if (z->load) {
        word |= SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD;
        if (!z->load_scratch || z->scratch_stencil)
            word |= SGX535_ZLS_STENCIL_LOAD;
    }
    if (z->store) {
        word |= SGX535_ZLS_DEPTH_STORE & ~(z->force_store ? 0u : SGX535_ZLS_FORCE_STORE);
        if (!z->store_scratch || z->scratch_stencil)
            word |= SGX535_ZLS_STENCIL_STORE;
    }
    return word | (z->tiled ? SGX535_ZLS_TILED : 0u);
}
