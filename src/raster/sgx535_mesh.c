// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_mesh.h"
#include "poulsback_selfcheck.h"
#include "sgx535_single_sample_internal.h"
#include "sgx535_background_internal.h"
#include "sgx535_window_programs.h"
#include "sgx535_vertex_dma.h"
#include "sgx535_mte_state.h"
#include "sgx535_pbe_state.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_packet_reloc.h"
#include "sgx535_reloc_value.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_secondary_upload_internal.h"
#include <errno.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "sgx535_task_launch_prefix_internal.h"
#include "sgx535_bytes.h"

/* The window of the one convention the product builds (the Win7 GL raster tuple, single sample;
 * struct sgx535_window_mesh_window) over 1..2048 pixels per axis. */
static int source_window(const struct sgx535_window_mesh_request *r)
{
    uint32_t scale[3] = {0, 0, 0x3f000000}, translate[3] = {0, 0, 0x3f000000};
    if (r->window.origin != 1 || r->window.reserved)
        return 0;
    if (!r->width || !r->height || r->width > 2048 || r->height > 2048)
        return 0;
    /* Integer extents up to 2048 are exact F32 values; dividing by two changes only the
     * exponent. */
    scale[0] = translate[0] = uint_f32(r->width) - 0x00800000u;
    translate[1] = uint_f32(r->height) - 0x00800000u;
    scale[1] = translate[1] | 0x80000000u;
    return r->window.half_pixel_center == 1 && r->window.bottom_edge_rule == 1 &&
           r->window.sample_mask == 0xffffffffu && r->window.min_samples == 0u &&
           !memcmp(r->window.viewport_scale_f32, scale, sizeof(scale)) &&
           !memcmp(r->window.viewport_translate_f32, translate, sizeof(translate));
}

static uint32_t page_bytes(uint32_t bytes)
{
    return (bytes + 4095u) & ~4095u;
}
static int nonnegative_bound(uint32_t v, uint32_t max, int signed_zero)
{
    uint32_t magnitude = v & 0x7fffffffu;
    return magnitude <= max && (!(v >> 31) || (signed_zero && !magnitude));
}
static bool clip_space(const struct sgx535_window_mesh_request *r)
{
    return r->version == SGX535_WINDOW_MESH_CLIP_VERSION;
}
static bool request_version(const struct sgx535_window_mesh_request *r)
{
    return clip_space(r) ? r->cull <= SGX535_WINDOW_MESH_CULL_CCW
                         : r->version == SGX535_WINDOW_MESH_VERSION && !r->cull;
}
/* Window space: x and y in the target, z in 0..1 and a positive finite 1/W,
 * exactly 1 without inputs. Clip space: any four finite words. */
static bool position(const struct sgx535_window_mesh_request *r, const uint32_t p[4], bool no_input)
{
    if (clip_space(r))
        return finite(p[0]) && finite(p[1]) && finite(p[2]) && finite(p[3]);
    return nonnegative_bound(p[0], uint_f32(r->width), 1) &&
           nonnegative_bound(p[1], uint_f32(r->height), 1) &&
           nonnegative_bound(p[2], 0x3f800000u, 1) && p[3] && p[3] < 0x7f800000u &&
           (!no_input || p[3] == 0x3f800000u);
}

static bool geometry_spans(const struct sgx535_window_mesh_request *r)
{
    return span(r->vertices, (unsigned long)r->vertex_count * sizeof(*r->vertices)) &&
           span(r->indices, (unsigned long)r->index_count * sizeof(*r->indices));
}
/* The pre-screen of the no-input slice: spans, counts, the solid program's four finite uniform
 * words and the vertices. The PA0 task refuses what it cannot place. */
static enum sgx535_task_status no_input_source(const struct sgx535_window_mesh_request *r)
{
    if (!span(r, sizeof(*r)))
        return SGX535_TASK_INVALID;
    if (!request_version(r) || r->profile != SGX535_WINDOW_MESH_PROFILE ||
        r->core_id != SGX535_ENGINE121_CORE_ID || r->revision != SGX535_ENGINE121_REVISION ||
        r->interpolation != SGX535_WINDOW_MESH_NO_INPUT ||
        r->order != SGX535_WINDOW_MESH_DEINDEXED || r->vertex_count < 3 ||
        r->vertex_count > SGX535_WINDOW_MESH_MAX_VERTICES || r->vertex_count % 3u ||
        r->index_count != r->vertex_count || !r->width || r->width > 2048 || !r->height ||
        r->height > 2048 || r->reserved[0] || r->reserved[1] || r->reserved[2] ||
        r->uniform_word_count != SGX535_WINDOW_SOLID_UNIFORMS || !r->uniforms)
        return SGX535_TASK_UNSUPPORTED;
    if (!geometry_spans(r) || !span(r->uniforms, (unsigned long)r->uniform_word_count * 4u))
        return SGX535_TASK_INVALID;
    for (uint32_t i = 0; i < r->uniform_word_count; i++)
        if (!finite(r->uniforms[i]))
            return SGX535_TASK_UNSUPPORTED;
    for (uint32_t i = 0; i < r->vertex_count; i++) {
        const struct sgx535_window_mesh_vertex *v = &r->vertices[i];
        if (!position(r, v->window_xyz_reciprocal_w, true) || r->indices[i] != i)
            return SGX535_TASK_UNSUPPORTED;
        for (uint32_t c = 0; c < 4; c++)
            if (v->rgba[c])
                return SGX535_TASK_UNSUPPORTED;
    }
    return SGX535_TASK_OK;
}
static enum sgx535_task_status storage_plan(uint32_t vertices, uint32_t indices, uint32_t words,
                                            struct sgx535_window_mesh_storage *out)
{
    struct sgx535_window_mesh_storage p = {0};
    if (!out)
        return SGX535_TASK_INVALID;
    if (vertices < 3 || vertices > SGX535_WINDOW_MESH_MAX_VERTICES || indices < 3 ||
        indices > SGX535_WINDOW_MESH_MAX_INDICES || indices % 3u)
        return SGX535_TASK_UNSUPPORTED;
    p.foreground_vertex_bytes = vertices * words * 4u;
    p.mask_vertex_offset_bytes = p.foreground_vertex_bytes;
    p.vertex_bytes = p.foreground_vertex_bytes + 64u;
    p.index_offset_bytes = p.vertex_bytes;
    p.foreground_index_offset_bytes = p.index_offset_bytes + 12u;
    p.foreground_index_bytes = indices * 2u;
    p.index_bytes = (12u + p.foreground_index_bytes + 3u) & ~3u;
    p.bytes = p.index_offset_bytes + p.index_bytes;
    p.allocation_bytes = page_bytes(p.bytes);
    *out = p;
    return SGX535_TASK_OK;
}
static enum sgx535_task_status
sgx535_window_mesh_input_storage_plan(const struct sgx535_window_mesh_request *r,
                                      struct sgx535_window_mesh_storage *out)
{
    return storage_plan(r->vertex_count, r->index_count,
                        r->interpolation == SGX535_WINDOW_MESH_NO_INPUT ? 4u : 8u, out);
}
/* Uniform words are all or nothing, and the geometry and scratch capacities hold the count-derived
 * plan. */
static bool sgx535_window_mesh_request_inputs(const struct sgx535_window_mesh_request *r,
                                              uint32_t capacity, uint32_t scratch_capacity)
{
    struct sgx535_window_mesh_storage p;
    return span(r, sizeof(*r)) && r->uniform_word_count < SGX535_FRAGMENT_UNIFORM_WORDS &&
           (!!r->uniform_word_count == !!r->uniforms) &&
           sgx535_window_mesh_input_storage_plan(r, &p) == SGX535_TASK_OK && capacity >= p.bytes &&
           scratch_capacity >= p.bytes;
}
/* Every span a construction touches is valid and disjoint: ROOT (the request, or the request that
 * holds it), the request's arrays, the output, the geometry, the workspace, the scratch and the
 * spans the caller put in L first. */
static bool sgx535_window_mesh_arguments(struct cpu_spans *l, const void *root,
                                         unsigned long root_bytes,
                                         const struct sgx535_window_mesh_request *r,
                                         const void *out, unsigned long out_bytes,
                                         const uint8_t *geometry, uint32_t capacity, const void *w,
                                         unsigned long w_bytes, uint8_t *scratch,
                                         uint32_t scratch_capacity)
{
    if (!sgx535_window_mesh_request_inputs(r, capacity, scratch_capacity))
        return false;
    const struct cpu_span all[] = {
        {root, root_bytes},
        {r->vertices, (unsigned long)r->vertex_count * sizeof(*r->vertices)},
        {r->indices, (unsigned long)r->index_count * sizeof(*r->indices)},
        {r->uniforms, (unsigned long)r->uniform_word_count * 4u},
        {out, out_bytes},
        {geometry, capacity},
        {w, w_bytes},
        {scratch, scratch_capacity}};
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++)
        if (all[i].bytes)
            spans_add(l, all[i].p, all[i].bytes);
    return spans_disjoint(l);
}
/* A frozen copy is the request it copied: the contiguous scalar runs byte for byte (no padding
 * between them), the pointers and the uniform count as they are. Only POULSBACK_SELFCHECK asks. */
static bool sgx535_window_mesh_same_request(const struct sgx535_window_mesh_request *a,
                                            const struct sgx535_window_mesh_request *b)
{
    return !memcmp(a, b, offsetof(struct sgx535_window_mesh_request, vertices)) &&
           !memcmp(&a->vertices, &b->vertices, 2 * sizeof(a->vertices)) &&
           !memcmp(&a->vertex_count, &b->vertex_count, 5 * sizeof(a->vertex_count)) &&
           a->uniforms == b->uniforms && a->uniform_word_count == b->uniform_word_count &&
           a->cull == b->cull;
}
_Static_assert(offsetof(struct sgx535_window_mesh_request, indices) ==
                       offsetof(struct sgx535_window_mesh_request, vertices) + sizeof(void *) &&
                   offsetof(struct sgx535_window_mesh_request, reserved) ==
                       offsetof(struct sgx535_window_mesh_request, vertex_count) + 8 &&
                   sizeof(((struct sgx535_window_mesh_request *)0)->reserved) == 12,
               "the request's pointers and its count words are contiguous");
static bool
sgx535_window_mesh_same_background(const struct sgx535_window_mesh_background_request *a,
                                   const struct sgx535_window_mesh_background_request *b)
{
    return !memcmp(a, b, offsetof(struct sgx535_window_mesh_background_request, foreground)) &&
           sgx535_window_mesh_same_request(&a->foreground, &b->foreground);
}
static bool sgx535_window_mesh_copied_inputs(const struct sgx535_window_mesh_request *r,
                                             const uint8_t *geometry,
                                             const struct sgx535_window_mesh_storage *p)
{
    uint32_t i, j, stride = p->foreground_vertex_bytes / r->vertex_count;
    for (i = 0; i < r->vertex_count; i++)
        for (j = 0; j < 4; j++)
            if (ld32(geometry + i * stride + j * 4u) != r->vertices[i].window_xyz_reciprocal_w[j] ||
                (stride == 32u
                     ? ld32(geometry + i * stride + 16u + j * 4u) != r->vertices[i].rgba[j]
                     : r->vertices[i].rgba[j] != 0))
                return false;
    for (i = 0; i < r->index_count; i++) {
        const uint8_t *v = geometry + p->foreground_index_offset_bytes + i * 2u;
        if (((uint32_t)v[0] | (uint32_t)v[1] << 8) != r->indices[i])
            return false;
    }
    return true;
}
/* A payload buffer a section source names: its base and capacity. */
struct sgx535_payload_row {
    uint32_t source;
    uint8_t *base;
    uint32_t capacity;
};
static uint8_t *sgx535_payload_find(const struct sgx535_payload_row *rows, unsigned count,
                                    uint32_t source, uint32_t offset, uint32_t bytes)
{
    for (unsigned i = 0; i < count; i++)
        if (rows[i].source == source)
            return offset <= rows[i].capacity && bytes <= rows[i].capacity - offset
                       ? rows[i].base + offset
                       : 0;
    return 0;
}
static enum sgx535_task_status geometry_build(const struct sgx535_window_mesh_request *r,
                                              struct sgx535_window_mesh_storage *p,
                                              uint8_t *geometry)
{
    static const uint32_t mask[6] = {0, 1, 2, 3, 2, 1};
    uint32_t i, j, width = uint_f32(r->width), height = uint_f32(r->height);
    uint32_t stride = p->foreground_vertex_bytes / r->vertex_count;
    const int no_input = r->interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    if (r->order != SGX535_WINDOW_MESH_INDEXED && r->order != SGX535_WINDOW_MESH_DEINDEXED)
        return SGX535_TASK_UNSUPPORTED;
    if (r->order == SGX535_WINDOW_MESH_DEINDEXED &&
        (r->vertex_count != r->index_count || r->vertex_count % 3u))
        return SGX535_TASK_UNSUPPORTED;
    memset(geometry, 0, p->bytes);
    for (i = 0; i < r->vertex_count; i++) {
        const struct sgx535_window_mesh_vertex *v = &r->vertices[i];
        if (!position(r, v->window_xyz_reciprocal_w, no_input))
            return SGX535_TASK_UNSUPPORTED;
        for (j = 0; j < 4; j++) {
            if (no_input ? v->rgba[j] != 0 : v->rgba[j] > 0x3f800000u)
                return SGX535_TASK_UNSUPPORTED;
            st32(geometry + i * stride + j * 4u, v->window_xyz_reciprocal_w[j]);
            if (!no_input)
                st32(geometry + i * stride + 16u + j * 4u, v->rgba[j]);
        }
    }
    for (i = 0; i < 4; i++) {
        uint8_t *v = geometry + p->mask_vertex_offset_bytes + i * 16u;
        st32(v, (i & 1u) ? width : 0);
        st32(v + 4, (i & 2u) ? height : 0);
        st32(v + 8, 0x3f800000u);
        st32(v + 12, 0x3f800000u);
    }
    for (i = 0; i < 6u + r->index_count; i++) {
        uint32_t index = i < 6 ? mask[i] : r->indices[i - 6u];
        uint8_t *v = geometry + p->index_offset_bytes + i * 2u;
        if (i >= 6 && (index >= r->vertex_count ||
                       (r->order == SGX535_WINDOW_MESH_DEINDEXED && index != i - 6u)))
            return SGX535_TASK_UNSUPPORTED;
        v[0] = (uint8_t)index;
        v[1] = (uint8_t)(index >> 8);
    }
    if (r->interpolation == SGX535_VARYING_FLAT_REPLICATED) {
        for (i = 0; i < r->index_count; i += 3)
            for (j = 1; j < 3; j++)
                if (memcmp(r->vertices[r->indices[i]].rgba, r->vertices[r->indices[i + j]].rgba,
                           16))
                    return SGX535_TASK_UNSUPPORTED;
    } else if (!no_input && r->interpolation != SGX535_VARYING_SMOOTH)
        return SGX535_TASK_UNSUPPORTED;
    return SGX535_TASK_OK;
}
static void publish(void *out, const void *image, unsigned long image_bytes, uint8_t *geometry,
                    const uint8_t *scratch, uint32_t geometry_bytes)
{
    memcpy(out, image, image_bytes);
    memcpy(geometry, scratch, geometry_bytes);
}
/* SECONDARY is the caller's source id of the secondary upload. */
static void use_rows(struct sgx535_window_mesh_task *p, uint32_t secondary,
                     struct sgx535_payload_row *rows)
{
    rows[0] = (struct sgx535_payload_row){SGX535_WINDOW_MESH_VERTEX_USE, p->vertex_use,
                                          sizeof(p->vertex_use)};
    rows[1] = (struct sgx535_payload_row){SGX535_WINDOW_MESH_FRAGMENT_USE, p->fragment_use,
                                          sizeof(p->fragment_use)};
    rows[2] =
        (struct sgx535_payload_row){secondary, p->secondary_upload, sizeof(p->secondary_upload)};
}
static uint8_t *section_bytes(struct sgx535_window_mesh_task *p, uint32_t source, uint32_t offset,
                              uint32_t bytes)
{
    struct sgx535_payload_row rows[4] = {{SGX535_WINDOW_MESH_PDS, p->pds, sizeof(p->pds)}};
    use_rows(p, SGX535_WINDOW_MESH_SECONDARY_UPLOAD, rows + 1);
    return sgx535_payload_find(rows, 4, source, offset, bytes);
}
enum sgx535_task_status
sgx535_window_mesh_fragment_layout(uint32_t words, struct sgx535_window_mesh_fragment_layout *out)
{
    struct sgx535_window_mesh_fragment_layout p;
    if (!out)
        return SGX535_TASK_INVALID;
    if (!words || words > SGX535_NIR_MAX_WORDS || (words & 1u))
        return SGX535_TASK_UNSUPPORTED;
    p.code_bytes = words * 4u;
    p.event_offset_bytes = (p.code_bytes + 31u) & ~31u;
    p.foreground_extent_bytes = p.event_offset_bytes + 32u;
    p.background_offset_bytes = p.foreground_extent_bytes < SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES
                                    ? SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES
                                    : p.foreground_extent_bytes;
    p.clear_offset_bytes = p.background_offset_bytes + 32u;
    *out = p;
    return SGX535_TASK_OK;
}
static int window_secondary_relocation(struct sgx535_window_mesh_task *p, uint32_t kind,
                                       uint32_t section, uint32_t offset, uint32_t role,
                                       uint32_t target, uint32_t bytes, uint32_t alignment,
                                       uint32_t mask, uint32_t right, uint32_t left)
{
    if (p->relocation_count >= SGX535_WINDOW_MESH_RELOCS || section >= p->section_count ||
        offset > p->sections[section].byte_count || 4u > p->sections[section].byte_count - offset ||
        target > p->requirements[role].minimum_bytes ||
        bytes > p->requirements[role].minimum_bytes - target)
        return 0;
    p->relocations[p->relocation_count++] = (struct sgx535_task_packet_reloc){
        kind, section, offset, role, target, bytes, alignment, mask, right, left};
    return 1;
}
/* A PDS section [offset, offset + bytes) inside the PDS resource's minimum;
 * *end grows to the end of the highest one. */
