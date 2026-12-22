// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_depth_clear.h"
#include "sgx535_packet_reloc.h"
#include "sgx535_vertex_pds.h"
#include "sgx535_vertex_use.h"
#include "sgx535_limm_fields.h"
#include <string.h>
#include "sgx535_bytes.h"
enum clear_section {
    C_VERTICES,
    C_INDICES,
    C_VERTEX_USE,
    C_FRAGMENT_USE,
    C_VERTEX_PDS,
    C_FRAGMENT_PDS,
    C_SECONDARY_PDS,
    C_STATE_PDS,
    C_MTE,
    C_TA
};
static void section(struct sgx535_depth_clear_packet *p, uint32_t id, uint32_t kind, uint32_t role,
                    uint32_t offset, uint32_t alignment, const uint32_t *words, uint32_t count)
{
    uint32_t i, cursor = p->byte_count;
    p->sections[id] =
        (struct sgx535_task_packet_section){kind, cursor, count * 4u, role, offset, alignment};
    for (i = 0; i < count; i++)
        st32(p->bytes + cursor + i * 4u, words[i]);
    p->byte_count += count * 4u;
    if (p->requirements[role].minimum_bytes < offset + count * 4u)
        p->requirements[role].minimum_bytes = offset + count * 4u;
    if (p->requirements[role].alignment < alignment)
        p->requirements[role].alignment = alignment;
    p->requirements[role].role = role;
    p->requirements[role].access = SGX535_TASK_ACCESS_READ;
}
static enum sgx535_depth_status construct(const struct sgx535_depth_request *r,
                                          struct sgx535_depth_clear_packet *p)
{
    struct sgx535_vertex_use_projection vertex;
    struct sgx535_vertex_pds_program vpds;
    struct sgx535_vertex_dma_plan dma;
    uint32_t vertices[16] = {0}, fs[2], fpds[14] = {0}, spds[15] = {0};
    static const uint32_t indices[3] = {0x00010000u, 0x00030002u, 0x00010002u};
    static const uint32_t state[11] = {0x54c5, 0x01e00100, 0x0e000000, 0, 3u << 16, 12u << 24, 0,
                                       0,      0x04001000, 0x00010000, 0};
    static const uint32_t ta[7] = {0x40000000, 0x0c02a203, 0x81400006, 0, 0, 0, 0x02000103};
    static const uint32_t secondary[1] = {0xaf000000u};
    /* In enum clear_section's order. */
    static const struct {
        uint32_t kind, role, offset, alignment, count;
    } layout[SGX535_DEPTH_CLEAR_SECTIONS] = {
        {SGX535_PACKET_VERTICES, SGX535_TASK_VERTEX_DATA, 256, 16, 16},
        {SGX535_PACKET_INDICES, SGX535_TASK_VERTEX_DATA, 320, 2, 3},
        {SGX535_PACKET_VERTEX_USE, SGX535_TASK_USE_VERTEX, 128, 32, 4},
        {SGX535_PACKET_FRAGMENT_USE, SGX535_TASK_USE_FRAGMENT, 128, 32, 2},
        {SGX535_PACKET_VERTEX_PDS, SGX535_TASK_PDS, 1024, 32, 16},
        {SGX535_PACKET_FRAGMENT_PDS, SGX535_TASK_PDS, 1088, 32, 14},
        {SGX535_PACKET_SECONDARY_PDS, SGX535_TASK_PDS, 1152, 32, 1},
        {SGX535_PACKET_STATE_PDS, SGX535_TASK_PDS, 1184, 32, 15},
        {SGX535_PACKET_MTE_STATE, SGX535_TASK_PDS, 1248, 16, 11},
        {SGX535_PACKET_TA_STREAM, SGX535_TASK_PDS, 1296, 16, 7}};
    uint32_t i, x, y;
    const struct sgx535_packet_relocs rl = {p->relocations, &p->relocation_count};
    const uint32_t *const words[SGX535_DEPTH_CLEAR_SECTIONS] = {
        vertices, indices, vertex.words, fs, vpds.words, fpds, secondary, spds, state, ta};
    memset(p, 0, sizeof(*p));
    if (sgx535_depth_prepare(r, &p->depth) != SGX535_DEPTH_OK || r->preserve_after != 1 ||
        sgx535_vertex_use_project(4, &vertex) != SGX535_VERTEX_USE_OK ||
        sgx535_vertex_pds_project(4, 4, &vpds) != SGX535_VERTEX_DMA_OK ||
        sgx535_vertex_dma_build(11, &dma) != SGX535_VERTEX_DMA_OK || dma.transfer_count != 1)
        return SGX535_DEPTH_INVALID;
    x = uint_f32(r->width);
    y = uint_f32(r->height);
    vertices[4] = vertices[12] = x;
    vertices[9] = vertices[13] = y;
    for (i = 0; i < 4; i++) {
        vertices[i * 4u + 2u] = 0x3f800000u;
        vertices[i * 4u + 3u] = 0x3f800000u;
    }
    sgx535_limm_compose(1, 0, 0xff00ff00u, 1, fs);
    fpds[8] = 0x20;
    fpds[12] = 0x07000345;
    fpds[13] = 0xaf000000u;
    spds[1] = dma.transfers[0].descriptor_word;
    spds[2] = 0x00200000;
    spds[12] = 0x07030223;
    spds[13] = 0x07042345;
    spds[14] = 0xaf000000u;
    p->version = SGX535_DEPTH_CLEAR_VERSION;
    p->section_count = SGX535_DEPTH_CLEAR_SECTIONS;
    for (i = 0; i < SGX535_DEPTH_CLEAR_SECTIONS; i++)
        section(p, i, layout[i].kind, layout[i].role, layout[i].offset, layout[i].alignment,
                words[i], layout[i].count);
    sgx535_packet_word_address(rl, C_VERTEX_PDS, 0, SGX535_TASK_VERTEX_DATA, 256, 64, 16);
    sgx535_packet_use_link(rl, C_VERTEX_PDS, 16, SGX535_TASK_USE_VERTEX, 128, 16);
    sgx535_packet_use_link(rl, C_FRAGMENT_PDS, 0, SGX535_TASK_USE_FRAGMENT, 128, 8);
    sgx535_packet_word_address(rl, C_STATE_PDS, 0, SGX535_TASK_PDS, 1248, 44, 16);
    sgx535_packet_pds_address(rl, C_MTE, 12, 1152, 4, 0xffffffu);
    sgx535_packet_pds_address(rl, C_MTE, 20, 1088, 56, 0xffffffu);
    sgx535_packet_pds_address(rl, C_TA, 0, 1184, 60, 0xfffffffu);
    sgx535_packet_word_address(rl, C_TA, 12, SGX535_TASK_VERTEX_DATA, 320, 12, 2);
    sgx535_packet_pds_address(rl, C_TA, 20, 1024, 64, 0xfffffffu);
    return SGX535_DEPTH_OK;
}
static int arguments(const struct sgx535_depth_request *r, const void *p,
                     struct sgx535_depth_clear_workspace *w)
{
    return r && p && w && !overlap(r, sizeof(*r), p, sizeof(struct sgx535_depth_clear_packet)) &&
           !overlap(r, sizeof(*r), w, sizeof(*w)) &&
           !overlap(p, sizeof(struct sgx535_depth_clear_packet), w, sizeof(*w));
}
enum sgx535_depth_status sgx535_depth_clear_build(const struct sgx535_depth_request *r,
                                                  struct sgx535_depth_clear_packet *out,
                                                  struct sgx535_depth_clear_workspace *w)
{
    enum sgx535_depth_status status;
    if (!arguments(r, out, w))
        return SGX535_DEPTH_INVALID;
    status = construct(r, &w->result);
    if (status == SGX535_DEPTH_OK)
        memcpy(out, &w->result, sizeof(*out));
    return status;
}
