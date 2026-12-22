// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_task_packet_internal.h"
#include "sgx535_packet_internal.h"
#include "sgx535_packet_reloc.h"
#include "sgx535_engine121.h"
#include "sgx535_mte_state.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_vertex_use.h"
#include "sgx535_limm_fields.h"
#include "sgx535_pbe_state.h"
#include "sgx535_pixel_event.h"
#include "poulsback_selfcheck.h"
#include <string.h>
#include "sgx535_bytes.h"

enum section_id {
    VERTICES,
    INDICES,
    VERTEX_USE,
    FRAGMENT_USE,
    STATE_USE,
    EVENT_USE,
    VERTEX_PDS,
    FRAGMENT_PDS,
    SECONDARY_PDS,
    STATE_PDS,
    TERMINATE_PDS,
    EVENT_PDS,
    MTE_STATE,
    TERMINATE_STATE,
    PBE_STATE,
    TA_STREAM
};

static void section(struct sgx535_task_packet *p, uint32_t id, uint32_t kind, uint32_t role,
                    uint32_t offset, uint32_t align, const uint32_t *words, uint32_t count)
{
    struct sgx535_task_packet_section *s = &p->sections[id];
    uint32_t i;
    *s = (struct sgx535_task_packet_section){
        kind, (p->byte_count + 15u) & ~15u, count * 4u, role, offset, align};
    for (i = 0; i < count; i++)
        st32(p->bytes + s->byte_offset + i * 4u, words[i]);
    p->byte_count = s->byte_offset + s->byte_count;
}

static int state_pds(uint32_t count, uint32_t words[15])
{
    struct sgx535_vertex_dma_plan dma;
    if (sgx535_vertex_dma_build(count, &dma) != SGX535_VERTEX_DMA_OK || dma.transfer_count != 1)
        return -1;
    memset(words, 0, 15u * sizeof(*words));
    words[1] = dma.transfers[0].descriptor_word;
    words[2] = 0x00200000u;
    words[12] = 0x07030223u;
    words[13] = 0x07042345u;
    words[14] = 0xaf000000u;
    return 0;
}

/* The two seed templates the window meshes combine with their own geometry, scene and target: one
 * triangle, or the fullscreen ISP-mask quad ahead of two. Only a template's PBE words, scene and
 * target requirements and terminate extent depend on the target extent. */
struct seed_layout {
    uint32_t index_words, index_bytes, mte_words, ta_words;
    /* Offsets in the PDS owner (index: in the vertex data) of the sections that move between the
     * two templates. */
    uint32_t index, terminate_pds, event_pds, mte, term, pbe, ta;
};
struct seed_shape {
    uint32_t version, profile, vertices;
    bool mask;
    const uint32_t *indices, *ta_stream;
    const struct seed_layout *at;
};

/* Header 0x54c1 names ISP A (ALWAYS, no depth write), pixel PDS, region clip, output selects, MTE
 * control and TEXSIZE: an ordinary triangle without depth, stencil, colour mask or blend. The
 * mask's 0x54c5 adds ISP C. */
static const uint32_t mte_state[10] = {0x54c1, 0x01d00000, 0,          3u << 16,   12u << 24,
                                       0,      0,          0x04001000, 0x00010000, 0};
static const uint32_t mask_mte_state[11] = {0x54c5, 0x07f00100, 0x02000000, 0,          0, 0,
                                            0,      0,          0x04001000, 0x00010000, 0};
static const uint32_t triangle_ta[17] = {0x40000000, 0x0c02a203, 0x81400003u, 0,          0, 0,
                                         0x02000103, 0x60000000, 0x0c02a201,  0xc0000000u};
/* The quad's four records follow the six ordinary vertices in the same 16-byte DMA stride. The
 * triangle list takes an index count, not a primitive count. */
static const uint32_t mask_ta[17] = {0x40000000, 0x0c02a203, 0x81400006u, 0, 0, 0, 0x02000103,
                                     0x40000000, 0x0c02a203, 0x81400006u, 0, 0, 0, 0x02000103,
                                     0x60000000, 0x0c02a201, 0xc0000000u};
/* The mask set's fullscreen quad in 16x16 window coordinates. */
static const uint32_t mask_quad[16] = {
    0, 0,          0x3f800000, 0x3f800000, 0x41800000, 0,          0x3f800000, 0x3f800000,
    0, 0x41800000, 0x3f800000, 0x3f800000, 0x41800000, 0x41800000, 0x3f800000, 0x3f800000};