static bool pds_extend(const struct sgx535_window_mesh_task *p, uint32_t offset, uint32_t bytes,
                       uint32_t *end)
{
    const uint32_t minimum = p->requirements[SGX535_TASK_PDS].minimum_bytes;
    if (offset > minimum || bytes > minimum - offset)
        return false;
    if (*end < offset + bytes)
        *end = offset + bytes;
    return true;
}
static enum sgx535_task_status window_secondary_compose(struct sgx535_window_mesh_workspace *w)
{
    struct sgx535_window_mesh_task *p = &w->result.foreground;
    struct sgx535_window_mesh_secondary_layout *s = &p->secondary;
    const struct sgx535_normalized_pa0_task *program = &w->pa0_task;
    struct sgx535_ordinary_secondary_dms dms;
    struct sgx535_vertex_dma_plan dma;
    uint32_t secondary = SGX535_TASK_PACKET_SECTIONS, mte = secondary, event = secondary, i;
    uint32_t pds_end = 0;
    memcpy(s->logical_uniform_words_used, program->logical_uniform_words_used,
           sizeof(s->logical_uniform_words_used));
    s->logical_uniform_extent = program->logical_uniform_extent;
    s->physical_sa_words = program->physical_sa_words;
    s->reserved_sa_words = program->reserved_sa_words;
    s->uniform_sa_words = program->uniform_sa_words;
    s->literal_sa_words = program->literal_sa_words;
    s->sampler_state_sa_words = program->sampler_state_sa_words;
    if (s->logical_uniform_extent > w->uniform_word_count ||
        s->reserved_sa_words != !!s->physical_sa_words ||
        s->uniform_sa_words != s->logical_uniform_extent || s->literal_sa_words ||
        s->sampler_state_sa_words ||
        s->physical_sa_words != s->reserved_sa_words + s->uniform_sa_words + s->literal_sa_words +
                                    s->sampler_state_sa_words)
        return SGX535_TASK_UNSUPPORTED;
    if (!s->physical_sa_words)
        return SGX535_TASK_OK;
    if (!sgx535_ordinary_secondary_plan(s->physical_sa_words, &dma) ||
        !sgx535_ordinary_secondary_dms(p->fragment.primary_register_count, p->fragment_temp_words,
                                       s->physical_sa_words, &dms))
        return SGX535_TASK_UNSUPPORTED;
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_window_mesh_section *section = &p->sections[i];
        if (section->role == SGX535_TASK_PDS &&
            !pds_extend(p, section->resource_byte_offset, section->byte_count, &pds_end))
            return SGX535_TASK_UNSUPPORTED;
    }
    for (i = 0; i < w->result.background.section_count; i++) {
        const struct sgx535_background_section *section = &w->result.background.sections[i];
        if (section->role == SGX535_BACKGROUND_PDS &&
            !pds_extend(p, section->resource_offset, section->byte_count, &pds_end))
            return SGX535_TASK_UNSUPPORTED;
    }
    if (pds_end > UINT32_MAX - 31u)
        return SGX535_TASK_UNSUPPORTED;
    s->secondary_resource_offset_bytes = (pds_end + 31u) & ~31u;
    s->secondary_program_bytes = (16u + dma.transfer_count + 2u) * 4u;
    s->upload_resource_offset_bytes =
        s->secondary_resource_offset_bytes + SGX535_ORDINARY_SECONDARY_CAPACITY;
    s->upload_bytes = s->physical_sa_words * 4u;
    s->empty_use_offset_bytes = p->fragment_use_extent_bytes;
    if (s->secondary_resource_offset_bytes > p->requirements[SGX535_TASK_PDS].minimum_bytes ||
        SGX535_ORDINARY_SECONDARY_CAPACITY + s->upload_bytes >
            p->requirements[SGX535_TASK_PDS].minimum_bytes - s->secondary_resource_offset_bytes ||
        s->empty_use_offset_bytes > sizeof(p->fragment_use) ||
        8u > sizeof(p->fragment_use) - s->empty_use_offset_bytes ||
        !sgx535_ordinary_secondary_emit(s->physical_sa_words, w->uniforms, p->secondary_upload,
                                        sizeof(p->secondary_upload)))
        return SGX535_TASK_UNSUPPORTED;
    for (i = 0; i < p->section_count; i++) {
        if (p->sections[i].kind == SGX535_PACKET_SECONDARY_PDS)
            secondary = i;
        else if (p->sections[i].kind == SGX535_PACKET_MTE_STATE)
            mte = i;
        else if (p->sections[i].kind == SGX535_PACKET_EVENT_USE)
            event = i;
    }
    if (secondary == SGX535_TASK_PACKET_SECTIONS || mte == SGX535_TASK_PACKET_SECTIONS ||
        event == SGX535_TASK_PACKET_SECTIONS || p->sections[secondary].byte_count != 4u ||
        p->sections[mte].byte_count != (p->version == SGX535_WINDOW_MESH_CLIP_VERSION
                                            ? SGX535_WINDOW_MESH_CLIP_MTE_BYTES
                                            : 92u) ||
        p->sections[event].byte_count != 32u)
        return SGX535_TASK_UNSUPPORTED;
    p->sections[secondary].source = SGX535_WINDOW_MESH_SECONDARY_UPLOAD;
    p->sections[secondary].byte_offset = 0;
    p->sections[secondary].byte_count = SGX535_ORDINARY_SECONDARY_CAPACITY + s->upload_bytes;
    p->sections[secondary].resource_byte_offset = s->secondary_resource_offset_bytes;
    p->sections[event].byte_count += 8u;
    st32(p->fragment_use + s->empty_use_offset_bytes, 0);
    st32(p->fragment_use + s->empty_use_offset_bytes + 4u, 0xf8040140u);
    p->fragment_use_extent_bytes += 8u;
    p->requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes =
        page_bytes(p->fragment_use_extent_bytes);
    st32(p->pds + p->sections[mte].byte_offset + 8u, 0x10000000u);
    st32(p->pds + p->sections[mte].byte_offset + 12u, dms.word);
    for (i = 0; i < p->relocation_count; i++) {
        struct sgx535_task_packet_reloc *r = &p->relocations[i];
        if (r->section == mte && r->section_byte_offset == 8u && r->role == SGX535_TASK_PDS) {
            r->resource_byte_offset = s->secondary_resource_offset_bytes;
            r->span_bytes = s->secondary_program_bytes;
        }
    }
    for (i = 0; i < dma.transfer_count; i++)
        if (!window_secondary_relocation(
                p, SGX535_PACKET_DRI_OFFSET, secondary, i ? 32u : 0u, SGX535_TASK_PDS,
                s->upload_resource_offset_bytes + dma.transfers[i].source_byte_offset,
                dma.transfers[i].word_count * 4u, 4, 0xffffffffu, 0, 0))
            return SGX535_TASK_UNSUPPORTED;
    if (!window_secondary_relocation(p, SGX535_PACKET_USE_BANK, secondary, 8,
                                     SGX535_TASK_USE_FRAGMENT, s->empty_use_offset_bytes, 8, 32,
                                     0xf, 0, 0) ||
        !window_secondary_relocation(p, SGX535_PACKET_USE_ENTRY, secondary, 8,
                                     SGX535_TASK_USE_FRAGMENT, s->empty_use_offset_bytes, 8, 32,
                                     0xf0, 15, 4) ||
        !window_secondary_relocation(p, SGX535_PACKET_USE_ENTRY, secondary, 8,
                                     SGX535_TASK_USE_FRAGMENT, s->empty_use_offset_bytes, 8, 32,
                                     0x7ff00, 4, 8))
        return SGX535_TASK_UNSUPPORTED;
    return SGX535_TASK_OK;
}
/* A clip-space image keeps the 768-byte PDS image: the PBE state's and the TA stream's bytes follow
 * the longer MTE state (576..684) packed, while their placements move past it and past the
 * background's PDS programs (768..836). The depth composition places its own stream. */
enum clip_pds { CLIP_PBE_BYTES = 684, CLIP_PBE = 688, CLIP_TA_BYTES = 700, CLIP_TA = 848 };
static bool clip_placement(struct sgx535_window_mesh_section *d)
{
    uint32_t window = d->byte_offset;
    if (d->kind == SGX535_PACKET_MTE_STATE) {
        d->byte_count = SGX535_WINDOW_MESH_CLIP_MTE_BYTES;
        return window == 576;
    }
    if (d->kind == SGX535_PACKET_PBE_STATE) {
        d->byte_offset = CLIP_PBE_BYTES;
        d->resource_byte_offset = CLIP_PBE;
        return window == 672 && d->byte_count == CLIP_TA_BYTES - CLIP_PBE_BYTES;
    }
    if (d->kind == SGX535_PACKET_TA_STREAM) {
        d->byte_offset = CLIP_TA_BYTES;
        d->resource_byte_offset = CLIP_TA;
        return window == 688 && d->byte_count == SGX535_WINDOW_MESH_PDS_BYTES - CLIP_TA_BYTES;
    }
    return true;
}
/* Indexed by enum sgx535_window_fragment_io. The generic F32 family also rewrites words of the
 * primary seed (the fragment PDS, the MTE state and the 11-output state PDS); those follow its
 * row. */
static const struct {
    uint32_t program, clip_mte_header;
} io_families[] = {[SGX535_WINDOW_PRIMARY_COLOR] = {SGX535_WINDOW_PROGRAM_COLOUR_PRIMARY,
                                                    SGX535_WINDOW_MESH_CLIP_MTE_HEADER},
                   [SGX535_WINDOW_GENERIC0_F32] = {SGX535_WINDOW_PROGRAM_COLOUR_F32,
                                                   SGX535_WINDOW_MESH_CLIP_F32_MTE_HEADER}};
/* The clip-space foreground MTE record (sgx535_mesh.h) from the window-space MTE state WINDOW:
 * viewport words translate then scale per axis, EMGD's W clamp (1e-7) and MTE control, then the
 * mask's record. */
static bool clip_mte(uint8_t *dst, const uint8_t *window,
                     const struct sgx535_window_mesh_request *r, enum sgx535_window_fragment_io io)
{
    const uint32_t shade = r->interpolation == SGX535_VARYING_FLAT_REPLICATED ? 3u : 0u;
    const bool generic = io != SGX535_WINDOW_PRIMARY_COLOR;
    if (ld32(window) != 0x54c1u || ld32(window + 32) != 0x10000u || ld32(window + 48) != 0x54c5u)
        return false;
    memset(dst, 0, SGX535_WINDOW_MESH_CLIP_MTE_BYTES);
    st32(dst, io_families[io].clip_mte_header);
    memcpy(dst + 4, window + 4, 16); /* ISP A, pixel PDS */
    for (uint32_t i = 0; i < 3; i++) {
        st32(dst + 20 + i * 8u, r->window.viewport_translate_f32[i]);
        st32(dst + 24 + i * 8u, r->window.viewport_scale_f32[i]);
    }
    st32(dst + 44, generic ? 0x08001000u : ld32(window + 28));
    st32(dst + 48, 0x33d6bf95u);
    /* Draw clipped edges (19), shade (18:17, flat: vertex 2), W clamp (15) and the
     * cull mode; bit 16 clear. */
    st32(dst + 52, 0x00080000u | shade << 17 | 0x8000u | r->cull);
    st32(dst + 56, generic ? 7u : ld32(window + 36));
    /* +60: the generic family's TEXFLOAT 0, else the DMA's sixteenth word. */
    memcpy(dst + SGX535_WINDOW_MESH_CLIP_MASK_MTE, window + 48, 44);
    return true;
}
/* The state programs DMA the mask's record from its new place and the
 * foreground's sixteen words; the pixel event reads the moved PBE state. */
