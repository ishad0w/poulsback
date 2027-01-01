// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_mte_state.h"
#include "sgx535_use_encode.h"
#include "sgx535_vertex_use.h"

#include <string.h>

/* In header bit order. */
static const uint8_t size[SGX535_MTE_GROUPS] = {1, 1, 1, 1, 1, 1, 3, 2, 6, 1, 1, 1, 1, 1, 1, 1};

uint32_t sgx535_mte_group_size(enum sgx535_mte_group g)
{
    return (unsigned)g < SGX535_MTE_GROUPS ? size[g] : 0;
}

uint32_t sgx535_mte_group_offset(enum sgx535_mte_group g)
{
    uint32_t at = 0;
    for (unsigned i = 0; i < (unsigned)g && i < SGX535_MTE_GROUPS; i++)
        at += size[i];
    return at;
}

void sgx535_mte_set(struct sgx535_mte_state *s, enum sgx535_mte_group g, const uint32_t *value)
{
    if (!s || !value || (unsigned)g >= SGX535_MTE_GROUPS)
        return;
    memcpy(s->words + sgx535_mte_group_offset(g), value, size[g] * sizeof(uint32_t));
    s->present |= 1u << g;
}

uint32_t sgx535_mte_record(const struct sgx535_mte_state *s, uint32_t mask,
                           uint32_t words[SGX535_MTE_STATE_WORDS])
{
    uint32_t n = 1, header = 0, at = 0;
    if (!s || !words)
        return 0;
    for (unsigned g = 0; g < SGX535_MTE_GROUPS; at += size[g], g++) {
        if (!((mask & s->present) >> g & 1u))
            continue;
        header |= 1u << g;
        memcpy(words + n, s->words + at, size[g] * sizeof(uint32_t));
        n += size[g];
    }
    words[0] = header;
    return header ? n : 0;
}

bool sgx535_mte_emit_program(uint32_t count, uint32_t words[4])
{
    const struct sgx535_use_instruction emit = {
        .opcode = SGX535_USE_EMITST, .end = 1, .immediate = count};
    struct sgx535_vertex_use_projection move;
    if (!words || sgx535_vertex_use_project(SGX_USE_SGX535, count, &move) != SGX535_VERTEX_USE_OK ||
        move.instruction_count != 2 || sgx535_use_encode(&emit, &words[2]) != SGX535_USE_OK)
        return false;
    memcpy(words, move.words, 2u * sizeof(uint32_t));
    return true;
}