/* The window meshes place their own geometry over a seed's vertex section, so its ordinary vertex
 * records are zero. */
static const uint32_t no_vertices[12];
static const uint32_t triangle_indices[6] = {0x00010000, 2};
static const uint32_t mask_indices[6] = {0x00070006, 0x00090008, 0x00070008,
                                         0x00010000, 0x00030002, 0x00050004};

static const struct seed_layout triangle_at = {2, 6, 10, 10, 64, 224, 288, 448, 496, 512, 544};
static const struct seed_layout mask_at = {6, 12, 23, 17, 160, 288, 352, 512, 608, 624, 672};
static const struct seed_shape triangle_seed = {.version = SGX535_TASK_PACKET_DRI_VERSION,
                                                .profile = SGX535_TASK_W1_PACKED_CONSTANT,
                                                .vertices = 3,
                                                .indices = triangle_indices,
                                                .ta_stream = triangle_ta,
                                                .at = &triangle_at};
static const struct seed_shape mask_seed = {.version = SGX535_TASK_PAIR_PACKET_VERSION,
                                            .profile = SGX535_TASK_PAIR_MASK_SET_W1_PACKED_CONSTANT,
                                            .vertices = 10,
                                            .mask = true,
                                            .indices = mask_indices,
                                            .ta_stream = mask_ta,
                                            .at = &mask_at};

static enum sgx535_task_status program_set(struct sgx535_task_packet_word_workspace *w,
                                           const struct seed_shape *t)
{
    if (sgx535_vertex_use_project(4, &w->vertex) != SGX535_VERTEX_USE_OK ||
        sgx535_vertex_pds_project(4, 4, &w->vpds) != SGX535_VERTEX_DMA_OK)
        return SGX535_TASK_UNSUPPORTED;
    w->event = sgx535_pixel_event(SGX535_PIXEL_EVENT_PTOFF_PBE);
    memcpy(w->indices, t->indices, sizeof(w->indices));
    memcpy(w->ta, t->ta_stream, sizeof(w->ta));
    memcpy(w->mte, mte_state, sizeof(mte_state));
    if (t->mask)
        memcpy(w->mte + 12, mask_mte_state, sizeof(mask_mte_state));
    w->secondary[0] = 0xaf000000u;
    sgx535_limm_compose(1, 0, w->request.packed_argb, 1, w->fs);
    /* Constant-fragment producer: no iterator, one output, empty secondary. 07000345 is this path's
     * actual producer word, not the generic 07000365 template. */
    w->fpds[8] = 0x20;
    w->fpds[12] = 0x07000345;
    w->fpds[13] = 0xaf000000u;
    if (!sgx535_mte_emit_program(t->mask ? 11 : 10, w->suse) ||
        !sgx535_mte_emit_program(2, w->suse + 8) ||
        (t->mask && !sgx535_mte_emit_program(10, w->suse + 4)) ||
        state_pds(t->mask ? 11 : 10, w->spds) || (t->mask && state_pds(10, w->spds + 16)))
        return SGX535_TASK_UNSUPPORTED;
    return SGX535_TASK_OK;
}