static bool clip_relocation(uint32_t kind, struct sgx535_task_packet_reloc *a)
{
    if (kind == SGX535_PACKET_STATE_PDS && !a->section_byte_offset &&
        a->resource_byte_offset == 624 && a->span_bytes == 44)
        a->resource_byte_offset = 576u + SGX535_WINDOW_MESH_CLIP_MASK_MTE;
    else if (kind == SGX535_PACKET_STATE_PDS && a->section_byte_offset == 64 &&
             a->resource_byte_offset == 576 && a->span_bytes == 40)
        a->span_bytes = 64;
    else if (kind == SGX535_PACKET_EVENT_PDS && a->section_byte_offset == 8 &&
             a->resource_byte_offset == 672 && a->span_bytes == 16)
        a->resource_byte_offset = CLIP_PBE;
    else
        return false;
    return true;
}
static enum sgx535_task_status construct(const struct sgx535_window_mesh_request *r,
                                         struct sgx535_window_mesh_workspace *w, uint8_t *geometry,
                                         enum sgx535_window_fragment_io io)
{
    struct sgx535_window_mesh_task *p = &w->result.foreground;
    const struct sgx535_task_packet *seed;
    struct sgx535_pbe_surface surface;
    struct sgx535_pbe_state pbe;
    struct sgx535_window_mesh_fragment_layout fragment_layout;
    enum sgx535_task_status status;
    uint32_t i, j, instances, pixels, allocation, changed = 0, moved = 0;
    const bool no_input = r->interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    const bool clip = clip_space(r);
    const uint32_t seed_vertex_bytes = no_input ? 48u : 96u;
    if (r->uniform_word_count >= SGX535_FRAGMENT_UNIFORM_WORDS ||
        (!!r->uniform_word_count != !!r->uniforms) ||
        (r->uniform_word_count && !span(r->uniforms, (unsigned long)r->uniform_word_count * 4u)) ||
        (!no_input && (r->uniforms || r->uniform_word_count)) ||
        (no_input && io != SGX535_WINDOW_PRIMARY_COLOR) ||
        io >= sizeof(io_families) / sizeof(*io_families) || !request_version(r) ||
        r->profile != SGX535_WINDOW_MESH_PROFILE || r->core_id != SGX535_ENGINE121_CORE_ID ||
        r->revision != SGX535_ENGINE121_REVISION || !r->width || !r->height || r->width > 2048 ||
        r->height > 2048 || !source_window(r) || r->reserved[0] || r->reserved[1] || r->reserved[2])
        return SGX535_TASK_UNSUPPORTED;
    for (i = 0; i < 3; i++)
        if (!finite(r->window.viewport_scale_f32[i]) ||
            !finite(r->window.viewport_translate_f32[i]))
            return SGX535_TASK_UNSUPPORTED;
    memset(&w->result, 0, sizeof(w->result));
    if (sgx535_window_mesh_input_storage_plan(r, &p->geometry) != SGX535_TASK_OK)
        return SGX535_TASK_UNSUPPORTED;
    status = geometry_build(r, &p->geometry, geometry);
    if (status != SGX535_TASK_OK)
        return status;
    if (no_input) {
        struct sgx535_normalized_pa0_request literal = {
            .policy = SGX535_NORMALIZED_PA0_RESERVED_SA0_V1,
            .core_id = r->core_id,
            .revision = r->revision,
            .uniform_word_count = r->uniform_word_count,
        };
        memset(w->uniforms, 0, sizeof(w->uniforms));
        w->uniform_word_count = r->uniform_word_count;
        if (r->uniform_word_count)
            memcpy(w->uniforms, r->uniforms, (unsigned long)r->uniform_word_count * 4u);
        status = no_input_source(r);
        if (status != SGX535_TASK_OK)
            return status;
        status = sgx535_normalized_pa0_task_build(&literal, &w->pa0_task, &w->pa0_seed);
        if (status != SGX535_TASK_OK)
            return status;
        p->fragment = w->pa0_task.fragment;
        status = sgx535_normalized_no_input_mask_mesh_template(&w->pa0_seed.common.seed,
                                                               &w->seed.seed, &w->seed);
    } else
        status = sgx535_normalized_color0_mask_mesh_template(r->core_id, r->revision, &w->seed.seed,
                                                             &w->seed);
    if (status != SGX535_TASK_OK)
        return status;
    seed = &w->seed.seed;
    /* the PA0 task built the solid program */
    if (!no_input && !sgx535_window_program_build(io_families[io].program, &p->fragment))
        return SGX535_TASK_UNSUPPORTED;
    if (sgx535_window_mesh_fragment_layout(p->fragment.encoding.word_count, &fragment_layout) !=
        SGX535_TASK_OK)
        return SGX535_TASK_UNSUPPORTED;
    p->fragment_code_bytes = fragment_layout.code_bytes;
    p->fragment_temp_words = p->fragment.encoding.temp_register_count;
    allocation = (p->fragment_temp_words * 4u + 15u) & ~15u;
    p->dms_temp_allocation_bytes = allocation;
    p->event_use_offset_bytes = fragment_layout.event_offset_bytes;
    p->fragment_use_extent_bytes = fragment_layout.foreground_extent_bytes;
    if (p->fragment_use_extent_bytes > sizeof(p->fragment_use))
        return SGX535_TASK_UNSUPPORTED;
    instances = 0xc0u / allocation;
    if (instances > 4)
        instances = 4;
    if (!instances)
        instances = 1;
    pixels = 24;
    if (pixels + 3u > instances * 8u)
        pixels = instances * 8u - 3u;
    p->version = r->version;
    p->profile = r->profile;
    p->core_id = r->core_id;
    p->revision = r->revision;
    p->width = r->width;
    p->height = r->height;
    p->stride_bytes = (r->width * 4u + 127u) & ~127u;
    p->order = r->order;
    p->interpolation = r->interpolation;
    p->vertex_count = r->vertex_count;
    p->index_count = r->index_count;
    p->window = r->window;
    p->missing_mesh_contracts = SGX535_WINDOW_MESH_MISSING_ALL;
    if (sgx535_engine121_scene_build(r->width, r->height, &p->scene) != SGX535_ENGINE121_OK)
        return SGX535_TASK_UNSUPPORTED;
    memcpy(p->requirements, seed->requirements, sizeof(p->requirements));
    p->requirements[SGX535_TASK_VERTEX_DATA].minimum_bytes = p->geometry.allocation_bytes;
    p->requirements[SGX535_TASK_SCENE].minimum_bytes = page_bytes(p->scene.allocation_bytes);
    p->requirements[SGX535_TASK_TARGET].minimum_bytes = page_bytes(p->stride_bytes * r->height);
    if (p->requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes < p->fragment_use_extent_bytes)
        p->requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes =
            page_bytes(p->fragment_use_extent_bytes);
    surface = (struct sgx535_pbe_surface){
        r->width, r->height, p->stride_bytes, 0, 0, (uint64_t)p->stride_bytes * r->height};
    if (sgx535_pbe_state_project(&surface, &pbe))
        return SGX535_TASK_UNSUPPORTED;
    p->section_count = seed->section_count;
    p->relocation_count = seed->relocation_count;
    p->ta_stream_section = seed->ta_stream_section;
    p->event_pds_section = seed->event_pds_section;
    if (p->section_count != 16 || p->relocation_count != 40)
        return SGX535_TASK_UNSUPPORTED;
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_task_packet_section *s = &seed->sections[i];
        struct sgx535_window_mesh_section *d = &p->sections[i];
        uint8_t *dst;
        if (s->byte_offset > seed->byte_count || s->byte_count > seed->byte_count - s->byte_offset)
            return SGX535_TASK_UNSUPPORTED;
        *d = (struct sgx535_window_mesh_section){s->kind,       0,       s->resource_byte_offset,
                                                 s->byte_count, s->role, s->resource_byte_offset,
                                                 s->alignment};
        if (s->kind == SGX535_PACKET_VERTICES) {
            d->byte_count = p->geometry.vertex_bytes;
            continue;
        }
        if (s->kind == SGX535_PACKET_INDICES) {
            d->byte_offset = d->resource_byte_offset = p->geometry.index_offset_bytes;
            d->byte_count = p->geometry.index_bytes;
            continue;
        }
        if (s->role == SGX535_TASK_PDS)
            d->source = SGX535_WINDOW_MESH_PDS;
        else if (s->role == SGX535_TASK_USE_VERTEX)
            d->source = SGX535_WINDOW_MESH_VERTEX_USE;
        else if (s->role == SGX535_TASK_USE_FRAGMENT)
            d->source = SGX535_WINDOW_MESH_FRAGMENT_USE;
        else
            return SGX535_TASK_UNSUPPORTED;
        if (s->kind == SGX535_PACKET_FRAGMENT_USE)
            d->byte_count = p->fragment_code_bytes;
        if (s->kind == SGX535_PACKET_EVENT_USE)
            d->byte_offset = d->resource_byte_offset = p->event_use_offset_bytes;
        if (clip && !clip_placement(d))
            return SGX535_TASK_UNSUPPORTED;
        dst = section_bytes(p, d->source, d->byte_offset, d->byte_count);
        if (!dst)
            return SGX535_TASK_UNSUPPORTED;
        if (s->kind == SGX535_PACKET_FRAGMENT_USE) {
            for (j = 0; j < p->fragment.encoding.word_count; j++)
                st32(dst + j * 4u, p->fragment.encoding.words[j]);
        } else
            memcpy(dst, seed->bytes + s->byte_offset, s->byte_count);
        if (s->kind == SGX535_PACKET_FRAGMENT_PDS) {
            if (d->byte_count != (no_input ? 56u : 60u))
                return SGX535_TASK_UNSUPPORTED;
            st32(dst + 4, p->fragment_temp_words << 27);
            st32(dst + 32, (p->fragment_temp_words >> 5) | 0x20u);
            if (io != SGX535_WINDOW_PRIMARY_COLOR) {
                if (ld32(dst + 36) != 0x0fd0a00fu)
                    return SGX535_TASK_UNSUPPORTED;
                st32(dst + 36, 0x0fd0000fu);
            }
        } else if (s->kind == SGX535_PACKET_STATE_PDS &&
                   (clip || io != SGX535_WINDOW_PRIMARY_COLOR)) {
            struct sgx535_vertex_dma_plan dma;
            if (d->byte_count != 124 ||
                sgx535_vertex_dma_build(clip ? 16u : 11u, &dma) != SGX535_VERTEX_DMA_OK ||
                dma.transfer_count != 1)
                return SGX535_TASK_UNSUPPORTED;
            /* PSB387ff derives both DMA and state USE output count from the serialized DWORD
             * extent. Eleven words occupy 44 of the existing 48 primary bytes. */
            st32(dst + 68, dma.transfers[0].descriptor_word);
        } else if (clip && s->kind == SGX535_PACKET_STATE_USE) {
            /* The clip-space record's own sixteen-output program replaces the
             * window-space primary record's ten-output one at +16. */
            uint32_t emit[4];
            if (d->byte_count != 48 || ld32(dst + 20) != 0x28a19001u ||
                ld32(dst + 24) != 0xa0200500u ||
                !sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit))
                return SGX535_TASK_UNSUPPORTED;
            for (uint32_t k = 0; k < 4u; k++)
                st32(dst + 16 + k * 4u, emit[k]);
        } else if (s->kind == SGX535_PACKET_MTE_STATE) {
            if (d->byte_count != (clip ? SGX535_WINDOW_MESH_CLIP_MTE_BYTES : 92u))
                return SGX535_TASK_UNSUPPORTED;
            if (clip && !clip_mte(dst, seed->bytes + s->byte_offset, r, io))
                return SGX535_TASK_UNSUPPORTED;
            st32(dst + 12, no_input ? w->pa0_task.dms_word
                                    : 4u | (instances - 1u) << 16 | (pixels & 31u) << 25);
            if (!clip && io != SGX535_WINDOW_PRIMARY_COLOR) {
                if (ld32(dst) != 0x54c1u || ld32(dst + 48) != 0x54c5u)
                    return SGX535_TASK_UNSUPPORTED;
                st32(dst, 0xd4c1u);
                st32(dst + 28, 0x08001000u);
                st32(dst + 36, 7);
                st32(dst + 40, 0); /* TEXFLOAT follows TEXSIZE */
            }
        } else if (s->kind == SGX535_PACKET_TERMINATE_STATE) {
            if (d->byte_count != 8)
                return SGX535_TASK_UNSUPPORTED;
            /* Right (23:16) and bottom (7:0) are tile counts, ceil(size / 16), not the last tile's
             * index: the vendor PSB DRI stack writes these same counts with left and top 0, and the
             * extra column and row lie past TE_SCREEN. A
             * region frame ORs its first tile into left (31:24) and top (15:8)
             * (poulsback_frame_end). */
            st32(dst + 4, ((r->width + 15u) / 16u) << 16 | ((r->height + 15u) / 16u));
        } else if (s->kind == SGX535_PACKET_PBE_STATE) {
            if (d->byte_count != 16)
                return SGX535_TASK_UNSUPPORTED;
            for (j = 0; j < 4; j++)
                st32(dst + j * 4u, pbe.words[j]);
        } else if (s->kind == SGX535_PACKET_TA_STREAM) {
            if (d->byte_count != 68)
                return SGX535_TASK_UNSUPPORTED;
            st32(dst + 36, 0x81400000u | r->index_count);
            /* The foreground STATE's attribute allocation, in 16-byte units, holds the clip-space
             * record's sixteen DMA words. */
            if (clip) {
                if (ld32(dst + 32) != 0x0c02a203u)
                    return SGX535_TASK_UNSUPPORTED;
                st32(dst + 32, 0x0c02a200u | 16u * 4u / 16u);
            }
        }
    }
    memcpy(p->relocations, seed->relocations, sizeof(seed->relocations));
    for (i = 0; i < p->relocation_count; i++) {
        struct sgx535_task_packet_reloc *a = &p->relocations[i];
        uint32_t kind = p->sections[a->section].kind;
        if (a->role == SGX535_TASK_VERTEX_DATA) {
            if (kind == SGX535_PACKET_VERTEX_PDS && a->kind == SGX535_PACKET_DRI_OFFSET &&
                !a->section_byte_offset && !a->resource_byte_offset &&
                a->span_bytes == seed_vertex_bytes) {
                a->span_bytes = p->geometry.foreground_vertex_bytes;
                changed++;
            } else if (kind == SGX535_PACKET_VERTEX_PDS && a->kind == SGX535_PACKET_DRI_OFFSET &&
                       a->section_byte_offset == 64 &&
                       a->resource_byte_offset == seed_vertex_bytes && a->span_bytes == 64) {
                a->resource_byte_offset = p->geometry.mask_vertex_offset_bytes;
                changed++;
            } else if (kind == SGX535_PACKET_TA_STREAM && a->kind == SGX535_PACKET_DRI_OFFSET &&
                       a->section_byte_offset == 12 &&
                       a->resource_byte_offset == seed_vertex_bytes + 64u && a->span_bytes == 12) {
                a->resource_byte_offset = p->geometry.index_offset_bytes;
                changed++;
            } else if (kind == SGX535_PACKET_TA_STREAM && a->kind == SGX535_PACKET_DRI_OFFSET &&
                       a->section_byte_offset == 40 &&
                       a->resource_byte_offset == seed_vertex_bytes + 76u && a->span_bytes == 6) {
                a->resource_byte_offset = p->geometry.foreground_index_offset_bytes;
                a->span_bytes = p->geometry.foreground_index_bytes;
                changed++;
            } else
                return SGX535_TASK_UNSUPPORTED;
        } else if (!clip && io != SGX535_WINDOW_PRIMARY_COLOR && kind == SGX535_PACKET_STATE_PDS &&
                   a->role == SGX535_TASK_USE_VERTEX && a->section_byte_offset == 72) {
            if (a->resource_byte_offset != 48 || a->span_bytes != 16)
                return SGX535_TASK_UNSUPPORTED;
            a->resource_byte_offset = 32; /* the existing 11-output state USE */
        } else if (clip && a->role == SGX535_TASK_PDS &&
                   (kind == SGX535_PACKET_STATE_PDS || kind == SGX535_PACKET_EVENT_PDS)) {
            if (!clip_relocation(kind, a))
                return SGX535_TASK_UNSUPPORTED;
            moved++;
        } else if (a->role == SGX535_TASK_USE_FRAGMENT) {
            if (kind == SGX535_PACKET_FRAGMENT_PDS && !a->resource_byte_offset)
                a->span_bytes = p->fragment_code_bytes;
            else if (kind == SGX535_PACKET_EVENT_PDS && a->resource_byte_offset >= 32 &&
                     a->resource_byte_offset < 64 && a->span_bytes <= 64u - a->resource_byte_offset)
                a->resource_byte_offset = p->event_use_offset_bytes + a->resource_byte_offset - 32u;
            else
                return SGX535_TASK_UNSUPPORTED;
        } else if (a->role == SGX535_TASK_TARGET) {
            if (kind != SGX535_PACKET_PBE_STATE || a->section_byte_offset != 4 ||
                a->span_bytes != 2048)
                return SGX535_TASK_UNSUPPORTED;
            a->span_bytes = p->stride_bytes * r->height;
        }
    }
    return changed == 4 && moved == (clip ? 3u : 0u) &&
                   (!POULSBACK_SELFCHECK ||
                    sgx535_window_mesh_copied_inputs(r, geometry, &p->geometry))
               ? SGX535_TASK_OK
               : SGX535_TASK_UNSUPPORTED;
}
static enum sgx535_task_status regenerate_io(const struct sgx535_window_mesh_request *r,
                                             struct sgx535_window_mesh_workspace *w,
                                             uint8_t *scratch, enum sgx535_window_fragment_io io)
{
    struct sgx535_window_mesh_request *frozen = &w->foreground_request;
    enum sgx535_task_status status;
    *frozen = *r;
    status = construct(frozen, w, scratch, io);
    return status == SGX535_TASK_OK && POULSBACK_SELFCHECK &&
                   (!sgx535_window_mesh_same_request(r, frozen) ||
                    (frozen->uniform_word_count &&
                     memcmp(frozen->uniforms, w->uniforms,
                            (unsigned long)frozen->uniform_word_count * 4u)))
               ? SGX535_TASK_UNSUPPORTED
               : status;
}
static bool overlaps(uint64_t a, uint64_t a_bytes, uint64_t b, uint64_t b_bytes)
{
    return a < b + b_bytes && b < a + a_bytes;
}
static bool sections_clash(const struct sgx535_window_mesh_section *s,
                           const struct sgx535_window_mesh_section *t)
{
    return s->role == t->role &&
           overlaps(s->resource_byte_offset, s->byte_count, t->resource_byte_offset, t->byte_count);
}
static bool section_placed(const struct sgx535_window_mesh_section *s,
                           const struct sgx535_task_requirement *requirements)
{
    return s->role < SGX535_TASK_IMAGE_ROLES && s->alignment &&
           !(s->alignment & (s->alignment - 1u)) &&
           !(s->resource_byte_offset & (s->alignment - 1u)) &&
           s->resource_byte_offset <= requirements[s->role].minimum_bytes &&
           s->byte_count <= requirements[s->role].minimum_bytes - s->resource_byte_offset;
}
static bool reloc_placed(const struct sgx535_task_packet_reloc *r,
                         const struct sgx535_window_mesh_section *sections, uint32_t section_count,
                         const struct sgx535_task_requirement *requirements)
{
    const struct sgx535_window_mesh_section *s;
    if (r->section >= section_count || r->role >= SGX535_TASK_IMAGE_ROLES)
        return false;
    s = &sections[r->section];
    return r->alignment && !(r->alignment & (r->alignment - 1u)) &&
           r->section_byte_offset <= s->byte_count &&
           4u <= s->byte_count - r->section_byte_offset &&
           r->resource_byte_offset <= requirements[r->role].minimum_bytes &&
           r->span_bytes <= requirements[r->role].minimum_bytes - r->resource_byte_offset;
}
static bool section_in_owner(const struct sgx535_window_mesh_section *s,
                             const struct sgx535_task_launch_role *r)
{
    return s->resource_byte_offset <= r->allocation_bytes &&
           s->byte_count <= r->allocation_bytes - s->resource_byte_offset &&
           !((r->gpu_va_bytes + s->resource_byte_offset) & (s->alignment - 1u));
}
static bool background_clash(const struct sgx535_background_section *b,
                             const struct sgx535_window_mesh_section *s)
{
    uint32_t role = b->role == SGX535_BACKGROUND_USE ? SGX535_TASK_USE_FRAGMENT : SGX535_TASK_PDS;
    return b->role != SGX535_BACKGROUND_RASTGEOM && role == s->role &&
           overlaps(s->resource_byte_offset, s->byte_count, b->resource_offset, b->byte_count);
}
static int binding_valid(const struct sgx535_window_mesh_task *p,
                         const struct sgx535_window_mesh_binding *b)
{
    uint32_t i, j;
    if (!b->epoch || b->reserved[0] || b->reserved[1] || b->bank_index[0] < 3 ||
        b->bank_index[0] > 15 || b->bank_index[1] < 3 || b->bank_index[1] > 15 ||
        b->bank_index[0] == b->bank_index[1])
        return 0;
    for (i = 0; i < SGX535_TASK_IMAGE_ROLES; i++) {
        const struct sgx535_task_launch_role *r = &b->roles[i];
        const struct sgx535_task_requirement *q = &p->requirements[i];
        if (!r->storage_id || r->reserved || r->access != q->access ||
            !sgx535_task_role_placed(i, r->gpu_va_bytes, r->allocation_bytes) ||
            r->allocation_bytes < q->minimum_bytes || (r->gpu_va_bytes & (q->alignment - 1u)) ||
            (r->allocation_bytes & 4095u))
            return 0;
        for (j = 0; j < i; j++)
            if (r->storage_id == b->roles[j].storage_id ||
                overlaps(r->gpu_va_bytes, r->allocation_bytes, b->roles[j].gpu_va_bytes,
                         b->roles[j].allocation_bytes))
                return 0;
    }
    return 1;
}
static enum sgx535_launch_prefix_convention
launch_convention(const struct sgx535_window_mesh_task *p)
{
    return p->version == SGX535_WINDOW_MESH_CLIP_VERSION ? SGX535_LAUNCH_PREFIX_WIN7_GL_CLIP
                                                         : SGX535_LAUNCH_PREFIX_WIN7_GL_WINDOW;
}
static enum sgx535_task_status bind_image(const struct sgx535_window_mesh_task *p,
                                          const struct sgx535_window_mesh_binding *b,
                                          struct sgx535_window_mesh_bound *out)
{
    uint32_t i, j;
    if (!binding_valid(p, b))
        return SGX535_TASK_INVALID;
    memset(out, 0, sizeof(*out));
    out->image = *p;
    out->binding = *b;
    sgx535_launch_prefix_write(&out->stages[0], 0xab8, 0x20000000u, 0);
    for (i = 0; i < 2; i++) {
        const struct sgx535_task_launch_role *r = &b->roles[SGX535_TASK_USE_VERTEX + i];
        struct sgx535_use_code_bank_input code = {(uint32_t)r->gpu_va_bytes,
                                                  (uint32_t)r->allocation_bytes,
                                                  (uint32_t)r->gpu_va_bytes, b->bank_index[i], i};
        struct sgx535_use_code_bank_projection bank;
        if (sgx535_use_code_bank_project(&code, &bank) != SGX535_USE_CODE_BANK_OK)
            return SGX535_TASK_INVALID;
        out->bank_base[i] = bank.bank_base_va_bytes;
        sgx535_launch_prefix_write(&out->stages[0], bank.register_offset_bytes, bank.register_word,
                                   0);
    }
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &p->sections[i];
        const struct sgx535_task_launch_role *r = &b->roles[s->role];
        if (!section_in_owner(s, r))
            return SGX535_TASK_INVALID;
        for (j = 0; j < i; j++)
            if (sections_clash(s, &p->sections[j]))
                return SGX535_TASK_INVALID;
    }
    for (i = 0; i < p->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &p->relocations[i];
        const struct sgx535_window_mesh_section *s = &p->sections[r->section];
        const struct sgx535_task_launch_role *owner = &b->roles[r->role];
        uint64_t va = owner->gpu_va_bytes + r->resource_byte_offset;
        uint32_t value;
        uint8_t *dst;
        if (r->resource_byte_offset > owner->allocation_bytes ||
            r->span_bytes > owner->allocation_bytes - r->resource_byte_offset ||
            (va & (r->alignment - 1u)) || r->section_byte_offset > s->byte_count ||
            4u > s->byte_count - r->section_byte_offset)
            return SGX535_TASK_INVALID;
        dst = section_bytes(&out->image, s->source, s->byte_offset + r->section_byte_offset, 4);
        if (!dst || !sgx535_reloc_value(r, owner->gpu_va_bytes, owner->allocation_bytes, va,
                                        b->bank_index, &value))
            return SGX535_TASK_INVALID;
        st32(dst, (ld32(dst) & ~r->mask) | (value & r->mask));
        out->resolved_relocations++;
    }
    out->ta_stream_va_bytes = (uint32_t)b->roles[SGX535_TASK_PDS].gpu_va_bytes +
                              p->sections[p->ta_stream_section].resource_byte_offset;
    out->event_pds_va_bytes = (uint32_t)b->roles[SGX535_TASK_PDS].gpu_va_bytes +
                              p->sections[p->event_pds_section].resource_byte_offset;
    if (!sgx535_launch_prefix_build_convention(
            &out->stages[1], &out->stages[2], out->ta_stream_va_bytes, out->event_pds_va_bytes, 1,
            SGX535_PAIR_BACKGROUND_SOURCE_DEFAULT, 0, launch_convention(p)))
        return SGX535_TASK_UNSUPPORTED;
    return SGX535_TASK_OK;
}
static struct sgx535_background_request
background_request(const struct sgx535_window_mesh_background_request *r)
{
    struct sgx535_background_request b = {0};
    b.version = SGX535_BACKGROUND_WINDOW_MESH_VERSION;
    b.core_id = r->foreground.core_id;
    b.revision = r->foreground.revision;
    b.width = r->foreground.width;
    b.height = r->foreground.height;
    b.packed_argb = r->packed_background_argb;
    return b;
}
static enum sgx535_task_status
background_construct_io(const struct sgx535_window_mesh_background_request *r,
                        struct sgx535_window_mesh_workspace *w, uint8_t *scratch,
                        enum sgx535_window_fragment_io io)
{
    struct sgx535_window_mesh_background_request *frozen = &w->background_request;
    struct sgx535_background_request b;
    struct sgx535_window_mesh_fragment_layout layout;
    enum sgx535_task_status status;
    *frozen = *r;
    b = background_request(frozen);
    if (r->version != SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION || r->reserved[0] ||
        r->reserved[1])
        return SGX535_TASK_UNSUPPORTED;
    status = regenerate_io(&frozen->foreground, w, scratch, io);
    if (status != SGX535_TASK_OK)
        return status;
    status = sgx535_window_mesh_fragment_layout(w->result.foreground.fragment.encoding.word_count,
                                                &layout);
    if (status != SGX535_TASK_OK)
        return status;
    if (frozen->foreground.interpolation == SGX535_WINDOW_MESH_NO_INPUT &&
        w->pa0_task.physical_sa_words &&
        w->result.foreground.fragment_use_extent_bytes + 8u > layout.background_offset_bytes) {
        layout.background_offset_bytes =
            (w->result.foreground.fragment_use_extent_bytes + 8u + 31u) & ~31u;
        layout.clear_offset_bytes = layout.background_offset_bytes + 32u;
    }
    status = sgx535_background_window_mesh_layout_seed(&b, layout.background_offset_bytes,
                                                       &w->result.background);
    if (status != SGX535_TASK_OK)
        return status;
    if (frozen->foreground.interpolation == SGX535_WINDOW_MESH_NO_INPUT &&
        window_secondary_compose(w) != SGX535_TASK_OK)
        return SGX535_TASK_UNSUPPORTED;
    if (w->result.foreground.requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes <
        layout.clear_offset_bytes + 8u)
        w->result.foreground.requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes =
            page_bytes(layout.clear_offset_bytes + 8u);
    w->result.version = frozen->version;
    return !POULSBACK_SELFCHECK || sgx535_window_mesh_same_background(r, frozen)
               ? status
               : SGX535_TASK_UNSUPPORTED;
}
static int background_bind_arguments(
    struct cpu_spans *l, const struct sgx535_window_mesh_background_request *r,
    const struct sgx535_window_mesh_background_image *p, const uint8_t *geometry, uint32_t bytes,
    const struct sgx535_window_mesh_binding *b, const struct sgx535_background_binding *bg,
    const struct sgx535_window_mesh_background_bound *out, struct sgx535_window_mesh_workspace *w,
    uint8_t *scratch, uint32_t cap)
{
    spans_add(l, p, sizeof(*p));
    spans_add(l, b, sizeof(*b));
    spans_add(l, bg, sizeof(*bg));
    return sgx535_window_mesh_arguments(l, r, sizeof(*r), &r->foreground, out, sizeof(*out),
                                        geometry, bytes, w, sizeof(*w), scratch, cap);
}
static enum sgx535_task_status background_bind_construct(
    const struct sgx535_window_mesh_background_request *r,
    const struct sgx535_window_mesh_background_image *p, const uint8_t *geometry, uint32_t bytes,
    const struct sgx535_window_mesh_binding *binding,
    const struct sgx535_background_binding *background, struct sgx535_window_mesh_workspace *w,
    uint8_t *scratch, enum sgx535_window_fragment_io io)
{
    struct sgx535_window_mesh_binding *b = &w->bind_binding;
    struct sgx535_background_binding *bg = &w->bind_background;
    struct sgx535_background_request *request = &w->bind_request;
    enum sgx535_task_status status;
    uint32_t i, j;
    *b = *binding;
    *bg = *background;
    *request = background_request(r);
    status = background_construct_io(r, w, scratch, io);
    if (status != SGX535_TASK_OK)
        return status;
    if (POULSBACK_SELFCHECK &&
        (bytes != w->result.foreground.geometry.bytes || memcmp(p, &w->result, sizeof(*p)) ||
         memcmp(geometry, scratch, bytes)))
        return SGX535_TASK_INVALID;
    status = bind_image(&w->result.foreground, b, &w->bound.foreground);
    if (status != SGX535_TASK_OK)
        return status;
    if (bg->epoch != b->epoch ||
        bg->parameter_storage_id != b->roles[SGX535_TASK_DPM_PARAMETERS].storage_id ||
        bg->parameter_va != b->roles[SGX535_TASK_DPM_PARAMETERS].gpu_va_bytes ||
        bg->parameter_bytes != b->roles[SGX535_TASK_DPM_PARAMETERS].allocation_bytes ||
        bg->fragment_bank_index != b->bank_index[1])
        return SGX535_TASK_INVALID;
    for (i = 0; i < 2; i++) {
        uint32_t role = i ? SGX535_TASK_PDS : SGX535_TASK_USE_FRAGMENT;
        if (bg->resources[i].storage_id != b->roles[role].storage_id ||
            bg->resources[i].gpu_va_bytes != b->roles[role].gpu_va_bytes ||
            bg->resources[i].allocation_bytes != b->roles[role].allocation_bytes ||
            bg->resources[i].access != b->roles[role].access)
            return SGX535_TASK_INVALID;
    }
    for (i = 0; i < 8; i++)
        if (bg->resources[2].storage_id == b->roles[i].storage_id ||
            overlaps(bg->resources[2].gpu_va_bytes, bg->resources[2].allocation_bytes,
                     b->roles[i].gpu_va_bytes, b->roles[i].allocation_bytes))
            return SGX535_TASK_INVALID;
    for (i = 0; i < w->result.background.section_count; i++)
        for (j = 0; j < w->result.foreground.section_count; j++)
            if (background_clash(&w->result.background.sections[i],
                                 &w->result.foreground.sections[j]))
                return SGX535_TASK_INVALID;
    status = sgx535_background_window_mesh_bind_layout_seed(
        request, &w->result.background, bg, w->result.background.sections[0].resource_offset,
        &w->bound.background);
    if (status != SGX535_TASK_OK)
        return status;
    memset(&w->bound.foreground.stages[1], 0, sizeof(w->bound.foreground.stages[1]));
    memset(&w->bound.foreground.stages[2], 0, sizeof(w->bound.foreground.stages[2]));
    if (!sgx535_launch_prefix_build_convention(
            &w->bound.foreground.stages[1], &w->bound.foreground.stages[2],
            w->bound.foreground.ta_stream_va_bytes, w->bound.foreground.event_pds_va_bytes, 1,
            SGX535_PAIR_BACKGROUND_SOURCE_DEFAULT, &w->bound.background,
            launch_convention(&w->result.foreground)))
        return SGX535_TASK_UNSUPPORTED;
    return POULSBACK_SELFCHECK &&
                   (memcmp(binding, b, sizeof(*b)) || memcmp(background, bg, sizeof(*bg)))
               ? SGX535_TASK_INVALID
               : status;
}
/* The request and the sample facts, copied once; the construction reads the copies. */
struct single_sample_copy {
    struct sgx535_window_mesh_background_request request;
    struct sgx535_single_sample_source facts;
};
static bool single_sample_copy(struct single_sample_copy *c,
                               const struct sgx535_window_mesh_background_request *r,
                               const struct sgx535_single_sample_source *samples)
{
    struct sgx535_single_sample_lowering receipt;
    c->request = *r;
    c->facts = *samples;
    return sgx535_single_sample_project(&c->facts, &c->request.foreground.window, &receipt);
}
static bool single_sample_unchanged(const struct single_sample_copy *c,
                                    const struct sgx535_window_mesh_background_request *r,
                                    const struct sgx535_single_sample_source *samples)
{
    return sgx535_window_mesh_same_background(r, &c->request) &&
           !memcmp(samples, &c->facts, sizeof(c->facts));
}
static enum sgx535_task_status sgx535_window_mesh_single_sample_background_build(
    const struct sgx535_window_mesh_background_request *r,
    const struct sgx535_single_sample_source *samples, enum sgx535_window_fragment_io io,
    struct sgx535_window_mesh_background_image *out, uint8_t *geometry, uint32_t bytes,
    struct sgx535_window_mesh_workspace *w, uint8_t *scratch, uint32_t cap)
{
    struct single_sample_copy c;
    struct cpu_spans l = {0};
    enum sgx535_task_status status;
    spans_add(&l, samples, sizeof(*samples));
    if (!sgx535_window_mesh_arguments(&l, r, sizeof(*r), &r->foreground, out, sizeof(*out),
                                      geometry, bytes, w, sizeof(*w), scratch, cap))
        return SGX535_TASK_INVALID;
    if (!single_sample_copy(&c, r, samples))
        return SGX535_TASK_UNSUPPORTED;
    status = background_construct_io(&c.request, w, scratch, io);
    if (status == SGX535_TASK_OK && POULSBACK_SELFCHECK && !single_sample_unchanged(&c, r, samples))
        return SGX535_TASK_UNSUPPORTED;
    if (status == SGX535_TASK_OK)
        publish(out, &w->result, sizeof(*out), geometry, scratch,
                w->result.foreground.geometry.bytes);
    return status;
}
static enum sgx535_task_status sgx535_window_mesh_single_sample_background_bind(
    const struct sgx535_window_mesh_background_request *r,
    const struct sgx535_single_sample_source *samples, enum sgx535_window_fragment_io io,
    const struct sgx535_window_mesh_background_image *p, const uint8_t *geometry, uint32_t bytes,
    const struct sgx535_window_mesh_binding *binding,
    const struct sgx535_background_binding *background,
    struct sgx535_window_mesh_background_bound *out, struct sgx535_window_mesh_workspace *w,
    uint8_t *scratch, uint32_t cap)
{
    struct single_sample_copy c;
    struct cpu_spans l = {0};
    enum sgx535_task_status status;
    spans_add(&l, samples, sizeof(*samples));
    if (!background_bind_arguments(&l, r, p, geometry, bytes, binding, background, out, w, scratch,
                                   cap))
        return SGX535_TASK_INVALID;
    if (!single_sample_copy(&c, r, samples))
        return SGX535_TASK_UNSUPPORTED;
    status = background_bind_construct(&c.request, p, geometry, bytes, binding, background, w,
                                       scratch, io);
    if (status == SGX535_TASK_OK && POULSBACK_SELFCHECK && !single_sample_unchanged(&c, r, samples))
        return SGX535_TASK_UNSUPPORTED;
    if (status == SGX535_TASK_OK)
        *out = w->bound;
    return status;
}

