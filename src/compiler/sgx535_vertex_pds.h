// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_VERTEX_PDS_H
#define SGX535_VERTEX_PDS_H
#include "sgx535_vertex_dma.h"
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
#endif
