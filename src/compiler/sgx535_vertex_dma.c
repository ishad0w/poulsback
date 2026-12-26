// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_vertex_dma.h"
#include <stdbool.h>

uint32_t sgx535_vertex_dma_descriptor(uint32_t first, uint32_t lines, uint32_t columns,
                                      enum sgx535_vertex_dma_form form)
{
    const bool stride = lines > 1u || form == SGX535_VERTEX_DMA_PACKET;
    return (stride ? (columns - 1u) << 21 : 0u) | first << 8 | (lines - 1u) << 4 | (columns - 1u);
}

enum sgx535_vertex_dma_status sgx535_vertex_dma_build(uint32_t input_words,
                                                      enum sgx535_vertex_dma_form form,
                                                      struct sgx535_vertex_dma_plan *out)
{
    struct sgx535_vertex_dma_plan plan = {0};
    uint32_t columns, rows = 0, prefix, tail;
    if (!out)
        return SGX535_VERTEX_DMA_INVALID;
    if (!input_words || input_words > SGX535_VERTEX_DMA_MAX_WORDS)
        return SGX535_VERTEX_DMA_RANGE;
    plan.input_words = input_words;
    if (input_words <= 16u) {
        columns = input_words;
        rows = 1;
    } else {
        /* The largest divisor: a smaller one only raises a quotient already over sixteen. */
        for (columns = form == SGX535_VERTEX_DMA_PACKET ? 15u : 16u; columns > 1u; columns--) {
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
    plan.transfer_count = tail ? 2u : 1u;
    plan.transfers[0].word_count = prefix;
    plan.transfers[0].descriptor_word = sgx535_vertex_dma_descriptor(0, rows, columns, form);
    if (tail) {
        plan.transfers[1].source_byte_offset = prefix * 4u;
        plan.transfers[1].preceding_words = prefix;
        plan.transfers[1].word_count = tail;
        plan.transfers[1].descriptor_word = sgx535_vertex_dma_descriptor(prefix, 1, tail, form);
    }
    if (form == SGX535_VERTEX_DMA_PACKET)
        plan.transfers[plan.transfer_count - 1u].descriptor_word |= UINT32_C(0x80000000);
    *out = plan;
    return SGX535_VERTEX_DMA_OK;
}