/* ISP_BGOBJ as EMGD renders (the ISP background object word): stencil 0 in 7:0, MASK (8), the ISP's
 * draw mask set over the target at each render's start, for the scissor's viewport objects to edit,
 * and ENABLEBGTAG (9). It does not write the stencil
 * (docs/hardware/3d.md#pixel-pds-and-isp-words). */
#define BGOBJ_DRAW_MASK 0x300u

enum section_id {
    V,
    I,
    VU,
    FU,
    SU,
    EU,
    VP,
    FP,
    SECOND,
    STATE,
    TERM,
    EVENT,
    MTE,
    TERM_STATE,
    PBE,
    TA,
    CLEAR_USE,
    CLEAR_FP,
    CLEAR_STATE,
    CLEAR_MTE,
    STATIC_SECOND
};
enum placement {
    CLEAR_FP_OFFSET = 896,
    CLEAR_STATE_OFFSET = 960,
    CLEAR_MTE_OFFSET = 1024,
    TA_OFFSET = 1088
};
struct depth_policy {
    uint32_t version, compare, write_enable, content, clear_prefix;
    const struct sgx535_single_sample_source *single_sample;
    enum sgx535_window_fragment_io io;
};
static const struct depth_policy gl_depth = {SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION,
                                             SGX535_DEPTH_LESS,
                                             1,
                                             SGX535_DEPTH_FRESH,
                                             1,
                                             0,
                                             SGX535_WINDOW_PRIMARY_COLOR};