static void place_sections(struct sgx535_task_packet *p,
                           const struct sgx535_task_packet_word_workspace *w,
                           const struct seed_shape *t, const uint32_t *vertices,
                           const uint32_t terminate_pds[15])
{
    const struct {
        uint32_t id, kind, role, offset, align, count;
        const uint32_t *words;
    } rows[SGX535_TASK_PACKET_SECTIONS] = {
        {VERTICES, SGX535_PACKET_VERTICES, SGX535_TASK_VERTEX_DATA, 0, 16, t->vertices * 4u,
         vertices},
        {INDICES, SGX535_PACKET_INDICES, SGX535_TASK_VERTEX_DATA, t->at->index, 2,
         t->at->index_words, w->indices},
        {VERTEX_USE, SGX535_PACKET_VERTEX_USE, SGX535_TASK_USE_VERTEX, 0, 32, 4, w->vertex.words},
        {FRAGMENT_USE, SGX535_PACKET_FRAGMENT_USE, SGX535_TASK_USE_FRAGMENT, 0, 32, 2, w->fs},
        {STATE_USE, SGX535_PACKET_STATE_USE, SGX535_TASK_USE_VERTEX, 32, 32, 12, w->suse},
        {EVENT_USE, SGX535_PACKET_EVENT_USE, SGX535_TASK_USE_FRAGMENT, 32, 32, 8,
         w->event->use_words},
        {VERTEX_PDS, SGX535_PACKET_VERTEX_PDS, SGX535_TASK_PDS, 0, 32, 16, w->vpds.words},
        {FRAGMENT_PDS, SGX535_PACKET_FRAGMENT_PDS, SGX535_TASK_PDS, 64, 32, 14, w->fpds},
        {SECONDARY_PDS, SGX535_PACKET_SECONDARY_PDS, SGX535_TASK_PDS, 128, 32, 1, w->secondary},
        {STATE_PDS, SGX535_PACKET_STATE_PDS, SGX535_TASK_PDS, 160, 32, t->mask ? 31 : 15, w->spds},
        {TERMINATE_PDS, SGX535_PACKET_TERMINATE_PDS, SGX535_TASK_PDS, t->at->terminate_pds, 32, 15,
         terminate_pds},
        {EVENT_PDS, SGX535_PACKET_EVENT_PDS, SGX535_TASK_PDS, t->at->event_pds, 32, 37,
         w->event->pds_words},
        {MTE_STATE, SGX535_PACKET_MTE_STATE, SGX535_TASK_PDS, t->at->mte, 16, t->at->mte_words,
         w->mte},
        {TERMINATE_STATE, SGX535_PACKET_TERMINATE_STATE, SGX535_TASK_PDS, t->at->term, 16, 2,
         w->term},
        {PBE_STATE, SGX535_PACKET_PBE_STATE, SGX535_TASK_PDS, t->at->pbe, 16, 4, w->pbe.words},
        {TA_STREAM, SGX535_PACKET_TA_STREAM, SGX535_TASK_PDS, t->at->ta, 16, t->at->ta_words,
         w->ta}};
    uint32_t i;
    for (i = 0; i < SGX535_TASK_PACKET_SECTIONS; i++)
        section(p, rows[i].id, rows[i].kind, rows[i].role, rows[i].offset, rows[i].align,
                rows[i].words, rows[i].count);
}

static void place_relocations(struct sgx535_task_packet *p, const struct seed_shape *t,
                              uint32_t target_bytes)
{
    const uint32_t vd = SGX535_TASK_VERTEX_DATA, pds = SGX535_TASK_PDS, w28 = 0xfffffff,
                   w24 = 0xffffff;
    const struct sgx535_packet_relocs rl = {p->relocations, &p->relocation_count};
    sgx535_packet_word_address(rl, VERTEX_PDS, 0, vd, 0, t->vertices * 16u, 16);
    sgx535_packet_use_link(rl, VERTEX_PDS, 16, SGX535_TASK_USE_VERTEX, 0, 16);
    sgx535_packet_use_link(rl, FRAGMENT_PDS, 0, SGX535_TASK_USE_FRAGMENT, 0, 8);
    sgx535_packet_word_address(rl, STATE_PDS, 0, pds, t->at->mte + (t->mask ? 48u : 0u),
                               t->mask ? 44 : 40, 16);
    sgx535_packet_use_link(rl, STATE_PDS, 8, SGX535_TASK_USE_VERTEX, 32, 16);
    if (t->mask) {
        sgx535_packet_word_address(rl, STATE_PDS, 64, pds, t->at->mte, 40, 16);
        sgx535_packet_use_link(rl, STATE_PDS, 72, SGX535_TASK_USE_VERTEX, 48, 16);
    }
    sgx535_packet_word_address(rl, TERMINATE_PDS, 0, pds, t->at->term, 8, 16);
    sgx535_packet_use_link(rl, TERMINATE_PDS, 8, SGX535_TASK_USE_VERTEX, 64, 16);
    sgx535_packet_pds_address(rl, MTE_STATE, 8, 128, 4, w24);
    sgx535_packet_pds_address(rl, MTE_STATE, 16, 64, 56, w24);
    sgx535_packet_word_address(rl, EVENT_PDS, 8, pds, t->at->pbe, 16, 16);
    sgx535_packet_use_link(rl, EVENT_PDS, 0, SGX535_TASK_USE_FRAGMENT, 32, 8);
    sgx535_packet_use_link(rl, EVENT_PDS, 16, SGX535_TASK_USE_FRAGMENT, 48, 16);
    sgx535_packet_address(rl, PBE_STATE, 4, SGX535_TASK_TARGET, 0, target_bytes, 4, 0xfffffffcu, 2,
                          2);
    sgx535_packet_pds_address(rl, TA_STREAM, 0, 160, 60, w28);
    sgx535_packet_word_address(rl, TA_STREAM, 12, vd, t->at->index, t->at->index_bytes, 2);
    sgx535_packet_pds_address(rl, TA_STREAM, 20, 0, 64, w28);
    sgx535_packet_pds_address(rl, TA_STREAM, 28, 224, 60, w28);
    if (t->mask) {
        sgx535_packet_word_address(rl, TA_STREAM, 40, vd, t->at->index + 12, 12, 2);
        sgx535_packet_pds_address(rl, TA_STREAM, 48, 0, 64, w28);
        sgx535_packet_pds_address(rl, TA_STREAM, 56, t->at->terminate_pds, 60, w28);
    }
}

