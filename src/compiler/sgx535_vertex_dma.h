// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_VERTEX_DMA_H
#define SGX535_VERTEX_DMA_H
#include "sgx535_use_encode.h"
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
/* Two forms of the same transfers. DRAW is that of the frame's draws (vertex.c): lines of sixteen
 * dwords where they divide the count, no stride in a descriptor of one line, bit 31 clear. PACKET is
 * that of the self-contained packets of src/raster: lines of at most fifteen where such a divisor
 * exists, always a stride, bit 31 set in the last descriptor. No source here says what the hardware
 * makes of the difference, so each path keeps its own words. */
enum sgx535_vertex_dma_form { SGX535_VERTEX_DMA_DRAW, SGX535_VERTEX_DMA_PACKET };
/* CORE's descriptor of LINES lines of COLUMNS dwords (1 to 16 each) into the registers from FIRST,
 * without PACKET's bit 31. */
uint32_t sgx535_vertex_dma_descriptor(enum sgx_use_core core, uint32_t first, uint32_t lines,
                                      uint32_t columns, enum sgx535_vertex_dma_form form);
/* The PDS DMA descriptors that load INPUT_WORDS dwords, in lines of at most 16 by 16, into one or
 * two transfers. Source offsets are relative to the input object; the caller adds its address. OUT
 * is unchanged on refusal. */
enum sgx535_vertex_dma_status sgx535_vertex_dma_build(enum sgx_use_core core, uint32_t input_words,
                                                      enum sgx535_vertex_dma_form form,
                                                      struct sgx535_vertex_dma_plan *out);
#endif
