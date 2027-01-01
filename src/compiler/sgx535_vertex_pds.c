// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_vertex_pds.h"
#include "sgx535_pds_words.h"
#include <string.h>

enum sgx535_vertex_dma_status sgx535_vertex_pds_project(uint32_t input_words, uint32_t stride_words,
                                                        struct sgx535_vertex_pds_program *out)
{
    struct sgx535_vertex_pds_program p = {0};
    struct sgx535_vertex_dma_plan dma;
    uint32_t code = 12;
    if (!out)
        return SGX535_VERTEX_DMA_INVALID;
    if (stride_words != input_words ||
        sgx535_vertex_dma_build(SGX_USE_SGX535, input_words, SGX535_VERTEX_DMA_PACKET, &dma) !=
            SGX535_VERTEX_DMA_OK)
        return SGX535_VERTEX_DMA_RANGE;
    /* DS0: each transfer's source address and descriptor, then DOUTU0 and 1; DS1: the stride, then
     * DOUTU2 */
    p.data_words = code;
    p.dma_count = dma.transfer_count;
    for (uint32_t k = 0; k < dma.transfer_count; k++)
        p.words[sgx535_pds_data(0, 2u * k + 1u)] = dma.transfers[k].descriptor_word;
    p.words[sgx535_pds_data(0, 4)] = SGX535_PDS_TASK_WAITS_DMA;
    p.words[sgx535_pds_data(1, 0)] = stride_words * 4u;
    p.words[code++] = sgx535_pds_vertex_offset(SGX535_PDS_TEMPORARIES, 0);
    for (uint32_t k = 0; k < dma.transfer_count; k++)
        p.words[code++] = sgx535_pds_dma_at_offset(k, SGX535_PDS_TEMPORARIES);
    p.words[code++] = sgx535_pds_vertex_task(2, 1);
    p.words[code++] = SGX535_PDS_HALT;
    p.word_count = code;
    *out = p;
    return SGX535_VERTEX_DMA_OK;
}

void sgx535_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3])
{
    task[0] = link | SGX535_PDS_TASK_WAITS_DMA;
    task[1] = temps << 27 | (per_instance ? UINT32_C(0x04000000) : 0u);
    task[2] = temps >> 5;
}
void sgx545_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3])
{
    task[0] = link | sgx545_pds_task_temps(temps);
    task[1] = per_instance ? SGX545_PDS_TASK_SERIAL : 0u;
    task[2] = 0;
}

static uint32_t ds0(enum sgx_use_core core, uint32_t d)
{
    return sgx_pds_data(core, 0, d);
}
static uint32_t ds1(enum sgx_use_core core, uint32_t d)
{
    return sgx_pds_data(core, 1, d);
}
/* The data words up to the later of the words FIRST and SECOND, in fours. */
static uint32_t data_words(uint32_t first, uint32_t second)
{
    return ((first > second ? first : second) + 4u) & ~3u;
}
enum sgx535_vertex_status sgx535_vertex_pds_build(enum sgx_use_core core,
                                                  const struct sgx535_vertex_pds_layout *in,
                                                  struct sgx535_vertex_pds *out)
{
    uint32_t stride[SGX535_VERTEX_PDS_STRIDES], slot[SGX535_VERTEX_PDS_ELEMENTS];
    uint32_t strides = 0, e, n, code;
    if (!in || !out || !in->element_count || in->element_count > SGX535_VERTEX_PDS_ELEMENTS)
        return SGX535_VERTEX_INVALID;
    n = in->element_count;
    for (e = 0; e < n; e++) {
        const struct sgx535_vertex_pds_element *x = &in->element[e];
        uint32_t k;
        if (!x->dwords || x->dwords > 16u || (x->primary & 3u) ||
            x->primary > SGX535_VERTEX_ATTRIBUTES - ((x->dwords + 3u) & ~3u) ||
            x->stride > 0xffffu || (x->stride & 3u))
            return SGX535_VERTEX_RANGE;
        slot[e] = UINT32_MAX;
        if (!x->stride)
            continue;
        for (k = 0; k < strides && stride[k] != x->stride; k++) {
        }
        if (k == strides) {
            if (strides == SGX535_VERTEX_PDS_STRIDES)
                return SGX535_VERTEX_UNSUPPORTED;
            stride[strides++] = x->stride;
        }
        slot[e] = k;
    }
    /* DS0: each element's source address and descriptor, then DOUTU0/1; DS1: the strides, then
     * DOUTU2. */
    const uint32_t task_at = ds0(core, 2u * n), last_at = ds1(core, strides);
    code = data_words(task_at + 1u, last_at);
    out->data_words = code;
    memset(out->words, 0, code * 4u);
    for (e = 0; e < n; e++) {
        const uint32_t at = ds0(core, 2u * e);
        out->source_word[e] = at;
        out->words[at + 1u] = sgx535_vertex_dma_descriptor(
            core, in->element[e].primary, 1, in->element[e].dwords, SGX535_VERTEX_DMA_DRAW);
    }
    out->words[task_at] = in->task[0];
    out->words[task_at + 1u] = in->task[1];
    out->words[last_at] = in->task[2];
    /* stride K's offset in ds1[50 + 2K] */
    for (e = 0; e < strides; e++) {
        out->words[ds1(core, e)] = stride[e];
        out->words[code++] = sgx535_pds_vertex_offset(50u + 2u * e, e);
    }
    for (e = 0; e < n; e++)
        out->words[code++] = slot[e] == UINT32_MAX
                                 ? sgx535_pds_dma(e)
                                 : sgx535_pds_dma_at_offset(e, 50u + 2u * slot[e]);
    out->words[code++] = sgx535_pds_vertex_task(n, strides);
    out->words[code++] = SGX535_PDS_HALT;
    out->word_count = code;
    return SGX535_VERTEX_OK;
}

enum sgx535_vertex_status sgx535_vertex_secondary_build(enum sgx_use_core core, uint32_t dwords,
                                                        const uint32_t task[3],
                                                        struct sgx535_vertex_secondary *out)
{
    struct sgx535_vertex_dma_plan dma;
    uint32_t transfers = 0, code;
    if (!task || !out || dwords > SGX535_VERTEX_CONSTANTS ||
        (!dwords && !sgx_pds_target[core].no_constants))
        return SGX535_VERTEX_INVALID;
    if (dwords) {
        sgx535_vertex_dma_build(core, dwords, SGX535_VERTEX_DMA_DRAW, &dma);
        transfers = dma.transfer_count;
    }
    /* DS0: each transfer's source address and descriptor, then DOUTU0/1; DS1: DOUTU2. DS0's three
     * pairs lie at equal distances on both cores. */
    const uint32_t pair = ds0(core, 2), task_at = transfers * pair, last_at = ds1(core, 0);
    code = data_words(task_at + 1u, last_at);
    memset(out->words, 0, code * 4u);
    out->data_words = code;
    out->transfer_count = transfers;
    out->source_word[0] = 0;
    out->source_word[1] = pair;
    for (uint32_t t = 0; t < transfers; t++) {
        out->words[t * pair + 1u] = dma.transfers[t].descriptor_word;
        out->source_offset[t] = dma.transfers[t].source_byte_offset;
        out->words[code++] = sgx535_pds_dma(t);
    }
    out->words[task_at] = task[0];
    out->words[task_at + 1u] = task[1];
    out->words[last_at] = task[2];
    out->words[code++] = sgx535_pds_task(transfers, 0);
    out->words[code++] = SGX535_PDS_HALT;
    out->word_count = code;
    return SGX535_VERTEX_OK;
}