static enum sgx535_task_status construct_words(const struct sgx535_task_request *input,
                                               const struct seed_shape *t, const uint32_t *vertices,
                                               uint32_t width, uint32_t height,
                                               struct sgx535_task_packet *p,
                                               struct sgx535_task_packet_word_workspace *w)
{
    uint32_t stride = (width * 4u + 127u) & ~127u;
    uint32_t target_bytes = stride * height;
    uint32_t terminate_pds[15], i;
    memset(w, 0, sizeof(*w));
    w->request = *input;
    w->surface = (struct sgx535_pbe_surface){width, height, stride, 0, 0, target_bytes};
    w->term[0] = 0x2000;
    w->term[1] = ((width + 15u) >> 4) << 16 | ((height + 15u) >> 4);
    if (w->request.version != t->version || w->request.profile != t->profile ||
        w->request.core_id != SGX535_ENGINE121_CORE_ID ||
        w->request.revision != SGX535_ENGINE121_REVISION || w->request.reserved[0] ||
        w->request.reserved[1] || w->request.reserved[2])
        return SGX535_TASK_UNSUPPORTED;
    if (sgx535_pbe_state_project(&w->surface, &w->pbe) ||
        sgx535_engine121_scene_build(width, height, &w->scene) != SGX535_ENGINE121_OK ||
        program_set(w, t) != SGX535_TASK_OK || state_pds(2, terminate_pds))
        return SGX535_TASK_UNSUPPORTED;
    memset(p, 0, sizeof(*p));
    p->version = w->request.version;
    p->profile = w->request.profile;
    p->core_id = w->request.core_id;
    p->revision = w->request.revision;
    p->width = width;
    p->height = height;
    p->stride_bytes = stride;
    p->packed_argb = w->request.packed_argb;
    p->section_count = SGX535_TASK_PACKET_SECTIONS;
    p->ta_stream_section = TA_STREAM;
    p->event_pds_section = EVENT_PDS;
    place_sections(p, w, t, vertices, terminate_pds);
    place_relocations(p, t, target_bytes);
    for (i = 0; i < SGX535_TASK_IMAGE_ROLES; i++)
        p->requirements[i] =
            (struct sgx535_task_requirement){i, SGX535_TASK_ACCESS_READ, 4096, 4096};
    p->requirements[SGX535_TASK_TARGET].minimum_bytes = (uint32_t)page_up(target_bytes);
    p->requirements[SGX535_TASK_TARGET].access = SGX535_TASK_ACCESS_WRITE;
    p->requirements[SGX535_TASK_SCENE].minimum_bytes = (uint32_t)page_up(w->scene.allocation_bytes);
    p->requirements[SGX535_TASK_SCENE].access |= SGX535_TASK_ACCESS_WRITE;
    for (i = SGX535_TASK_DPM_TABLES; i <= SGX535_TASK_DPM_PARAMETERS; i++) {
        p->requirements[i].minimum_bytes = 32u * 1024u * 1024u;
        p->requirements[i].access |= SGX535_TASK_ACCESS_WRITE;
    }
    p->requirements[SGX535_TASK_DPM_PARAMETERS].alignment = 1024u * 1024u;
    return SGX535_TASK_OK;
}

