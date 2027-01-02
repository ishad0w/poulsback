// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx_vertex_use.h"
#include "sgx_use_encode.h"

enum sgx_vertex_use_status sgx_vertex_use_project(uint8_t core, uint32_t input_words,
                                                  struct sgx_vertex_use_projection *out)
{
    struct sgx_vertex_use_projection p = {.input_words = input_words};
    int refused = SGX_USE_OK;
    if (!out)
        return SGX_VERTEX_USE_INVALID;
    if (!input_words || input_words > SGX_VERTEX_USE_MAX_WORDS)
        return SGX_VERTEX_USE_RANGE;
    p.instruction_count = core < SGX_USE_CORES && sgx_use_target[core].phases;
    for (uint32_t at = 0; at < input_words; at += 16u) {
        const uint32_t left = input_words - at;
        const struct sgx_use_instruction move = {.core = core,
                                                 .opcode = SGX_USE_MOV,
                                                 .skipinv = 1,
                                                 .repeat = (uint8_t)(left < 16u ? left : 16u),
                                                 .dst = {SGX_USE_O, (uint8_t)at, 0},
                                                 .src = {[1] = {SGX_USE_PA, (uint8_t)at, 0}}};
        refused |=
            sgx_use_append(p.words, &p.instruction_count, SGX_VERTEX_USE_MAX_INSTRUCTIONS, &move);
    }
    refused |=
        sgx_use_append_emit(p.words, core, &p.instruction_count, SGX_VERTEX_USE_MAX_INSTRUCTIONS);
    if (refused)
        return SGX_VERTEX_USE_RANGE;
    *out = p;
    return SGX_VERTEX_USE_OK;
}
