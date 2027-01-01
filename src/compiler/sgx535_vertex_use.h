// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_VERTEX_USE_H
#define SGX535_VERTEX_USE_H
#include <stdint.h>

/* Output register numbers are seven bits. */
#define SGX535_VERTEX_USE_MAX_WORDS 128u
#define SGX535_VERTEX_USE_MAX_INSTRUCTIONS 12u
enum sgx535_vertex_use_status {
    SGX535_VERTEX_USE_OK,
    SGX535_VERTEX_USE_INVALID,
    SGX535_VERTEX_USE_RANGE
};
struct sgx535_vertex_use_projection {
    uint32_t input_words;
    uint32_t instruction_count;
    uint32_t words[2u * SGX535_VERTEX_USE_MAX_INSTRUCTIONS];
};
/* CORE's vertex USE program that copies PA0 up to the outputs, 16 dwords an instruction, and ends
 * with its emit. OUT is unchanged on refusal. */
enum sgx535_vertex_use_status sgx535_vertex_use_project(uint8_t core, uint32_t input_words,
                                                        struct sgx535_vertex_use_projection *out);
#endif
