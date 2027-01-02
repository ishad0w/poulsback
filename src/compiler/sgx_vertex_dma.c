// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx_vertex_dma.h"
#include "sgx_pds_words.h"
#include <stdbool.h>

uint32_t sgx_vertex_dma_descriptor(enum sgx_use_core core, uint32_t first, uint32_t lines,
                                   uint32_t columns, enum sgx_vertex_dma_form form)
{
    const bool stride = lines > 1u || form == SGX_VERTEX_DMA_PACKET;
    return (stride ? (columns - 1u) << sgx_pds_target[core].line_distance : 0u) | first << 8 |
           (lines - 1u) << 4 | (columns - 1u);
}

enum sgx_vertex_dma_status sgx_vertex_dma_build(enum sgx_use_core core, uint32_t input_words,
                                                enum sgx_vertex_dma_form form,
                                                struct sgx_vertex_dma_plan *out)
{
    uint32_t columns, rows = 0, prefix, tail;
    if (!out)
        return SGX_VERTEX_DMA_INVALID;
    if (!input_words || input_words > SGX_VERTEX_DMA_MAX_WORDS)
        return SGX_VERTEX_DMA_RANGE;
    if (input_words <= 16u) {
        columns = input_words;
        rows = 1;
    } else {
        /* The largest divisor: a smaller one only raises a quotient already over sixteen. */
        for (columns = form == SGX_VERTEX_DMA_PACKET ? 15u : 16u; columns > 1u; columns--) {
            if (!(input_words % columns)) {
                rows = input_words / columns;
                if (rows > 16u)
                    rows = 0;
                break;
            }
        }
    }
    if (!rows) {
        columns = 16;
        rows = input_words / columns;
    }
    prefix = rows * columns;
    tail = input_words - prefix;
    *out =
        (struct sgx_vertex_dma_plan){.input_words = input_words,
                                     .transfer_count = tail ? 2u : 1u,
                                     .transfers[0] = {.word_count = prefix,
                                                      .descriptor_word = sgx_vertex_dma_descriptor(
                                                          core, 0, rows, columns, form)}};
    if (tail)
        out->transfers[1] = (struct sgx_vertex_dma_transfer){
            .source_byte_offset = prefix * 4u,
            .preceding_words = prefix,
            .word_count = tail,
            .descriptor_word = sgx_vertex_dma_descriptor(core, prefix, 1, tail, form)};
    if (form == SGX_VERTEX_DMA_PACKET)
        out->transfers[out->transfer_count - 1u].descriptor_word |= UINT32_C(0x80000000);
    return SGX_VERTEX_DMA_OK;
}
