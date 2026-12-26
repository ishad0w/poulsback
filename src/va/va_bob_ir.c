// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "va_bob.h"

#include "sgx535_render.h"
#include <string.h>

static uint16_t append(struct sgx535_render_ir *ir, struct sgx535_fs_instruction in)
{
    const uint16_t value = (uint16_t)ir->count++;
    ir->instruction[value] = in;
    return value;
}

/* (a + b + 1) >> 1 of two bytes read as a / 255 and b / 255. x = (a + b) * 127.5 + 0.515625 is 2^-6
 * above an integer (odd sum) or above an integer plus one half (even sum), a margin float error
 * does not reach, so x minus its fraction is the rounded-up mean k, and k / 255 packs to k. Packing
 * a plain (a + b) / 2 would round an odd sum's half to even. */
static uint16_t mean(struct sgx535_render_ir *ir, uint16_t a, uint16_t b, const uint16_t c[3])
{
    const uint16_t sum =
        append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_ADD, .src = {a, b}});
    const uint16_t x =
        append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_MAD, .src = {sum, c[0], c[1]}});
    const uint16_t fraction =
        append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_FRACT, .src = {x}});
    const uint16_t k =
        append(ir, (struct sgx535_fs_instruction){
                       .op = SGX535_FS_ADD, .mod = {0, SGX535_USE_NEG}, .src = {x, fraction}});
    return append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_MUL, .src = {k, c[2]}});
}

const struct sgx535_fs_epilogue_key pb_va_epilogue = {.target = SGX535_FS_TARGET_RGB8,
                                                      .colormask = 15,
                                                      .rounding = SGX535_FS_ROUND_TERMS,
                                                      .rgb_src = SGX535_FS_ONE,
                                                      .alpha_src = SGX535_FS_ONE,
                                                      .rgb_dst = SGX535_FS_ZERO,
                                                      .alpha_dst = SGX535_FS_ZERO};

int pb_va_bob_ir(bool chroma, struct sgx535_render_ir *out)
{
    struct sgx535_render_ir ir;
    uint16_t texel[2], value[4];
    if (!out)
        return SGX535_FS_ERR_ARGUMENT;
    memset(&ir, 0, sizeof(ir));
    for (unsigned s = 0; s < 2; s++) {
        const uint16_t c[2] = {
            append(&ir,
                   (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT, .index = (uint16_t)s}),
            append(&ir, (struct sgx535_fs_instruction){
                            .op = SGX535_FS_INPUT, .index = (uint16_t)s, .comp = 1})};
        ir.key.varying[s].components = 2;
        ir.key.sampler[s].result = chroma ? SGX535_FS_RESULT_U88 : SGX535_FS_RESULT_U8;
        texel[s] = append(
            &ir, (struct sgx535_fs_instruction){
                     .op = SGX535_FS_TEX, .index = (uint16_t)s, .dim = 2, .src = {c[0], c[1]}});
    }
    /* 127.5, 0.515625 and 1 / 255 for mean(); 0 and 1 for the channels it leaves. */
    static const uint32_t bits[5] = {0x42ff0000u, 0x3f040000u, 0x3b808081u, 0u, 0x3f800000u};
    uint16_t k[5];
    for (unsigned i = 0; i < 5; i++)
        k[i] = append(&ir, (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = bits[i]});
    value[0] = value[1] = value[2] = k[3];
    value[3] = k[4];
    for (unsigned channel = 0; channel < (chroma ? 2u : 1u); channel++) {
        uint16_t tap[2];
        for (unsigned s = 0; s < 2; s++)
            tap[s] =
                append(&ir, (struct sgx535_fs_instruction){
                                .op = SGX535_FS_TEXC, .comp = (uint8_t)channel, .src = {texel[s]}});
        /* luma to R; chroma U to B, V to G */
        value[chroma ? 2u - channel : 0u] = mean(&ir, tap[0], tap[1], k);
    }
    for (unsigned c = 0; c < 4; c++)
        append(&ir, (struct sgx535_fs_instruction){
                        .op = SGX535_FS_OUTPUT, .index = (uint16_t)c, .src = {value[c]}});
    *out = ir;
    return SGX535_FS_OK;
}