static int arguments(struct cpu_spans *l, const void *root, unsigned long root_bytes,
                     const struct sgx535_depth_window_mesh_request *r, const void *out,
                     unsigned long out_bytes, const uint8_t *geometry, uint32_t capacity,
                     struct sgx535_depth_window_mesh_workspace *w, uint8_t *scratch,
                     uint32_t scratch_capacity)
{
    return sgx535_window_mesh_arguments(l, root, root_bytes, &r->scene.foreground, out, out_bytes,
                                        geometry, capacity, w, sizeof(*w), scratch,
                                        scratch_capacity);
}
static int same_request(const struct sgx535_depth_window_mesh_request *a,
                        const struct sgx535_depth_window_mesh_request *b)
{
    return !memcmp(a, b, offsetof(struct sgx535_depth_window_mesh_request, scene)) &&
           sgx535_window_mesh_same_background(&a->scene, &b->scene);
}
static uint8_t *payload(struct sgx535_depth_window_mesh_task *p, uint32_t source, uint32_t offset,
                        uint32_t bytes)
{
    struct sgx535_payload_row rows[5] = {
        {SGX535_DEPTH_WINDOW_MESH_PDS, p->pds, sizeof(p->pds)},
        {SGX535_DEPTH_WINDOW_MESH_CLEAR_USE, p->clear_use, sizeof(p->clear_use)}};
    use_rows(&p->seed.foreground, SGX535_DEPTH_WINDOW_MESH_SECONDARY_UPLOAD, rows + 2);
    return sgx535_payload_find(rows, 5, source, offset, bytes);
}
static int add(struct sgx535_depth_window_mesh_task *p, uint32_t id, uint32_t kind, uint32_t source,
               uint32_t offset, uint32_t bytes, uint32_t role, uint32_t target, uint32_t alignment,
               const uint8_t *data)
{
    uint8_t *dst = payload(p, source, offset, bytes);
    if (!dst || id >= SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u)
        return 0;
    p->sections[id] =
        (struct sgx535_window_mesh_section){kind, source, offset, bytes, role, target, alignment};
    memcpy(dst, data, bytes);
    return 1;
}
static int extents(struct sgx535_depth_window_mesh_task *p)
{
    const struct sgx535_window_mesh_task *seed = &p->seed.foreground;
    uint32_t i, j;
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &p->sections[i];
        if (!section_placed(s, seed->requirements))
            return 0;
        if (s->source == SGX535_DEPTH_WINDOW_MESH_GEOMETRY) {
            if (s->byte_offset > seed->geometry.bytes ||
                s->byte_count > seed->geometry.bytes - s->byte_offset)
                return 0;
        } else if (!payload(p, s->source, s->byte_offset, s->byte_count))
            return 0;
        for (j = 0; j < i; j++)
            if (sections_clash(s, &p->sections[j]))
                return 0;
        for (j = 0; j < p->seed.background.section_count; j++)
            if (background_clash(&p->seed.background.sections[j], s))
                return 0;
    }
    for (i = 0; i < p->relocation_count; i++) {
        if (!reloc_placed(&p->relocations[i], p->sections, p->section_count, seed->requirements))
            return 0;
    }
    return 1;
}
static enum sgx535_task_status depth_construct(const struct sgx535_depth_window_mesh_request *r,
                                               const struct depth_policy *policy,
                                               struct sgx535_depth_window_mesh_workspace *w)
{
    struct sgx535_depth_window_mesh_task *p = &w->image;
    const struct sgx535_packet_relocs rl = {p->relocations, &p->relocation_count};
    const struct sgx535_window_mesh_request *m = &r->scene.foreground;
    struct sgx535_depth_request d = {SGX535_DEPTH_VERSION, 0, 0,  0, SGX535_DEPTH_FRESH, 1,
                                     SGX535_DEPTH_LESS,    1, {0}};
    struct sgx535_window_mesh_fragment_layout layout;
    const bool clip = m->version == SGX535_WINDOW_MESH_CLIP_VERSION;
    const bool generic = policy->io == SGX535_WINDOW_GENERIC0_F32;
    uint32_t i, extra;
    if (r->version != SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION || r->reserved ||
        r->no_depth > 1 ||
        (r->no_depth && (policy->compare != SGX535_DEPTH_ALWAYS || policy->write_enable)) ||
        r->format != SGX535_DEPTH_D24S8)
        return SGX535_TASK_UNSUPPORTED;
    d.width = m->width;
    d.height = m->height;
    d.format = r->format;
    d.compare = policy->compare;
    d.write_enable = policy->write_enable;
    d.content = policy->content;
    if (policy->clear_prefix) {
        if (sgx535_depth_clear_build(&d, &w->clear, &w->clear_work) != SGX535_DEPTH_OK)
            return SGX535_TASK_UNSUPPORTED;
        p->depth = w->clear.depth;
    } else {
        if ((!policy->single_sample && (m->width != 64 || m->height != 64)) ||
            sgx535_depth_prepare(&d, &p->depth) != SGX535_DEPTH_OK)
            return SGX535_TASK_UNSUPPORTED;
    }
    extra = p->seed.foreground.secondary.physical_sa_words
                ? p->seed.foreground.relocation_count - 40u
                : 0u;
    if (p->seed.foreground.section_count != 16 ||
        p->seed.foreground.relocation_count != 40u + extra || extra > 5u ||
        p->seed.foreground.sections[MTE].resource_byte_offset != 576 ||
        p->seed.foreground.sections[MTE].byte_count !=
            (clip ? SGX535_WINDOW_MESH_CLIP_MTE_BYTES : 92u) ||
        p->seed.foreground.sections[TA].byte_count != 68 ||
        sgx535_window_mesh_fragment_layout(p->seed.foreground.fragment.encoding.word_count,
                                           &layout) != SGX535_TASK_OK ||
        (!extra &&
         p->seed.background.sections[0].resource_offset != layout.background_offset_bytes))
        return SGX535_TASK_UNSUPPORTED;
    if (extra) {
        layout.background_offset_bytes = p->seed.background.sections[0].resource_offset;
        layout.clear_offset_bytes = layout.background_offset_bytes + 32u;
    }
    if (policy->clear_prefix &&
        p->seed.foreground.requirements[SGX535_TASK_USE_FRAGMENT].minimum_bytes <
            layout.clear_offset_bytes + 8u)
        return SGX535_TASK_UNSUPPORTED;
    p->version = policy->version;
    if (extra && !policy->clear_prefix)
        return SGX535_TASK_UNSUPPORTED;
    p->section_count = policy->clear_prefix ? SGX535_DEPTH_WINDOW_MESH_SECTIONS + !!extra : 16;
    p->relocation_count = 40u + extra;
    p->ta_stream_section = TA;
    p->event_pds_section = EVENT;
    for (i = 0; i < 16; i++) {
        const struct sgx535_window_mesh_section *s = &p->seed.foreground.sections[i];
        p->sections[i] = *s;
        if (s->source == SGX535_WINDOW_MESH_SECONDARY_UPLOAD) {
            p->sections[STATIC_SECOND] = *s;
            p->sections[STATIC_SECOND].source = SGX535_DEPTH_WINDOW_MESH_SECONDARY_UPLOAD;
            p->sections[STATIC_SECOND].resource_byte_offset =
                (SGX535_DEPTH_WINDOW_MESH_PDS_BYTES + 31u) & ~31u;
            p->sections[i] = (struct sgx535_window_mesh_section){SGX535_PACKET_SECONDARY_PDS,
                                                                 SGX535_DEPTH_WINDOW_MESH_PDS,
                                                                 192,
                                                                 4,
                                                                 SGX535_TASK_PDS,
                                                                 192,
                                                                 32};
            /* The seed's empty DM1 program (HALT), not a zero word. */
            memcpy(p->pds + 192, p->seed.foreground.pds + 192, 4);
        }
        if (s->source == SGX535_WINDOW_MESH_PDS && i != TA) {
            if (!payload(p, s->source, s->byte_offset, s->byte_count))
                return SGX535_TASK_UNSUPPORTED;
            memcpy(p->pds + s->byte_offset, p->seed.foreground.pds + s->byte_offset, s->byte_count);
        }
    }
    if (ld32(p->pds + 576) != (clip      ? generic ? SGX535_WINDOW_MESH_CLIP_F32_MTE_HEADER
                                                   : SGX535_WINDOW_MESH_CLIP_MTE_HEADER
                               : generic ? 0xd4c1u
                                         : 0x54c1u) ||
        ld32(p->pds + 580) != 0x01d00000 ||
        ld32(p->pds + 576 + (clip ? SGX535_WINDOW_MESH_CLIP_MASK_MTE : 48u)) != 0x54c5)
        return SGX535_TASK_UNSUPPORTED;
    st32(p->pds + 580, (ld32(p->pds + 580) & ~p->depth.isp_clear_mask) | p->depth.isp_set_bits);
    if (!policy->clear_prefix) {
        const struct sgx535_window_mesh_section *ta = &p->seed.foreground.sections[TA];
        if (ta->byte_count != 68)
            return SGX535_TASK_UNSUPPORTED;
        p->sections[TA] = (struct sgx535_window_mesh_section){SGX535_PACKET_TA_STREAM,
                                                              SGX535_DEPTH_WINDOW_MESH_PDS,
                                                              TA_OFFSET,
                                                              68,
                                                              SGX535_TASK_PDS,
                                                              TA_OFFSET,
                                                              16};
        memcpy(p->pds + TA_OFFSET, p->seed.foreground.pds + ta->byte_offset, 68);
        memcpy(p->relocations, p->seed.foreground.relocations,
               sizeof(p->seed.foreground.relocations));
        return extents(p) ? SGX535_TASK_OK : SGX535_TASK_UNSUPPORTED;
    }
    /* The clear's PDS payloads, each at its own offset of the PDS resource, copied from the clear
     * task's section SECTION. */
    static const struct {
        uint32_t id, kind, offset, bytes, alignment, section;
    } clear_pds[] = {{CLEAR_FP, SGX535_PACKET_FRAGMENT_PDS, CLEAR_FP_OFFSET, 56, 32, 5},
                     {CLEAR_STATE, SGX535_PACKET_STATE_PDS, CLEAR_STATE_OFFSET, 60, 32, 7},
                     {CLEAR_MTE, SGX535_PACKET_MTE_STATE, CLEAR_MTE_OFFSET, 44, 16, 8}};
    if (!add(p, CLEAR_USE, SGX535_PACKET_FRAGMENT_USE, SGX535_DEPTH_WINDOW_MESH_CLEAR_USE, 0, 8,
             SGX535_TASK_USE_FRAGMENT, layout.clear_offset_bytes, 32,
             w->clear.bytes + w->clear.sections[3].byte_offset))
        return SGX535_TASK_UNSUPPORTED;
    for (unsigned k = 0; k < sizeof(clear_pds) / sizeof(*clear_pds); k++)
        if (!add(p, clear_pds[k].id, clear_pds[k].kind, SGX535_DEPTH_WINDOW_MESH_PDS,
                 clear_pds[k].offset, clear_pds[k].bytes, SGX535_TASK_PDS, clear_pds[k].offset,
                 clear_pds[k].alignment,
                 w->clear.bytes + w->clear.sections[clear_pds[k].section].byte_offset))
            return SGX535_TASK_UNSUPPORTED;
    p->sections[TA] = (struct sgx535_window_mesh_section){SGX535_PACKET_TA_STREAM,
                                                          SGX535_DEPTH_WINDOW_MESH_PDS,
                                                          TA_OFFSET,
                                                          96,
                                                          SGX535_TASK_PDS,
                                                          TA_OFFSET,
                                                          16};
    {
        const uint8_t *old = p->seed.foreground.pds + p->seed.foreground.sections[TA].byte_offset;
        uint8_t *dst = p->pds + TA_OFFSET;
        memcpy(dst, old, 28);
        memcpy(dst + 28, w->clear.bytes + w->clear.sections[9].byte_offset, 28);
        memcpy(dst + 56, old + 28, 40);
    }
    memcpy(p->relocations, p->seed.foreground.relocations, sizeof(p->seed.foreground.relocations));
    for (i = 0; i < p->relocation_count; i++) {
        struct sgx535_task_packet_reloc *a = &p->relocations[i];
        if (extra && a->role == SGX535_TASK_PDS &&
            a->resource_byte_offset >= p->seed.foreground.sections[SECOND].resource_byte_offset &&
            a->resource_byte_offset - p->seed.foreground.sections[SECOND].resource_byte_offset <
                p->seed.foreground.sections[SECOND].byte_count)
            a->resource_byte_offset = p->sections[STATIC_SECOND].resource_byte_offset +
                                      a->resource_byte_offset -
                                      p->seed.foreground.sections[SECOND].resource_byte_offset;
        if (extra && a->section == SECOND)
            a->section = STATIC_SECOND;
        if (a->section == TA && a->section_byte_offset >= 28)
            a->section_byte_offset += 28;
    }
    sgx535_packet_use_link(rl, CLEAR_FP, 0, SGX535_TASK_USE_FRAGMENT, layout.clear_offset_bytes, 8);
    sgx535_packet_word_address(rl, CLEAR_STATE, 0, SGX535_TASK_PDS, CLEAR_MTE_OFFSET, 44, 16);
    /* The mask's 11-output state USE, with the clear's own MTE record. */
    for (i = 0; i < 3; i++) {
        struct sgx535_task_packet_reloc a = p->seed.foreground.relocations[12u + i];
        if (a.section != STATE || a.section_byte_offset != 8 || a.role != SGX535_TASK_USE_VERTEX ||
            a.resource_byte_offset != 32 || a.span_bytes != 16)
            return SGX535_TASK_UNSUPPORTED;
        a.section = CLEAR_STATE;
        p->relocations[p->relocation_count++] = a;
    }
    sgx535_packet_pds_address(rl, CLEAR_MTE, 12, 192, 4, 0xffffffu);
    sgx535_packet_pds_address(rl, CLEAR_MTE, 20, CLEAR_FP_OFFSET, 56, 0xffffffu);
    sgx535_packet_pds_address(rl, TA, 28, CLEAR_STATE_OFFSET, 60, 0xfffffffu);
    sgx535_packet_word_address(rl, TA, 40, SGX535_TASK_VERTEX_DATA,
                               p->seed.foreground.geometry.index_offset_bytes, 12, 2);
    sgx535_packet_pds_address(rl, TA, 48, 64, 64, 0xfffffffu);
    return p->relocation_count == SGX535_DEPTH_WINDOW_MESH_RELOCS + extra && extents(p)
               ? SGX535_TASK_OK
               : SGX535_TASK_UNSUPPORTED;
}

