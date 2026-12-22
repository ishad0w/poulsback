// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_window_programs.h"
#include "sgx535_use_encode.h"
#include <string.h>

#define R(n) {SGX535_USE_R, n}
#define BANK(b, n) {SGX535_USE_##b, n}
/* All forms are .skipinv. A one-byte pack (PACK) takes the immediate #0 as its second source;
 * the solid program's two-byte packs (PACK2) take a second uniform there. */
#define MOV(to, b, n)                                                                              \
    {                                                                                              \
        .opcode = SGX535_USE_MOV, .skipinv = 1, .dst = R(to), .src = {[1] = BANK(b, n)}            \
    }
#define LIMM(to, value) {.opcode = SGX535_USE_LIMM, .skipinv = 1, .dst = R(to), .immediate = value}
#define MINMAX(op, to, a, b)                                                                       \
    {                                                                                              \
        .opcode = SGX535_USE_##op, .skipinv = 1, .dst = R(to), .src = {[1] = R(a), [2] = R(b)}     \
    }
#define PACK(from, byte, last)                                                                     \
    {                                                                                              \
        .opcode = SGX535_USE_PCKU8F32, .skipinv = 1, .scale = 1, .end = last,                      \
        .mask = 1u << (byte), .dst = BANK(O, 0), .src = {[1] = R(from), [2] = BANK(IMM, 0)}        \
    }

/* Channel c is r(c); r4 holds 0.0 and r5 1.0; r6 the MAX before its MIN. */
#define CLAMP(c) MINMAX(FMAX, 6, c, 4), MINMAX(FMIN, c, 6, 5)
/* by program - 1 */
static const struct sgx535_use_instruction moves[2][4] = {
    {MOV(0, PA, 2), MOV(1, PA, 1), MOV(2, PA, 0), MOV(3, PA, 3)},
    {MOV(0, PA, 0), MOV(1, PA, 1), MOV(2, PA, 2), MOV(3, PA, 3)}};
/* The solid program: SA1..SA4, which every caller has clamped to [0, 1] on the CPU, packed by two
 * two-byte packs, G and R into bytes 1 and 2, B and A into bytes 0 and 3. The task's temporary
 * count stays the colour programs'. */
#define PACK2(lanes, a, b, last)                                                                   \
    {                                                                                              \
        .opcode = SGX535_USE_PCKU8F32, .skipinv = 1, .scale = 1, .end = last, .writemask = 1,      \
        .mask = lanes, .dst = BANK(O, 0), .src = {[1] = BANK(SA, a), [2] = BANK(SA, b)}            \
    }
static const struct sgx535_use_instruction solid_packs[2] = {PACK2(6, 2, 1, 0), PACK2(9, 3, 4, 1)};
static const struct sgx535_use_instruction clamps[10] = {
    LIMM(4, 0), LIMM(5, 0x3f800000u), CLAMP(0), CLAMP(1), CLAMP(2), CLAMP(3)};
static const struct sgx535_use_instruction packs[4] = {PACK(0, 2, 0), PACK(1, 1, 0), PACK(2, 0, 0),
                                                       PACK(3, 3, 1)};

static bool append_all(uint32_t words[SGX535_WINDOW_PROGRAM_WORDS], uint32_t *count,
                       const struct sgx535_use_instruction *list, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (sgx535_use_append(words, count, SGX535_WINDOW_PROGRAM_WORDS / 2u, &list[i]) !=
            SGX535_USE_OK)
            return false;
    return true;
}

uint32_t sgx535_window_program_words(enum sgx535_window_program program,
                                     uint32_t words[SGX535_WINDOW_PROGRAM_WORDS])
{
    if (program == SGX535_WINDOW_PROGRAM_SOLID) {
        uint32_t count = 0;
        return append_all(words, &count, solid_packs, 2) ? count * 2u : 0;
    }
    const bool clamped = program != SGX535_WINDOW_PROGRAM_VARYING;
    const struct sgx535_use_instruction *source =
        moves[(clamped ? program : SGX535_WINDOW_PROGRAM_COLOUR_PRIMARY) - 1u];
    uint32_t count = 0;
    if (!append_all(words, &count, source, 4) ||
        (clamped && !append_all(words, &count, clamps, 10)) || !append_all(words, &count, packs, 4))
        return 0;
    return count * 2u;
}

bool sgx535_window_program_build(enum sgx535_window_program program, struct sgx535_window_code *out)
{
    const bool solid = program == SGX535_WINDOW_PROGRAM_SOLID;
    memset(out, 0, sizeof(*out));
    out->encoding.word_count = sgx535_window_program_words(program, out->encoding.words);
    out->encoding.temp_register_count = 7;
    out->primary_register_count = solid ? 0u : 4u;
    out->secondary_register_count = solid ? SGX535_WINDOW_SOLID_UNIFORMS + 1u : 0u;
    out->uniform_words_used[0] = solid ? 0x1eu : 0u;
    return out->encoding.word_count != 0;
}