static enum sgx535_task_status construct(const struct sgx535_task_request *r,
                                         struct sgx535_task_packet *p,
                                         struct sgx535_task_packet_word_workspace *words)
{
    return construct_words(r, &triangle_seed, no_vertices, 64, 64, p, words);
}
enum sgx535_task_status sgx535_task_packet_seed16(uint32_t core, uint32_t revision,
                                                  struct sgx535_task_packet *p)
{
    struct sgx535_task_packet_word_workspace words;
    struct sgx535_task_request metadata = {0};
    metadata.version = SGX535_TASK_PACKET_DRI_VERSION;
    metadata.profile = SGX535_TASK_W1_PACKED_CONSTANT;
    metadata.core_id = core;
    metadata.revision = revision;
    return construct_words(&metadata, &triangle_seed, no_vertices, 16, 16, p, &words);
}

static enum sgx535_task_status pair_construct(const struct sgx535_task_pair_request *r,
                                              struct sgx535_task_packet *p,
                                              struct sgx535_task_packet_word_workspace *words)
{
    struct sgx535_task_request metadata = {0};
    uint32_t vertices[40] = {0};
    if (r->reserved[0] || r->reserved[1] || r->reserved[2])
        return SGX535_TASK_UNSUPPORTED;
    metadata.version = r->version;
    metadata.profile = r->profile;
    metadata.core_id = r->core_id;
    metadata.revision = r->revision;
    metadata.packed_argb = r->packed_argb;
    memcpy(vertices + 24, mask_quad, sizeof(mask_quad));
    return construct_words(&metadata, &mask_seed, vertices, 16, 16, p, words);
}

static enum sgx535_task_status publish(enum sgx535_task_status result,
                                       struct sgx535_task_packet *out,
                                       const struct sgx535_task_packet *workspace)
{
    if (result == SGX535_TASK_OK)
        memcpy(out, workspace, sizeof(*out));
    return result;
}

static int word_arguments(const struct sgx535_task_packet_word_workspace *words,
                          const void *request, unsigned long request_bytes,
                          const struct sgx535_task_packet *out,
                          const struct sgx535_task_packet *packet)
{
    return words &&
           (!POULSBACK_SELFCHECK || (!overlap(words, sizeof(*words), request, request_bytes) &&
                                     !overlap(words, sizeof(*words), out, sizeof(*out)) &&
                                     !overlap(words, sizeof(*words), packet, sizeof(*packet))));
}

static int pair_arguments(const struct sgx535_task_pair_request *r,
                          const struct sgx535_task_packet *out, const struct sgx535_task_packet *w,
                          const struct sgx535_task_packet_word_workspace *words)
{
    return r && out && w &&
           (!POULSBACK_SELFCHECK ||
            (!overlap(w, sizeof(*w), r, sizeof(*r)) && !overlap(w, sizeof(*w), out, sizeof(*out)) &&
             !overlap(out, sizeof(*out), r, sizeof(*r)))) &&
           word_arguments(words, r, sizeof(*r), out, w);
}

enum sgx535_task_status sgx535_task_pair_mask_set_packet_build_words(
    const struct sgx535_task_pair_request *r, struct sgx535_task_packet *out,
    struct sgx535_task_packet *workspace, struct sgx535_task_packet_word_workspace *words)
{
    if (r && r->profile != SGX535_TASK_PAIR_MASK_SET_W1_PACKED_CONSTANT)
        return SGX535_TASK_UNSUPPORTED;
    if (!pair_arguments(r, out, workspace, words))
        return SGX535_TASK_INVALID;
    return publish(pair_construct(r, workspace, words), out, workspace);
}

enum sgx535_task_status
sgx535_task_packet_build_words(const struct sgx535_task_request *r, struct sgx535_task_packet *out,
                               struct sgx535_task_packet *workspace,
                               struct sgx535_task_packet_word_workspace *words)
{
    if (!r || !out || !workspace ||
        (POULSBACK_SELFCHECK && (overlap(workspace, sizeof(*workspace), r, sizeof(*r)) ||
                                 overlap(workspace, sizeof(*workspace), out, sizeof(*out)))) ||
        !word_arguments(words, r, sizeof(*r), out, workspace))
        return SGX535_TASK_INVALID;
    return publish(construct(r, workspace, words), out, workspace);
}

enum sgx535_task_status sgx535_task_packet_build(const struct sgx535_task_request *r,
                                                 struct sgx535_task_packet *out,
                                                 struct sgx535_task_packet *workspace)
{
    struct sgx535_task_packet_word_workspace words;
    return sgx535_task_packet_build_words(r, out, workspace, &words);
}
