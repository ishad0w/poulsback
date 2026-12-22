// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_VERTEX_DMA_H
#define SGX535_VERTEX_DMA_H
#include <stdint.h>

/* This driver's choice, not a hardware limit. */
#define SGX535_VERTEX_DMA_MAX_WORDS 256u
enum sgx535_vertex_dma_status {
    SGX535_VERTEX_DMA_OK,
    SGX535_VERTEX_DMA_INVALID,
    SGX535_VERTEX_DMA_RANGE
};
struct sgx535_vertex_dma_transfer {
    uint32_t source_byte_offset;
    uint32_t preceding_words;
    uint32_t word_count;
    uint32_t descriptor_word;
};
struct sgx535_vertex_dma_plan {
    uint32_t input_words;
    uint32_t transfer_count;
    struct sgx535_vertex_dma_transfer transfers[2];
};
/* The PDS DMA descriptors that load INPUT_WORDS dwords, in lines of at most 16 by 16, into one or
 * two transfers. Source offsets are relative to the input object; the caller adds its address. OUT
 * is unchanged on refusal. */
enum sgx535_vertex_dma_status sgx535_vertex_dma_build(uint32_t input_words,
                                                      struct sgx535_vertex_dma_plan *out);
#endif
