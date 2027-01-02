// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx_mte_state.h"
#include "sgx_use_encode.h"
#include "sgx_vertex_use.h"

#include <string.h>

const uint8_t sgx_mte_group_start[SGX_MTE_GROUPS + 1] = {0,  1,  2,  3,  4,  5,  6,  9, 11,
                                                         17, 18, 19, 20, 21, 22, 23, 24};

void sgx_mte_set(struct sgx_mte_state *s, enum sgx_mte_group g, const uint32_t *value)
{
    if (!s || !value || (unsigned)g >= SGX_MTE_GROUPS)
        return;
    memcpy(s->words + sgx_mte_group_offset(g), value, sgx_mte_group_size(g) * sizeof(uint32_t));
    s->present |= 1u << g;
}

uint32_t sgx_mte_record(const struct sgx_mte_state *s, uint32_t mask,
                        uint32_t words[SGX_MTE_STATE_WORDS])
{
    uint32_t n = 1;
    if (!s || !words)
        return 0;
    words[0] = mask & s->present;
    for (uint32_t left = words[0]; left; left &= left - 1u) {
        const unsigned g = (unsigned)__builtin_ctz(left);
        for (unsigned i = sgx_mte_group_start[g]; i < sgx_mte_group_start[g + 1]; i++)
            words[n++] = s->words[i];
    }
    return words[0] ? n : 0;
}

bool sgx535_mte_emit_program(uint32_t count, uint32_t words[4])
{
    const struct sgx_use_instruction emit = {
        .opcode = SGX_USE_EMITST, .end = 1, .immediate = count};
    struct sgx_vertex_use_projection move;
    if (!words || sgx_vertex_use_project(SGX_USE_SGX535, count, &move) != SGX_VERTEX_USE_OK ||
        move.instruction_count != 2 || sgx_use_encode(&emit, &words[2]) != SGX_USE_OK)
        return false;
    memcpy(words, move.words, 2u * sizeof(uint32_t));
    return true;
}