/* The build needs two disjoint geometry buffers: SCRATCH is split into halves of the exact size. */
static enum sgx535_task_status depth_regenerate(const struct sgx535_depth_window_mesh_request *r,
                                                const struct depth_policy *policy,
                                                struct sgx535_depth_window_mesh_workspace *w,
                                                uint8_t *scratch, uint32_t capacity)
{
    struct sgx535_depth_window_mesh_request *frozen = &w->regenerate_request;
    struct sgx535_window_mesh_storage p;
    enum sgx535_task_status status;
    *frozen = *r;
    if (sgx535_window_mesh_input_storage_plan(&r->scene.foreground, &p) != SGX535_TASK_OK ||
        p.bytes > capacity / 2u)
        return SGX535_TASK_INVALID;
    memset(&w->image, 0, sizeof(w->image));
    status = sgx535_window_mesh_single_sample_background_build(
        &frozen->scene, policy->single_sample, policy->io, &w->image.seed, scratch, p.bytes,
        &w->mesh, scratch + p.bytes, p.bytes);
    if (status != SGX535_TASK_OK)
        return status;
    status = depth_construct(frozen, policy, w);
    if (POULSBACK_SELFCHECK && status == SGX535_TASK_OK &&
        (!same_request(r, frozen) ||
         !sgx535_window_mesh_copied_inputs(&r->scene.foreground, scratch,
                                           &w->image.seed.foreground.geometry)))
        return SGX535_TASK_UNSUPPORTED;
    return status;
}
static int owner_graph(const struct sgx535_depth_window_mesh_task *p,
                       const struct sgx535_depth_window_mesh_binding *b)
{
    const struct sgx535_depth_window_mesh_owner *d = &b->depth;
    uint64_t bytes = (p->depth.allocation_bytes + 4095u) & ~UINT64_C(4095);
    uint32_t i;
    if (!d->storage_id || d->reserved ||
        !sgx535_task_extent_in(SGX535_TASK_FULL_ADDRESS_FIRST, UINT64_C(0x100000000),
                               d->gpu_va_bytes, d->allocation_bytes) ||
        (d->gpu_va_bytes & 4095u) || d->allocation_bytes < bytes || (d->allocation_bytes & 4095u) ||
        !bytes || bytes > 0x10000000u || d->access != 3 ||
        /* ZLS takes the top four address bits once, the rest per base. */
        d->gpu_va_bytes >> 28 != (d->gpu_va_bytes + d->allocation_bytes - 1u) >> 28)
        return 0;
    for (i = 0; i < 9; i++) {
        uint64_t id, va, size;
        if (i < 8) {
            id = b->scene.roles[i].storage_id;
            va = b->scene.roles[i].gpu_va_bytes;
            size = b->scene.roles[i].allocation_bytes;
        } else {
            id = b->background.resources[2].storage_id;
            va = b->background.resources[2].gpu_va_bytes;
            size = b->background.resources[2].allocation_bytes;
        }
        if (id == d->storage_id || overlaps(va, size, d->gpu_va_bytes, d->allocation_bytes))
            return 0;
    }
    return 1;
}
static int bind_payload(struct sgx535_depth_window_mesh_bound *out)
{
    uint32_t i;
    for (i = 0; i < out->image.relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &out->image.relocations[i];
        const struct sgx535_window_mesh_section *s = &out->image.sections[r->section];
        const struct sgx535_task_launch_role *owner = &out->binding.scene.roles[r->role];
        uint64_t va = owner->gpu_va_bytes + r->resource_byte_offset;
        uint32_t value;
        uint8_t *dst;
        if (r->resource_byte_offset > owner->allocation_bytes ||
            r->span_bytes > owner->allocation_bytes - r->resource_byte_offset || va > 0xffffffffu ||
            (va & (r->alignment - 1u)))
            return 0;
        dst = payload(&out->image, s->source, s->byte_offset + r->section_byte_offset, 4);
        if (!dst || !sgx535_reloc_value(r, owner->gpu_va_bytes, owner->allocation_bytes, va,
                                        out->binding.scene.bank_index, &value))
            return 0;
        st32(dst, (ld32(dst) & ~r->mask) | (value & r->mask));
        out->resolved_relocations++;
    }
    return 1;
}
static enum sgx535_task_status
depth_bind_construct(const struct sgx535_depth_window_mesh_request *r,
                     const struct depth_policy *policy,
                     const struct sgx535_depth_window_mesh_task *p, const uint8_t *geometry,
                     uint32_t bytes, const struct sgx535_depth_window_mesh_binding *b,
                     struct sgx535_depth_window_mesh_workspace *w, uint8_t *scratch, uint32_t cap)
{
    struct sgx535_depth_window_mesh_request *frozen = &w->bind_request;
    struct sgx535_depth_window_mesh_binding *binding = &w->bind_binding;
    struct sgx535_depth_window_mesh_bound *out = &w->bound;
    struct sgx535_window_mesh_storage storage;
    enum sgx535_task_status status;
    uint32_t i, j;
    *frozen = *r;
    *binding = *b;
    status = depth_regenerate(frozen, policy, w, scratch, cap);
    if (status != SGX535_TASK_OK)
        return status;
    storage = w->image.seed.foreground.geometry;
    if (POULSBACK_SELFCHECK && (bytes != storage.bytes || memcmp(p, &w->image, sizeof(*p)) ||
                                memcmp(geometry, scratch, bytes)))
        return SGX535_TASK_INVALID;
    status = sgx535_window_mesh_single_sample_background_bind(
        &frozen->scene, policy->single_sample, policy->io, &w->image.seed, geometry, bytes,
        &binding->scene, &binding->background, &w->seed_bound, &w->mesh, scratch + bytes,
        cap - bytes);
    if (status != SGX535_TASK_OK)
        return status;
    if (!owner_graph(&w->image, binding))
        return SGX535_TASK_INVALID;
    memset(out, 0, sizeof(*out));
    out->version = policy->version;
    out->binding = *binding;
    out->image = w->image;
    out->background = w->seed_bound.background;
    memcpy(out->bank_base, w->seed_bound.foreground.bank_base, sizeof(out->bank_base));
    out->ta_stream_va_bytes =
        (uint32_t)binding->scene.roles[SGX535_TASK_PDS].gpu_va_bytes + TA_OFFSET;
    out->event_pds_va_bytes = w->seed_bound.foreground.event_pds_va_bytes;
    out->reset_actions = 2;
    out->required_isp_reset[0] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, 0x80, 0x20, 0};
    out->required_isp_reset[1] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, 0x80, 0, 0};
    for (i = 0; i < SGX535_DEPTH_ADDRESS_PAIRS; i++)
        out->depth_base_words[i] = (uint32_t)binding->depth.gpu_va_bytes &
                                   out->image.depth.address_pairs[i].source_relocation_mask;
    for (i = 0; i < SGX535_TASK_LAUNCH_STAGE_COUNT; i++) {
        out->stages[i] = w->seed_bound.foreground.stages[i];
        for (j = 0; j < out->stages[i].count; j++) {
            struct sgx535_engine121_action *a = &out->stages[i].actions[j];
            uint32_t k;
            if (i == SGX535_TASK_LAUNCH_TA && a->offset == 0x238)
                a->value = out->ta_stream_va_bytes;
            if (i != SGX535_TASK_LAUNCH_RASTER)
                continue;
            if (a->offset == 0x480)
                a->value = out->image.depth.zls_control;
            if (a->offset == 0x4bc)
                a->value = BGOBJ_DRAW_MASK;
            for (k = 0; k < SGX535_DEPTH_ADDRESS_PAIRS; k++)
                if (a->offset == out->image.depth.address_pairs[k].register_offset)
                    a->value = out->depth_base_words[k];
        }
    }
    if (!bind_payload(out))
        return SGX535_TASK_INVALID;
    return !POULSBACK_SELFCHECK ||
                   (same_request(r, frozen) && !memcmp(b, binding, sizeof(*binding)) &&
                    !memcmp(p, &w->image, sizeof(*p)) &&
                    !memcmp(geometry, scratch + bytes, bytes) &&
                    sgx535_window_mesh_copied_inputs(&r->scene.foreground, geometry, &storage))
               ? SGX535_TASK_OK
               : SGX535_TASK_UNSUPPORTED;
}
/* Validates the fixed source before any regeneration. */
static int single_policy(const struct sgx535_depth_window_mesh_single_sample_request *f,
                         struct depth_policy *policy, struct sgx535_single_sample_lowering *receipt)
{
    *policy = gl_depth;
    policy->single_sample = &f->samples;
    /* No depth attachment: ALWAYS with writes disabled (0x01d00000) for every fragment. */
    if (f->mesh.no_depth) {
        policy->compare = SGX535_DEPTH_ALWAYS;
        policy->write_enable = 0;
    }
    return sgx535_single_sample_project(&f->samples, &f->mesh.scene.foreground.window, receipt);
}
/* Out of line to keep its spans off the nested construction's stack. The source is copied into the
 * workspace only after every public span passes. */
static __attribute__((__noinline__)) int
single_snapshot(const struct sgx535_depth_window_mesh_single_sample_request *r,
                struct sgx535_depth_window_mesh_single_sample_request *f,
                struct sgx535_depth_window_mesh_task *out,
                struct sgx535_single_sample_lowering *receipt, uint8_t *geometry, uint32_t bytes,
                struct sgx535_depth_window_mesh_workspace *w, uint8_t *scratch, uint32_t cap)
{
    struct cpu_spans l = {0};
    if (!span(r, sizeof(*r)))
        return 0;
    spans_add(&l, receipt, sizeof(*receipt));
    if (!arguments(&l, r, sizeof(*r), &r->mesh, out, sizeof(*out), geometry, bytes, w, scratch,
                   cap))
        return 0;
    *f = *r;
    w->single_source_request = f->mesh;
    return 1;
}
enum sgx535_task_status sgx535_depth_window_mesh_single_sample_build(
    const struct sgx535_depth_window_mesh_single_sample_request *r,
    enum sgx535_window_fragment_io io, struct sgx535_depth_window_mesh_task *out,
    struct sgx535_single_sample_lowering *receipt, uint8_t *geometry, uint32_t bytes,
    struct sgx535_depth_window_mesh_workspace *w, uint8_t *scratch, uint32_t cap)
{
    struct sgx535_depth_window_mesh_single_sample_request f;
    struct sgx535_single_sample_lowering projected;
    struct depth_policy policy;
    enum sgx535_task_status st;
    if (!single_snapshot(r, &f, out, receipt, geometry, bytes, w, scratch, cap))
        return SGX535_TASK_INVALID;
    if (!single_policy(&f, &policy, &projected))
        return SGX535_TASK_UNSUPPORTED;
    policy.io = io;
    st = depth_regenerate(&w->single_source_request, &policy, w, scratch, cap);
    if (POULSBACK_SELFCHECK && st == SGX535_TASK_OK &&
        (!same_request(&r->mesh, &f.mesh) || memcmp(&r->samples, &f.samples, sizeof(r->samples))))
        return SGX535_TASK_UNSUPPORTED;
    if (st == SGX535_TASK_OK) {
        *receipt = projected;
        publish(out, &w->image, sizeof(*out), geometry, scratch,
                w->image.seed.foreground.geometry.bytes);
    }
    return st;
}

struct ordered_plan {
    uint32_t groups, vertices, sections, relocations, payload, source, geometry;
    uint32_t workspace, allocation, ta_bytes;
};
/* A TA stream relocation's section until the stream follows the last group. */
#define ORDERED_TA_STREAM UINT32_MAX
struct ordered_work {
    /* Comparisons run only after packet construction has finished, so they reuse its storage. */
    union {
        struct sgx535_depth_window_mesh_workspace packet;
        struct sgx535_depth_window_mesh_ordered_view normalized[2];
        struct sgx535_depth_window_mesh_ordered_bound_view normalized_bound[2];
    };
    struct sgx535_depth_window_mesh_task task;
    struct sgx535_depth_window_mesh_bound bound;
    uint32_t first[SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u];
    uint32_t selected_sections[SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u];
    bool own[SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u]; /* emitted for the current group */
    uint32_t role_end[SGX535_TASK_IMAGE_ROLES];
};
_Static_assert(sizeof(((struct ordered_work *)0)->normalized) <=
                       sizeof(struct sgx535_depth_window_mesh_workspace) &&
                   sizeof(((struct ordered_work *)0)->normalized_bound) <=
                       sizeof(struct sgx535_depth_window_mesh_workspace),
               "ordered comparison storage must fit the existing packet workspace");
_Static_assert(_Alignof(struct sgx535_depth_window_mesh_ordered_view) <=
                       _Alignof(struct sgx535_depth_window_mesh_workspace) &&
                   _Alignof(struct sgx535_depth_window_mesh_ordered_bound_view) <=
                       _Alignof(struct sgx535_depth_window_mesh_workspace),
               "ordered comparison alignment must preserve the existing workspace");
struct sgx535_depth_window_mesh_ordered {
    struct sgx535_depth_window_mesh_ordered_view view, frozen;
    struct ordered_plan plan;
};
static bool ordered_is_f32(const struct sgx535_depth_window_mesh_ordered *o)
{
    return !!((o->view.missing_mesh_contracts | o->frozen.missing_mesh_contracts) &
              SGX535_DEPTH_WINDOW_MESH_F32_MISSING_LINKAGE);
}
struct sgx535_depth_window_mesh_ordered_bound {
    struct sgx535_depth_window_mesh_ordered_bound_view view, frozen;
    struct sgx535_depth_window_mesh_ordered *source;
    uint32_t allocation;
};
static void *ordered_alloc(uint32_t bytes)
{
    return calloc(1, bytes);
}
static void ordered_free(struct sgx535_depth_window_mesh_ordered *o)
{
    free(o);
}
void sgx535_depth_window_mesh_ordered_destroy(struct sgx535_depth_window_mesh_ordered *o)
{
    ordered_free(o);
}
static uint32_t ordered_align(uint32_t n)
{
    return (n + 31u) & ~31u;
}
/* The vertex data master fetches its control stream ahead of the word it executes by one
 * burst: 4 x 128 bits on a single-core part (16 x 128 bits with several cores). The stream's
 * allocation extends that far past its last word, so the read-ahead never leaves it. */
#define VDM_CTRL_STREAM_BURST_BYTES 64u
static int ordered_plan(const struct sgx535_depth_window_mesh_single_sample_request *r,
                        uint32_t count, struct ordered_plan *p)
{
    uint64_t source = 0, payload_bytes = 0, workspace, allocation;
    struct sgx535_window_mesh_storage geometry;
    uint32_t i;
    memset(p, 0, sizeof(*p));
    if (!count || count > SGX535_WINDOW_MESH_MAX_VERTICES / 3u ||
        !span(r, (unsigned long)count * sizeof(*r)))
        return -EINVAL;
    p->groups = count;
    /* A later group adds seven sections, and an eighth when its vertex USE program differs from the
     * first group's (ordered_own_vertex_use). */
    p->sections = 20u + 8u * (count - 1u);
    p->relocations = 52u * count;
    p->ta_bytes = 68u + 28u * count;
    for (i = 0; i < count; i++) {
        const struct sgx535_window_mesh_request *m = &r[i].mesh.scene.foreground;
        if (m->uniform_word_count >= SGX535_FRAGMENT_UNIFORM_WORDS ||
            (!!m->uniform_word_count != !!m->uniforms) ||
            (m->uniform_word_count &&
             (m->interpolation != SGX535_WINDOW_MESH_NO_INPUT ||
              !span(m->uniforms, (unsigned long)m->uniform_word_count * 4u))) ||
            sgx535_window_mesh_input_storage_plan(m, &geometry) != SGX535_TASK_OK ||
            m->order != SGX535_WINDOW_MESH_DEINDEXED ||
            m->vertex_count > SGX535_WINDOW_MESH_MAX_VERTICES - p->vertices)
            return -E2BIG;
        if (!geometry_spans(m))
            return -EINVAL;
        p->vertices += m->vertex_count;
        if (geometry.bytes > p->geometry)
            p->geometry = geometry.bytes;
        source += ordered_align(m->vertex_count * sizeof(*m->vertices)) +
                  ordered_align(m->index_count * sizeof(*m->indices));
        source += ordered_align(m->uniform_word_count * 4u);
        if (m->uniform_word_count)
            p->sections += i ? 2u : 1u;
        if (m->uniform_word_count)
            p->relocations += 5u;
        payload_bytes += geometry.bytes + SGX535_DEPTH_WINDOW_MESH_PDS_BYTES +
                         SGX535_WINDOW_MESH_VERTEX_USE_BYTES +
                         SGX535_WINDOW_MESH_FRAGMENT_STORAGE_BYTES + 8u +
                         (m->uniform_word_count ? 96u + (m->uniform_word_count + 1u) * 4u : 0u);
    }
    payload_bytes += p->ta_bytes + 32u * p->sections;
    workspace = ordered_align(sizeof(struct ordered_work)) +
                2u * (uint64_t)ordered_align(count * sizeof(*r)) + source +
                3u * (uint64_t)ordered_align(p->geometry) + ordered_align(p->ta_bytes);
    allocation = ordered_align(sizeof(struct sgx535_depth_window_mesh_ordered)) +
                 ordered_align(count * sizeof(struct sgx535_depth_window_mesh_ordered_group)) +
                 ordered_align(p->sections * sizeof(struct sgx535_window_mesh_section)) +
                 ordered_align(p->relocations * sizeof(struct sgx535_task_packet_reloc)) +
                 payload_bytes;
    if (source > 0xffffffffu || payload_bytes > 0xffffffffu || workspace > 0xffffffffu ||
        allocation > 0xffffffffu)
        return -E2BIG;
    p->source = (uint32_t)source;
    p->payload = (uint32_t)payload_bytes;
    p->workspace = (uint32_t)workspace;
    p->allocation = (uint32_t)allocation;
    return 0;
}
int sgx535_depth_window_mesh_ordered_workspace(
    const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t n, uint32_t *bytes)
{
    struct ordered_plan p;
    int ret;
    if (!bytes)
        return -EINVAL;
    ret = ordered_plan(r, n, &p);
    if (!ret)
        *bytes = p.workspace;
    return ret;
}
static bool ordered_span(const void *p, unsigned long n, const void *scratch, uint32_t cap,
                         const void *out, unsigned long out_bytes)
{
    return span(p, n) && !overlap(p, n, scratch, cap) && !overlap(p, n, out, out_bytes);
}
static bool
ordered_payload_arguments(const struct sgx535_depth_window_mesh_single_sample_request *r,
                          const struct ordered_plan *p, const void *out, unsigned long out_bytes,
                          const void *scratch, uint32_t cap)
{
    for (uint32_t i = 0; i < p->groups; i++) {
        const struct sgx535_window_mesh_request *m = &r[i].mesh.scene.foreground;
        if (!ordered_span(m->vertices, (unsigned long)m->vertex_count * sizeof(*m->vertices),
                          scratch, cap, out, out_bytes) ||
            !ordered_span(m->indices, (unsigned long)m->index_count * sizeof(*m->indices), scratch,
                          cap, out, out_bytes) ||
            (m->uniform_word_count &&
             !ordered_span(m->uniforms, (unsigned long)m->uniform_word_count * 4u, scratch, cap,
                           out, out_bytes)))
            return false;
    }
    return true;
}
static bool ordered_arguments(const struct sgx535_depth_window_mesh_single_sample_request *r,
                              const struct ordered_plan *p, const void *out,
                              unsigned long out_bytes, void *scratch, uint32_t cap)
{
    return span(scratch, cap) && !((unsigned long)scratch & (_Alignof(struct ordered_work) - 1u)) &&
           cap >= p->workspace && span(out, out_bytes) && !overlap(scratch, cap, out, out_bytes) &&
           ordered_span(r, (unsigned long)p->groups * sizeof(*r), scratch, cap, out, out_bytes) &&
           ordered_payload_arguments(r, p, out, out_bytes, scratch, cap);
}
static bool ordered_same(const struct sgx535_depth_window_mesh_single_sample_request *r,
                         const struct sgx535_depth_window_mesh_single_sample_request *original,
                         const struct sgx535_depth_window_mesh_single_sample_request *copy,
                         uint32_t count)
{
    /* Check every retained pointer and count before following any payload. */
    if (memcmp(r, original, (unsigned long)count * sizeof(*r)))
        return false;
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_window_mesh_request *a = &original[i].mesh.scene.foreground;
        const struct sgx535_window_mesh_request *b = &copy[i].mesh.scene.foreground;
        if (memcmp(a->vertices, b->vertices,
                   (unsigned long)a->vertex_count * sizeof(*a->vertices)) ||
            memcmp(a->indices, b->indices, (unsigned long)a->index_count * sizeof(*a->indices)) ||
            (a->uniform_word_count &&
             memcmp(a->uniforms, b->uniforms, (unsigned long)a->uniform_word_count * 4u)))
            return false;
    }
    return true;
}
static bool ordered_selected(uint32_t group, uint32_t section, bool secondary)
{
    return section != TA && (!group || section == V || section == I || section == FU ||
                             section == VP || section == FP || section == STATE || section == MTE ||
                             ((section == STATIC_SECOND || section == EU) && secondary));
}
bool sgx535_depth_window_mesh_ordered_draw_section(
    const struct sgx535_depth_window_mesh_ordered_view *v, uint32_t i)
{
    /* One group: every section but the TA stream (last) in section_id order. */
    bool secondary = v->section_count == SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u;
    if (v->group_count != 1 || i + 1u >= v->section_count || i == v->ta_stream_section)
        return false;
    return ordered_selected(1, i < TA ? i : i + 1u, secondary);
}
/* A group without fragment inputs has no varyings for the F32 family to carry: it is built as the
 * primary-colour family in any frame. Frame-level state (background, clear, event, launch
 * registers) is the same in both. */
