// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The PDS programs of the vertex side (docs/internals/compiler/vertex.md). The vertex PDS: one
 * DMA per element into PA, from a source address plus vertex index × stride, then the USE task. The
 * SECONDARY PDS loads a draw's constants. */
#ifndef SGX535_VERTEX_PDS_H
#define SGX535_VERTEX_PDS_H
#include "sgx535_vertex.h"
#include "sgx535_vertex_dma.h"
#include <stdbool.h>
#include <stdint.h>
#define SGX535_VERTEX_PDS_WORDS 17u
struct sgx535_vertex_pds_program {
    uint32_t data_words, word_count, dma_count;
    uint32_t words[SGX535_VERTEX_PDS_WORDS];
};
/* A vertex PDS program for tightly packed input: data word 8 holds the stride in bytes, so
 * stride_words must equal input_words. The source addresses stay zero, for the caller to relocate,
 * and task word 4 holds only its fixed bits (0x200000). The output is unchanged on refusal. */
enum sgx535_vertex_dma_status sgx535_vertex_pds_project(uint32_t input_words, uint32_t stride_words,
                                                        struct sgx535_vertex_pds_program *);

/* The USE task words of a vertex program whose DOUTU0 address fields are LINK
 * (sgx535_pds_use_link.c). The task waits for the PDS DMA (bit 21). */
void sgx535_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3]);
/* The SGX545's: LINK is the code bank and the address over it. */
void sgx545_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3]);

#define SGX535_VERTEX_PDS_ELEMENTS 8u
#define SGX535_VERTEX_PDS_STRIDES 4u
#define SGX535_VERTEX_PDS_MAX_WORDS 64u
struct sgx535_vertex_pds_element {
    uint32_t primary; /* first PA register, a multiple of four */
    uint32_t dwords;  /* 1..16, reserving whole vec4 PA slots */
    uint32_t stride;  /* bytes; 0: every vertex reads the same dwords */
};
struct sgx535_vertex_pds_layout {
    uint32_t element_count;
    struct sgx535_vertex_pds_element element[SGX535_VERTEX_PDS_ELEMENTS];
    uint32_t task[3];
};
struct sgx535_vertex_pds {
    uint32_t data_words, word_count; /* data first, then code */
    uint32_t words[SGX535_VERTEX_PDS_MAX_WORDS];
    uint32_t source_word[SGX535_VERTEX_PDS_ELEMENTS]; /* where each element's source address goes */
};
enum sgx535_vertex_status sgx535_vertex_pds_build(enum sgx_use_core core,
                                                  const struct sgx535_vertex_pds_layout *,
                                                  struct sgx535_vertex_pds *out);

/* DWORDS (to SGX535_VERTEX_CONSTANTS) from a constant block into sa0 and up, then the USE task TASK.
 * None are for the SGX545 alone, which has a program start a task without constants too. */
#define SGX535_VERTEX_SECONDARY_MAX_WORDS 24u
struct sgx535_vertex_secondary {
    uint32_t data_words, word_count;
    uint32_t words[SGX535_VERTEX_SECONDARY_MAX_WORDS];
    uint32_t transfer_count, source_word[2], source_offset[2];
};
enum sgx535_vertex_status sgx535_vertex_secondary_build(enum sgx_use_core core, uint32_t dwords,
                                                        const uint32_t task[3],
                                                        struct sgx535_vertex_secondary *out);
#endif
