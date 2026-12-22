// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_varying_packet.h"
#include "sgx535_packet_internal.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_vertex_use.h"
#include "sgx535_window_programs.h"
#include "poulsback_selfcheck.h"
#include <string.h>
#include "sgx535_bytes.h"

static void load(uint32_t *words, const uint8_t *bytes, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count; i++)
        words[i] = ld32(bytes + i * 4u);
}

static void append(struct sgx535_task_packet *p, struct sgx535_task_packet_section *s,
                   const uint32_t *words, uint32_t count)
{
    uint32_t i;
    s->byte_offset = (p->byte_count + 15u) & ~15u;
    s->byte_count = count * 4u;
    for (i = 0; i < count; i++)
        st32(p->bytes + s->byte_offset + i * 4u, words[i]);
    p->byte_count = s->byte_offset + s->byte_count;
}

static enum sgx535_task_status construct_records(const struct sgx535_varying_request *r,
                                                 const uint32_t vertices[24],
                                                 struct sgx535_varying_workspace *w)
{
    struct sgx535_vertex_use_projection vertex;
    struct sgx535_vertex_pds_program vpds;
    uint32_t fragment[SGX535_WINDOW_PROGRAM_WORDS], fpds[15] = {0};
    uint32_t edit[10], i;
    struct sgx535_task_packet *p = &w->result;
    if (sgx535_vertex_use_project(8, &vertex) != SGX535_VERTEX_USE_OK ||
        sgx535_vertex_pds_project(8, 8, &vpds) != SGX535_VERTEX_DMA_OK ||
        sgx535_window_program_words(SGX535_WINDOW_PROGRAM_VARYING, fragment) != 16)
        return SGX535_TASK_UNSUPPORTED;
    /* Matched DRI one-iterator path: coordinate 10, four components, source selector 0, smooth
     * flags. Its last dependency is a USE task bit, unlike a distinct generic vendor PDS codec. */
    fpds[0] = 0x00080000u;
    fpds[1] = 4u << 27; /* four temporary words; no vendor prefix/flags */
    fpds[8] = 0x20;
    fpds[9] = (10u << 12) | 0x0100000fu | (3u << 22) | 0x0c000000u | 0x00100000u | 0x02000000u;
    fpds[12] = 0x07000345u;
    fpds[13] = 0x070418a2u;
    fpds[14] = 0xaf000000u;
    sgx535_task_packet_restart(p, &w->base, r->version, r->profile);
    p->packed_argb = 0;
    for (i = 0; i < p->section_count; i++) {
        const struct sgx535_task_packet_section *old = &w->base.sections[i];
        struct sgx535_task_packet_section *s = &p->sections[i];
        switch (s->kind) {
        case SGX535_PACKET_VERTICES:
            append(p, s, vertices, 24);
            break;
        case SGX535_PACKET_INDICES:
            s->resource_byte_offset = 128;
            goto copy;
        case SGX535_PACKET_VERTEX_USE:
            append(p, s, vertex.words, 4);
            break;
        case SGX535_PACKET_FRAGMENT_USE:
            append(p, s, fragment, 16);
            break;
        case SGX535_PACKET_EVENT_USE:
            s->resource_byte_offset = 128;
            goto copy;
        case SGX535_PACKET_VERTEX_PDS:
            append(p, s, vpds.words, 16);
            break;
        case SGX535_PACKET_FRAGMENT_PDS:
            append(p, s, fpds, 15);
            break;
        case SGX535_PACKET_MTE_STATE:
            load(edit, w->base.bytes + old->byte_offset, 10);
            /* Actual DRI shader-state allocator: PA=4, temporary=4, SA=0.
             * limit=((0x4df-0)&0xffffffa0)/3=384; PA rounds to 4;
             * instances=min(4,0xc0/16,384/16)=4, pixels=min(32,384/16)=24. */
            edit[3] = 4u | 3u << 16 | 24u << 25;
            edit[7] = (8u << 24) | 0x1800u;
            append(p, s, edit, 10);
            break;
        case SGX535_PACKET_TA_STREAM:
            load(edit, w->base.bytes + old->byte_offset, 10);
            /* 12 PDS data dwords, 8 outputs, 32-byte stride */
            edit[6] = 3u | 2u << 25 | 0x20u << 4;
            append(p, s, edit, 10);
            break;
        default:
        copy:
            s->byte_offset = (p->byte_count + 15u) & ~15u;
            memcpy(p->bytes + s->byte_offset, w->base.bytes + old->byte_offset, s->byte_count);
            p->byte_count = s->byte_offset + s->byte_count;
            break;
        }
    }
    for (i = 0; i < p->relocation_count; i++) {
        struct sgx535_task_packet_reloc *rel = &p->relocations[i];
        uint32_t kind = p->sections[rel->section].kind;
        if (kind == SGX535_PACKET_VERTEX_PDS && rel->kind == SGX535_PACKET_DRI_OFFSET)
            rel->span_bytes = 96;
        if (kind == SGX535_PACKET_FRAGMENT_PDS)
            rel->span_bytes = 64;
        if (kind == SGX535_PACKET_MTE_STATE && rel->resource_byte_offset == 64)
            rel->span_bytes = 60;
        if (kind == SGX535_PACKET_EVENT_PDS && rel->role == SGX535_TASK_USE_FRAGMENT)
            rel->resource_byte_offset += 96;
        if (kind == SGX535_PACKET_TA_STREAM && rel->role == SGX535_TASK_VERTEX_DATA)
            rel->resource_byte_offset = 128;
    }
    return SGX535_TASK_OK;
}

enum sgx535_task_status sgx535_varying_construct(const struct sgx535_varying_request *r,
                                                 struct sgx535_varying_workspace *w,
                                                 uint32_t dimension)
{
    uint32_t vertices[24] = {0}, i, j;
    if (r->version != SGX535_VARYING_PACKET_VERSION || r->profile != SGX535_VARYING_W1_COLOR0 ||
        (r->interpolation != SGX535_VARYING_SMOOTH &&
         r->interpolation != SGX535_VARYING_FLAT_REPLICATED) ||
        r->reserved[0] || r->reserved[1] || r->reserved[2])
        return SGX535_TASK_UNSUPPORTED;
    const struct sgx535_task_request seed =
        sgx535_task_w1_constant_request(r->core_id, r->revision);
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++) {
            /* Also refuses negative zero, infinities and NaNs. */
            if (r->rgba[i][j] > 0x3f800000u)
                return SGX535_TASK_UNSUPPORTED;
            if (r->interpolation == SGX535_VARYING_FLAT_REPLICATED &&
                r->rgba[i][j] != r->rgba[0][j])
                return SGX535_TASK_UNSUPPORTED;
            vertices[i * 8u + 4u + j] = r->rgba[i][j];
        }
    }
    if ((dimension == 16 ? sgx535_task_packet_seed16(r->core_id, r->revision, &w->base)
                         : sgx535_task_packet_build(&seed, &w->base, &w->result)) != SGX535_TASK_OK)
        return SGX535_TASK_UNSUPPORTED;
    return construct_records(r, vertices, w);
}
enum sgx535_task_status sgx535_varying_seed16(const struct sgx535_varying_request *r,
                                              struct sgx535_task_packet *out,
                                              struct sgx535_varying_workspace *w)
{
    enum sgx535_task_status status = sgx535_varying_construct(r, w, 16);
    if (status == SGX535_TASK_OK)
        *out = w->result;
    return status;
}