static enum sgx535_window_fragment_io ordered_group_io(enum sgx535_window_fragment_io io,
                                                       const struct sgx535_window_mesh_request *m)
{
    return m->interpolation == SGX535_WINDOW_MESH_NO_INPUT ? SGX535_WINDOW_PRIMARY_COLOR : io;
}
static const uint8_t *ordered_payload(struct sgx535_depth_window_mesh_task *p,
                                      const struct sgx535_window_mesh_section *s,
                                      const uint8_t *geometry)
{
    return s->source == SGX535_DEPTH_WINDOW_MESH_GEOMETRY
               ? geometry + s->byte_offset
               : payload(p, s->source, s->byte_offset, s->byte_count);
}
/* 0, -ENOMEM or -EOPNOTSUPP. */
static int ordered_group_task(const struct sgx535_depth_window_mesh_single_sample_request *group,
                              enum sgx535_window_fragment_io io, struct ordered_work *w,
                              struct sgx535_single_sample_lowering *lowering, uint8_t *geometry,
                              uint32_t bytes, uint8_t *temporary)
{
    enum sgx535_task_status status = sgx535_depth_window_mesh_single_sample_build(
        group, io, &w->task, lowering, geometry, bytes, &w->packet, temporary, 2u * bytes);
    return status == SGX535_TASK_OK ? 0 : status == SGX535_TASK_NOMEM ? -ENOMEM : -EOPNOTSUPP;
}
/* Only its group's vertex PDS reads a vertex USE program. A later group whose program differs from
 * the first group's (a uniform colour, so position only, against vertex colours) gets its own
 * copy. */
static bool ordered_own_vertex_use(const struct sgx535_depth_window_mesh_ordered *o,
                                   struct ordered_work *w, const uint8_t *geometry, uint32_t i)
{
    const struct sgx535_window_mesh_section *s = &w->task.sections[i];
    const struct sgx535_window_mesh_section *first = &o->view.sections[w->first[i]];
    const uint8_t *source;
    if (i != VU)
        return false;
    source = ordered_payload(&w->task, s, geometry);
    return !source || first->byte_count != s->byte_count ||
           memcmp(o->view.bytes + first->byte_offset, source, s->byte_count);
}
static bool ordered_compact_role(uint32_t role)
{
    return role == SGX535_TASK_PDS || role == SGX535_TASK_USE_FRAGMENT ||
           role == SGX535_TASK_VERTEX_DATA;
}
static int ordered_append_cursors(struct ordered_work *w)
{
    const struct sgx535_depth_window_mesh_task *p = &w->task;
    const struct sgx535_window_mesh_task *first = &p->seed.foreground;
    const struct sgx535_background_image *background = &p->seed.background;
    uint32_t i;
    if (p->section_count !=
            SGX535_DEPTH_WINDOW_MESH_SECTIONS + !!first->secondary.physical_sa_words ||
        background->section_count != SGX535_BACKGROUND_SECTIONS)
        return -EOPNOTSUPP;
    for (i = 0; i < SGX535_TASK_IMAGE_ROLES; i++)
        w->role_end[i] = ordered_compact_role(i) ? 0 : first->requirements[i].minimum_bytes;
    /* A role's minimum reserves the whole owner, so later groups are placed after the emitted spans
     * instead, the TA stream's and the shared background programs' included. Scene and DPM
     * reservations are never compacted. */
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &p->sections[i];
        uint32_t limit;
        if (s->role >= SGX535_TASK_IMAGE_ROLES || !s->alignment ||
            (s->alignment & (s->alignment - 1u)) || (s->resource_byte_offset & (s->alignment - 1u)))
            return -EOPNOTSUPP;
        limit = first->requirements[s->role].minimum_bytes;
        if (s->resource_byte_offset > limit || s->byte_count > limit - s->resource_byte_offset)
            return -E2BIG;
        if (ordered_compact_role(s->role) &&
            s->resource_byte_offset + s->byte_count > w->role_end[s->role])
            w->role_end[s->role] = s->resource_byte_offset + s->byte_count;
    }
    for (i = 0; i < background->section_count; i++) {
        const struct sgx535_background_section *s = &background->sections[i];
        uint32_t role, limit;
        if (s->role == SGX535_BACKGROUND_RASTGEOM)
            continue;
        if (s->role != SGX535_BACKGROUND_USE && s->role != SGX535_BACKGROUND_PDS)
            return -EOPNOTSUPP;
        role = s->role == SGX535_BACKGROUND_USE ? SGX535_TASK_USE_FRAGMENT : SGX535_TASK_PDS;
        limit = first->requirements[role].minimum_bytes;
        if (!s->alignment || (s->alignment & (s->alignment - 1u)) ||
            (s->resource_offset & (s->alignment - 1u)) || s->resource_offset > limit ||
            s->byte_count > limit - s->resource_offset)
            return -E2BIG;
        if (s->resource_offset + s->byte_count > w->role_end[role])
            w->role_end[role] = s->resource_offset + s->byte_count;
    }
    return 0;
}
static int ordered_sections(struct sgx535_depth_window_mesh_ordered *o, struct ordered_work *w,
                            const uint8_t *geometry, uint32_t group)
{
    struct sgx535_depth_window_mesh_ordered_view *v = &o->view;
    struct sgx535_window_mesh_section *sections = (void *)v->sections;
    uint8_t *bytes = (void *)v->bytes;
    uint32_t i;
    for (i = 0; i < w->task.section_count; i++) {
        const struct sgx535_window_mesh_section *s = &w->task.sections[i];
        struct sgx535_window_mesh_section *d;
        const uint8_t *source;
        w->own[i] =
            ordered_selected(group, i, w->task.seed.foreground.secondary.physical_sa_words) ||
            ordered_own_vertex_use(o, w, geometry, i);
        if (!w->own[i]) {
            w->selected_sections[i] = w->first[i];
            continue;
        }
        if (v->section_count >= o->plan.sections - 1u)
            return -E2BIG;
        w->selected_sections[i] = v->section_count++;
        if (!group)
            w->first[i] = w->selected_sections[i];
        d = &sections[w->selected_sections[i]];
        *d = *s;
        d->source = 0;
        d->byte_offset = ordered_align(v->byte_count);
        if (group)
            d->resource_byte_offset =
                (w->role_end[s->role] + s->alignment - 1u) & ~(s->alignment - 1u);
        if (d->byte_offset > o->plan.payload || s->byte_count > o->plan.payload - d->byte_offset ||
            d->resource_byte_offset > 0xffffffffu - s->byte_count)
            return -E2BIG;
        source = ordered_payload(&w->task, s, geometry);
        if (!source)
            return -EOPNOTSUPP;
        memcpy(bytes + d->byte_offset, source, s->byte_count);
        v->byte_count = d->byte_offset + s->byte_count;
        if (d->resource_byte_offset + d->byte_count > w->role_end[d->role])
            w->role_end[d->role] = d->resource_byte_offset + d->byte_count;
    }
    return 0;
}
static int ordered_target(const struct sgx535_depth_window_mesh_ordered *o, struct ordered_work *w,
                          struct sgx535_task_packet_reloc *r)
{
    for (uint32_t i = 0; i < w->task.section_count; i++) {
        const struct sgx535_window_mesh_section *s = &w->task.sections[i];
        const struct sgx535_window_mesh_section *d;
        uint32_t offset;
        if (s->role != r->role || r->resource_byte_offset < s->resource_byte_offset)
            continue;
        offset = r->resource_byte_offset - s->resource_byte_offset;
        if (offset > s->byte_count || r->span_bytes > s->byte_count - offset)
            continue;
        if (i == TA)
            return -EOPNOTSUPP;
        d = &o->view.sections[w->selected_sections[i]];
        /* Later groups share these sections, so they must be identical. */
        if (d->byte_count != s->byte_count || d->role != s->role ||
            (!ordered_selected(1, i, w->task.seed.foreground.secondary.physical_sa_words) &&
             memcmp(o->view.bytes + d->byte_offset, ordered_payload(&w->task, s, NULL),
                    s->byte_count)))
            return -EOPNOTSUPP;
        r->resource_byte_offset = d->resource_byte_offset + offset;
        return 0;
    }
    return r->role == SGX535_TASK_TARGET ? 0 : -EOPNOTSUPP;
}
static int ordered_relocations(struct sgx535_depth_window_mesh_ordered *o, struct ordered_work *w,
                               uint32_t group)
{
    struct sgx535_task_packet_reloc *dst = (void *)o->view.relocations;
    for (uint32_t i = 0; i < w->task.relocation_count; i++) {
        struct sgx535_task_packet_reloc r = w->task.relocations[i];
        int ret;
        if (r.section == TA) {
            if (group && (r.section_byte_offset < 56 || r.section_byte_offset >= 84))
                continue;
            if (r.section_byte_offset >= 84)
                r.section_byte_offset += 28u * (o->plan.groups - 1u);
            else if (r.section_byte_offset >= 56)
                r.section_byte_offset += group * 28u;
            r.section = ORDERED_TA_STREAM; /* known after the last group */
        } else {
            if (!w->own[r.section])
                continue;
            r.section = w->selected_sections[r.section];
        }
        ret = ordered_target(o, w, &r);
        if (ret)
            return ret;
        if (o->view.relocation_count >= o->plan.relocations)
            return -E2BIG;
        dst[o->view.relocation_count++] = r;
    }
    return 0;
}

#define USE_CODE_BANK_BYTES 0x80000u
static int ordered_extents(struct sgx535_depth_window_mesh_ordered *o)
{
    struct sgx535_depth_window_mesh_ordered_view *v = &o->view;
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        if (s->source || !section_placed(s, v->requirements) || s->byte_offset > v->byte_count ||
            s->byte_count > v->byte_count - s->byte_offset)
            return -EOPNOTSUPP;
        for (uint32_t j = 0; j < i; j++)
            if (sections_clash(s, &v->sections[j]))
                return -EOPNOTSUPP;
    }
    for (uint32_t i = 0; i < v->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &v->relocations[i];
        if (!reloc_placed(r, v->sections, v->section_count, v->requirements) ||
            (r->resource_byte_offset & (r->alignment - 1u)))
            return -EOPNOTSUPP;
    }
    for (uint32_t i = 0; i < 2; i++) {
        /* The USE role image fits one 512 KiB code bank. The 32 KiB code page is a program's limit,
         * not the image's; binding an image past it as one role is refused, because the bank
         * projection refuses an extent across a code page. */
        const uint32_t bytes = v->requirements[SGX535_TASK_USE_VERTEX + i].minimum_bytes;
        if (!bytes || bytes > USE_CODE_BANK_BYTES)
            return -E2BIG;
    }
    return 0;
}
/* Stage R in SCRATCH: ordered_work, the original and copied request headers, then every copied
 * payload, the copies' pointers moved onto them. *GEOMETRY receives the first byte after the
 * payloads. */
static int ordered_stage(const struct sgx535_depth_window_mesh_single_sample_request *r,
                         uint32_t count, const struct ordered_plan *p, void *out_span,
                         unsigned long out_bytes, void *scratch, uint32_t cap,
                         enum sgx535_window_fragment_io io,
                         struct sgx535_depth_window_mesh_single_sample_request **original_out,
                         struct sgx535_depth_window_mesh_single_sample_request **copy_out,
                         uint8_t **geometry)
{
    struct ordered_plan captured;
    struct ordered_work *w = scratch;
    struct sgx535_depth_window_mesh_single_sample_request *original, *copy;
    uint8_t *data;
    if ((io != SGX535_WINDOW_PRIMARY_COLOR && io != SGX535_WINDOW_GENERIC0_F32) ||
        !ordered_arguments(r, p, out_span, out_bytes, scratch, cap))
        return -EINVAL;
    /* The builders initialise the parts they read, so only the section bookkeeping starts at
     * zero: clearing all 225 KB slows every frame. */
    memset(w->first, 0, sizeof(w->first));
    memset(w->selected_sections, 0, sizeof(w->selected_sections));
    memset(w->own, 0, sizeof(w->own));
    memset(w->role_end, 0, sizeof(w->role_end));
    data = (uint8_t *)scratch + ordered_align(sizeof(*w));
    original = (void *)data;
    data += ordered_align(count * sizeof(*r));
    copy = (void *)data;
    data += ordered_align(count * sizeof(*r));
    memcpy(original, r, count * sizeof(*r));
    /* The caller's headers may have changed since the plan: re-plan the frozen copy before
     * following its pointers. */
    if (POULSBACK_SELFCHECK &&
        (ordered_plan(original, count, &captured) || memcmp(p, &captured, sizeof(*p)) ||
         !ordered_payload_arguments(original, &captured, out_span, out_bytes, scratch, cap)))
        return -ESTALE;
    memcpy(copy, original, count * sizeof(*r));
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_window_mesh_request *m = &copy[i].mesh.scene.foreground;
        uint32_t n = m->vertex_count * sizeof(*m->vertices);
        memcpy(data, m->vertices, n);
        m->vertices = (void *)data;
        data += ordered_align(n);
        n = m->index_count * sizeof(*m->indices);
        memcpy(data, m->indices, n);
        m->indices = (void *)data;
        data += ordered_align(n);
        n = m->uniform_word_count * 4u;
        if (n) {
            memcpy(data, m->uniforms, n);
            m->uniforms = (void *)data;
            data += ordered_align(n);
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_window_mesh_request *m = &copy[i].mesh.scene.foreground;
        /* Window-space only: a clip-space W is the MTE's to divide by. */
        for (uint32_t j = 0; j < m->vertex_count; j++)
            if (ordered_group_io(io, m) == SGX535_WINDOW_PRIMARY_COLOR &&
                m->version != SGX535_WINDOW_MESH_CLIP_VERSION &&
                m->vertices[j].window_xyz_reciprocal_w[3] != 0x3f800000u)
                return -EOPNOTSUPP;
    }
    *original_out = original;
    *copy_out = copy;
    *geometry = data;
    return 0;
}
int sgx535_depth_window_mesh_ordered_create(
    const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t count, bool f32,
    struct sgx535_depth_window_mesh_ordered **out, void *scratch, uint32_t cap)
{
    const enum sgx535_window_fragment_io io =
        f32 ? SGX535_WINDOW_GENERIC0_F32 : SGX535_WINDOW_PRIMARY_COLOR;
    struct ordered_plan p;
    struct ordered_work *w = scratch;
    struct sgx535_depth_window_mesh_single_sample_request *original, *copy;
    struct sgx535_depth_window_mesh_ordered *o = NULL;
    struct sgx535_depth_window_mesh_ordered_group *groups;
    uint8_t *data, *geometry, *temporary, *ta;
    uint32_t first = 0;
    int ret = ordered_plan(r, count, &p);
    if (ret)
        return ret;
    ret = ordered_stage(r, count, &p, out, sizeof(*out), scratch, cap, io, &original, &copy,
                        &geometry);
    if (ret)
        return ret;
    temporary = geometry + ordered_align(p.geometry);
    ta = temporary + 2u * ordered_align(p.geometry);
    memset(ta, 0, p.ta_bytes);
    o = ordered_alloc(p.allocation);
    if (!o)
        return -ENOMEM;
    o->plan = p;
    data = (uint8_t *)o + ordered_align(sizeof(*o));
    o->view.groups = groups = (void *)data;
    data += ordered_align(count * sizeof(*groups));
    o->view.sections = (void *)data;
    data += ordered_align(p.sections * sizeof(*o->view.sections));
    o->view.relocations = (void *)data;
    data += ordered_align(p.relocations * sizeof(*o->view.relocations));
    o->view.bytes = data;
    o->view.group_count = count;
    o->view.vertex_count = p.vertices;
    o->view.missing_mesh_contracts = SGX535_WINDOW_MESH_MISSING_ALL;
    if (io == SGX535_WINDOW_GENERIC0_F32)
        o->view.missing_mesh_contracts |= SGX535_DEPTH_WINDOW_MESH_F32_MISSING_LINKAGE;
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_window_mesh_request *m = &copy[i].mesh.scene.foreground;
        struct sgx535_single_sample_lowering lowering;
        if (i && (copy[i].mesh.format != copy[0].mesh.format ||
                  copy[i].mesh.no_depth != copy[0].mesh.no_depth ||
                  copy[i].mesh.scene.packed_background_argb !=
                      copy[0].mesh.scene.packed_background_argb ||
                  m->width != copy[0].mesh.scene.foreground.width ||
                  m->height != copy[0].mesh.scene.foreground.height)) {
            ret = -EOPNOTSUPP;
            goto done;
        }
        ret = ordered_group_task(&copy[i], ordered_group_io(io, m), w, &lowering, geometry,
                                 p.geometry, temporary);
        if (ret)
            goto done;
        if (!i) {
            o->view.scene = w->task.seed.foreground.scene;
            o->view.depth = w->task.depth;
            o->view.background = w->task.seed.background;
            memcpy(o->view.requirements, w->task.seed.foreground.requirements,
                   sizeof(o->view.requirements));
            ret = ordered_append_cursors(w);
            if (ret)
                goto done;
            memcpy(ta, w->task.pds + TA_OFFSET, 56);
            memcpy(ta + 56u + 28u * count, w->task.pds + TA_OFFSET + 84u, 12);
        }
        memcpy(ta + 56u + 28u * i, w->task.pds + TA_OFFSET + 56u, 28);
        ret = ordered_sections(o, w, geometry, i);
        if (ret)
            goto done;
        groups[i] = (struct sgx535_depth_window_mesh_ordered_group){
            .first_vertex = first,
            .vertex_count = m->vertex_count,
            .interpolation = m->interpolation,
            .profile = m->profile,
            .fragment_section = w->selected_sections[FU],
            .vertex_pds_section = w->selected_sections[VP],
            .state_section = w->selected_sections[STATE],
            .mte_section = w->selected_sections[MTE],
            .ta_byte_offset = 56u + 28u * i,
            .window = m->window,
            .samples = copy[i].samples,
            .lowering = lowering};
        first += m->vertex_count;
        ret = ordered_relocations(o, w, i);
        if (ret)
            goto done;
    }
    {
        struct sgx535_window_mesh_section *s = (void *)(o->view.sections + o->view.section_count);
        uint32_t offset = ordered_align(o->view.byte_count);
        uint32_t target = ordered_align(w->role_end[SGX535_TASK_PDS]);
        struct sgx535_task_packet_reloc *relocations = (void *)o->view.relocations;
        if (o->view.section_count > p.sections - 1u || offset > p.payload ||
            p.ta_bytes > p.payload - offset) {
            ret = -E2BIG;
            goto done;
        }
        *s = (struct sgx535_window_mesh_section){
            SGX535_PACKET_TA_STREAM, 0, offset, p.ta_bytes, SGX535_TASK_PDS, target, 16};
        memcpy((uint8_t *)o->view.bytes + offset, ta, p.ta_bytes);
        o->view.ta_stream_section = o->view.section_count++;
        for (uint32_t i = 0; i < o->view.relocation_count; i++)
            if (relocations[i].section == ORDERED_TA_STREAM)
                relocations[i].section = o->view.ta_stream_section;
        o->view.event_pds_section = w->first[EVENT];
        o->view.byte_count = offset + p.ta_bytes;
        w->role_end[SGX535_TASK_PDS] = target + p.ta_bytes;
        for (uint32_t i = 0; i < SGX535_TASK_IMAGE_ROLES; i++) {
            uint32_t end = w->role_end[i];
            /* The stream ends the PDS role and the vertex data master reads past it. */
            if (i == SGX535_TASK_PDS) {
                if (end > UINT32_MAX - VDM_CTRL_STREAM_BURST_BYTES) {
                    ret = -E2BIG;
                    goto done;
                }
                end += VDM_CTRL_STREAM_BURST_BYTES;
            }
            if (end < o->view.requirements[i].minimum_bytes)
                end = o->view.requirements[i].minimum_bytes;
            if (end > UINT32_MAX - 4095u) {
                ret = -E2BIG;
                goto done;
            }
            o->view.requirements[i].minimum_bytes = (end + 4095u) & ~4095u;
        }
    }
    ret = ordered_extents(o);
    if (POULSBACK_SELFCHECK && !ret && !ordered_same(r, original, copy, count))
        ret = -ESTALE;
    if (!ret) {
        o->frozen = o->view;
        *out = o;
        o = NULL;
    }
done:
    ordered_free(o);
    return ret;
}
const struct sgx535_depth_window_mesh_ordered_view *
sgx535_depth_window_mesh_ordered_view(const struct sgx535_depth_window_mesh_ordered *o)
{
    if (!o || (POULSBACK_SELFCHECK && memcmp(&o->view, &o->frozen, sizeof(o->view))))
        return NULL;
    return &o->view;
}
/* A copy of S at its own address: the view's spans move with it. */
static struct sgx535_depth_window_mesh_ordered *
ordered_clone(const struct sgx535_depth_window_mesh_ordered *s)
{
    struct sgx535_depth_window_mesh_ordered *o = ordered_alloc(s->plan.allocation);
    const uint8_t *from = (const uint8_t *)s;
    uint8_t *to;
    if (!o)
        return NULL;
    to = (uint8_t *)o;
    memcpy(o, s, s->plan.allocation);
    o->view.groups = (const void *)(to + ((const uint8_t *)s->view.groups - from));
    o->view.sections = (const void *)(to + ((const uint8_t *)s->view.sections - from));
    o->view.relocations = (const void *)(to + ((const uint8_t *)s->view.relocations - from));
    o->view.bytes = to + (s->view.bytes - from);
    o->frozen = o->view;
    return o;
}
static bool ordered_equal(const struct sgx535_depth_window_mesh_ordered *a,
                          const struct sgx535_depth_window_mesh_ordered *b, struct ordered_work *w)
{
    struct sgx535_depth_window_mesh_ordered_view *x = &w->normalized[0], *y = &w->normalized[1];
    *x = a->view;
    *y = b->view;
    if (memcmp(&a->view, &a->frozen, sizeof(a->view)) ||
        memcmp(&a->plan, &b->plan, sizeof(a->plan)))
        return false;
    x->groups = y->groups = NULL;
    x->sections = y->sections = NULL;
    x->relocations = y->relocations = NULL;
    x->bytes = y->bytes = NULL;
    const struct {
        const void *a, *b;
        unsigned long bytes;
    } parts[] = {
        {a->view.groups, b->view.groups, x->group_count * sizeof(*x->groups)},
        {a->view.sections, b->view.sections, x->section_count * sizeof(*x->sections)},
        {a->view.relocations, b->view.relocations, x->relocation_count * sizeof(*x->relocations)},
        {a->view.bytes, b->view.bytes, x->byte_count}};
    if (memcmp(x, y, sizeof(*x)))
        return false;
    for (unsigned i = 0; i < sizeof(parts) / sizeof(*parts); i++)
        if (memcmp(parts[i].a, parts[i].b, parts[i].bytes))
            return false;
    return true;
}
static int ordered_bound_sizes(const struct ordered_plan *p,
                               struct sgx535_depth_window_mesh_ordered_bind_sizes *s)
{
    uint64_t workspace =
        (uint64_t)p->workspace + ordered_align(sizeof(struct sgx535_depth_window_mesh_binding));
    uint64_t bound = ordered_align(sizeof(struct sgx535_depth_window_mesh_ordered_bound)) +
                     (uint64_t)p->payload + p->allocation;
    if (workspace > UINT32_MAX || bound > UINT32_MAX)
        return -E2BIG;
    *s = (struct sgx535_depth_window_mesh_ordered_bind_sizes){(uint32_t)workspace, p->allocation,
                                                              (uint32_t)bound};
    return 0;
}
int sgx535_depth_window_mesh_ordered_bind_sizes(
    const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t count,
    struct sgx535_depth_window_mesh_ordered_bind_sizes *out)
{
    struct ordered_plan p;
    struct sgx535_depth_window_mesh_ordered_bind_sizes s;
    int ret = ordered_plan(r, count, &p);
    if (ret)
        return ret;
    if (!span(out, sizeof(*out)) || overlap(r, count * sizeof(*r), out, sizeof(*out)) ||
        !ordered_payload_arguments(r, &p, out, sizeof(*out), NULL, 0))
        return -EINVAL;
    ret = ordered_bound_sizes(&p, &s);
    if (!ret)
        *out = s;
    return ret;
}
static void ordered_bound_free(struct sgx535_depth_window_mesh_ordered_bound *o)
{
    if (o)
        ordered_free(o->source);
    free(o);
}
void sgx535_depth_window_mesh_ordered_bound_destroy(
    struct sgx535_depth_window_mesh_ordered_bound *o)
{
    ordered_bound_free(o);
}
static bool ordered_binding_extents(const struct sgx535_depth_window_mesh_ordered_view *v,
                                    const struct sgx535_depth_window_mesh_binding *b)
{
    for (uint32_t i = 0; i < SGX535_TASK_IMAGE_ROLES; i++) {
        const struct sgx535_task_launch_role *r = &b->scene.roles[i];
        const struct sgx535_task_requirement *q = &v->requirements[i];
        if (r->allocation_bytes < q->minimum_bytes || r->access != q->access ||
            (r->gpu_va_bytes & (q->alignment - 1u)))
            return false;
    }
    /* The first group's binding validated the owners, heaps, background roles, banks and depth. The
     * other sections lie in the same owners and must stay clear of the background. */
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        const struct sgx535_task_launch_role *r = &b->scene.roles[s->role];
        if (!section_in_owner(s, r))
            return false;
        for (uint32_t j = 0; j < v->background.section_count; j++)
            if (background_clash(&v->background.sections[j], s))
                return false;
    }
    return true;
}
static bool ordered_bind_payload(struct sgx535_depth_window_mesh_ordered_bound_view *v)
{
    for (uint32_t i = 0; i < v->source->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &v->source->relocations[i];
        const struct sgx535_window_mesh_section *s = &v->source->sections[r->section];
        const struct sgx535_task_launch_role *owner = &v->binding.scene.roles[r->role];
        uint64_t va = owner->gpu_va_bytes + r->resource_byte_offset;
        uint32_t value;
        uint8_t *dst = (uint8_t *)v->bytes + s->byte_offset + r->section_byte_offset;
        if (r->resource_byte_offset > owner->allocation_bytes ||
            r->span_bytes > owner->allocation_bytes - r->resource_byte_offset || va > UINT32_MAX ||
            (va & (r->alignment - 1u)) ||
            !sgx535_reloc_value(r, owner->gpu_va_bytes, owner->allocation_bytes, va,
                                v->binding.scene.bank_index, &value))
            return false;
        st32(dst, (ld32(dst) & ~r->mask) | (value & r->mask));
        v->resolved_relocations++;
    }
    return true;
}
int sgx535_depth_window_mesh_ordered_bind(
    const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t count,
    const struct sgx535_depth_window_mesh_ordered *source,
    const struct sgx535_depth_window_mesh_binding *binding,
    struct sgx535_depth_window_mesh_ordered_bound **out, void *scratch, uint32_t cap)
{
    struct ordered_plan p;
    struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
    struct sgx535_depth_window_mesh_binding *frozen = scratch;
    struct sgx535_depth_window_mesh_ordered *clone = NULL;
    struct sgx535_depth_window_mesh_ordered_bound *o = NULL;
    struct ordered_work *w;
    struct sgx535_depth_window_mesh_single_sample_request *original, *copy;
    struct sgx535_depth_window_mesh_ordered_bound_view *v;
    uint8_t *work, *geometry, *temporary;
    uint32_t prefix = ordered_align(sizeof(*binding));
    struct sgx535_single_sample_lowering lowering;
    enum sgx535_window_fragment_io io;
    enum sgx535_task_status status;
    int ret = ordered_plan(r, count, &p);
    if (ret)
        return ret;
    ret = ordered_bound_sizes(&p, &sizes);
    if (ret)
        return ret;
    if (!source || !binding || cap < sizes.workspace_bytes ||
        !ordered_arguments(r, &p, out, sizeof(*out), scratch, cap) ||
        overlap(binding, sizeof(*binding), scratch, cap) ||
        overlap(binding, sizeof(*binding), out, sizeof(*out)) ||
        overlap(source, p.allocation, scratch, cap) ||
        overlap(source, p.allocation, out, sizeof(*out)) ||
        overlap(source, p.allocation, binding, sizeof(*binding)))
        return -EINVAL;
    io = ordered_is_f32(source) ? SGX535_WINDOW_GENERIC0_F32 : SGX535_WINDOW_PRIMARY_COLOR;
    memcpy(frozen, binding, sizeof(*binding));
    work = (uint8_t *)scratch + prefix;
    w = (void *)work;
    /* The bound owns a copy of SOURCE. Only the first group is rebuilt here, to be relocated, so
     * binding does not repeat the construction. */
    ret = ordered_stage(r, count, &p, &clone, sizeof(clone), work, cap - prefix, io, &original,
                        &copy, &geometry);
    if (ret)
        goto done;
    if (POULSBACK_SELFCHECK && (memcmp(&source->view, &source->frozen, sizeof(source->view)) ||
                                memcmp(&p, &source->plan, sizeof(p)))) {
        ret = -ESTALE;
        goto done;
    }
    clone = ordered_clone(source);
    if (!clone) {
        ret = -ENOMEM;
        goto done;
    }
    temporary = geometry + ordered_align(p.geometry);
    enum sgx535_window_fragment_io first_io = ordered_group_io(io, &copy[0].mesh.scene.foreground);
    ret = ordered_group_task(&copy[0], first_io, w, &lowering, geometry, p.geometry, temporary);
    if (ret)
        goto done;
    {
        struct depth_policy policy;
        if (!single_policy(&copy[0], &policy, &lowering)) {
            ret = -EOPNOTSUPP;
            goto done;
        }
        policy.io = first_io;
        status = depth_bind_construct(&copy[0].mesh, &policy, &w->task, geometry,
                                      w->task.seed.foreground.geometry.bytes, frozen, &w->packet,
                                      temporary, 2u * p.geometry);
        if (status == SGX535_TASK_OK)
            w->bound = w->packet.bound;
    }
    if (status != SGX535_TASK_OK || !ordered_binding_extents(&clone->view, frozen)) {
        ret = status == SGX535_TASK_NOMEM ? -ENOMEM : -EINVAL;
        goto done;
    }
    o = ordered_alloc(sizes.bound_metadata_bytes - p.allocation);
    if (!o) {
        ret = -ENOMEM;
        goto done;
    }
    o->source = clone;
    clone = NULL;
    o->allocation = sizes.bound_metadata_bytes - p.allocation;
    v = &o->view;
    v->source = &o->source->view;
    v->bytes = (uint8_t *)o + ordered_align(sizeof(*o));
    v->byte_count = v->source->byte_count;
    v->metadata_bytes = sizes.bound_metadata_bytes;
    v->binding = *frozen;
    v->background = w->bound.background;
    v->reset_actions = w->bound.reset_actions;
    memcpy(v->bank_base, w->bound.bank_base, sizeof(v->bank_base));
    memcpy(v->required_isp_reset, w->bound.required_isp_reset, sizeof(v->required_isp_reset));
    memcpy(v->depth_base_words, w->bound.depth_base_words, sizeof(v->depth_base_words));
    memcpy(v->stages, w->bound.stages, sizeof(v->stages));
    v->ta_stream_va_bytes = (uint32_t)frozen->scene.roles[SGX535_TASK_PDS].gpu_va_bytes +
                            v->source->sections[v->source->ta_stream_section].resource_byte_offset;
    v->event_pds_va_bytes = (uint32_t)frozen->scene.roles[SGX535_TASK_PDS].gpu_va_bytes +
                            v->source->sections[v->source->event_pds_section].resource_byte_offset;
    for (uint32_t i = 0; i < v->stages[SGX535_TASK_LAUNCH_TA].count; i++)
        if (v->stages[SGX535_TASK_LAUNCH_TA].actions[i].offset == 0x238)
            v->stages[SGX535_TASK_LAUNCH_TA].actions[i].value = v->ta_stream_va_bytes;
    memcpy((void *)v->bytes, v->source->bytes, v->byte_count);
    if (!ordered_bind_payload(v) ||
        (POULSBACK_SELFCHECK &&
         (memcmp(binding, frozen, sizeof(*binding)) || !ordered_equal(source, o->source, w) ||
          !ordered_same(r, original, copy, count)))) {
        ret = -ESTALE;
        goto done;
    }
    o->frozen = o->view;
    *out = o;
    o = NULL;
    ret = 0;
done:
    ordered_free(clone);
    ordered_bound_free(o);
    return ret;
}
const struct sgx535_depth_window_mesh_ordered_bound_view *
sgx535_depth_window_mesh_ordered_bound_view(const struct sgx535_depth_window_mesh_ordered_bound *o)
{
    if (!o || !o->source ||
        (POULSBACK_SELFCHECK &&
         (memcmp(&o->source->view, &o->source->frozen, sizeof(o->source->view)) ||
          memcmp(&o->view, &o->frozen, sizeof(o->view)))))
        return NULL;
    return &o->view;
}
