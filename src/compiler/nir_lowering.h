// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_LOWERING_H
#define NIR_LOWERING_H

#include "nir.h"
#include "nir_builder.h"

/* Forms neither backend has an instruction for, one X(field) per NIR option. */
#define SGX535_NIR_LOWERING(X)                                                                     \
    X(lower_fdiv)                                                                                  \
    X(lower_flrp32)                                                                                \
    X(lower_fpow)                                                                                  \
    X(lower_fsat)                                                                                  \
    X(lower_fsqrt)                                                                                 \
    X(lower_fmod)                                                                                  \
    X(lower_fround_even)                                                                           \
    X(lower_fdph)                                                                                  \
    X(lower_isign)                                                                                 \
    X(lower_bitops)

/* The vertex adapter has its own form of the added one, from clamps. The state tracker's fragment
 * options (poulsback_nir.c) take this set too, so that its passes run on the forms the backend
 * reads. A floor or ceil stays one, of one instruction: NIR's x - fract(x) takes two, and may
 * be no whole number once a pass regroups it with a sum behind it. So does a trunc, which the
 * passes then drop from what is whole already (truncations, fs_nir.c). */
#define SGX535_NIR_FRAGMENT_LOWERING(X)                                                            \
    SGX535_NIR_LOWERING(X)                                                                         \
    X(lower_fsign)

/* sin X, or cos X as sin(X + pi/2): U = 2 pi fract(X / 2 pi + 1/2, or 3/4) - pi, then U P(U^2) with
 * P of degree 5 fitted to sin on [-pi, pi]; within 1e-6 there and 2e-6 for |X| up to 20. */
static inline bool sgx535_nir_lower_sincos(nir_builder *b, nir_alu_instr *alu, void *data)
{
    static const uint32_t k[] = {0x3f7ffff9u, 0xbe2aaa5fu, 0x3c0884a8u,
                                 0xb94fb5c1u, 0x36352f1cu, 0xb2aef45du};
    nir_def *u, *u2, *p;
    (void)data;
    if (alu->op != nir_op_fsin && alu->op != nir_op_fcos)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    /* 1 / 2 pi, 3/4 or 1/2, 2 pi and -pi as F32 bits */
    u = nir_ffma(b, nir_ssa_for_alu_src(b, alu, 0), nir_imm_int(b, 0x3e22f983),
                 nir_imm_int(b, alu->op == nir_op_fcos ? 0x3f400000 : 0x3f000000));
    u = nir_ffma(b, nir_ffract(b, u), nir_imm_int(b, 0x40c90fdb),
                 nir_imm_int(b, (int32_t)0xc0490fdbu));
    u2 = nir_fmul(b, u, u);
    p = nir_imm_int(b, (int32_t)k[5]);
    for (unsigned i = 5; i-- > 0;)
        p = nir_ffma(b, u2, p, nir_imm_int(b, (int32_t)k[i]));
    nir_def_replace(&alu->def, nir_fmul(b, u, p));
    return true;
}

/* An integer division, exact below 2^24 in magnitude while FRCP's relative error is at most about
 * 2^-12 (docs/internals/compiler/vertex.md#integer-division). nir_lower_int_to_float's own form,
 * ftrunc(x * frcp(y)), is a step low where the reciprocal rounds under an exact quotient, so this
 * runs before it. A zero divisor gives 0, as in NIR. */
static inline bool sgx535_nir_lower_idiv(nir_builder *b, nir_alu_instr *alu, void *data)
{
    nir_def *x, *y, *divisor, *rcp, *quotient, *q, *r, *up, *down, *zero, *one;
    (void)data;
    if (alu->op != nir_op_idiv || alu->def.bit_size != 32)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    b->fp_math_ctrl = nir_fp_exact; /* no regrouping: the steps rely on the rounding */
    zero = nir_imm_float(b, 0.0f);
    one = nir_imm_float(b, 1.0f);
    x = nir_i2f32(b, nir_ssa_for_alu_src(b, alu, 0));
    y = nir_i2f32(b, nir_ssa_for_alu_src(b, alu, 1));
    divisor = y;
    rcp = nir_frcp(b, y);
    rcp = nir_fmul(b, rcp, nir_ffma(b, nir_fneg(b, y), rcp, nir_imm_float(b, 2.0f)));
    quotient = nir_fmul(b, x, rcp);
    q = nir_ffloor(b, nir_fabs(b, quotient));
    x = nir_fabs(b, x);
    y = nir_fabs(b, y);
    r = nir_ffma(b, nir_fneg(b, q), y, x);
    up = nir_fadd(b, r, nir_fadd(b, one, nir_fneg(b, y))); /* r - |y| + 1 */
    up = nir_fmin(b, nir_fmax(b, up, zero), one);
    down = nir_fmin(b, nir_fmax(b, nir_fneg(b, r), zero), one);
    q = nir_fadd(b, q, nir_fadd(b, up, nir_fneg(b, down)));
    q = nir_bcsel(b, nir_feq(b, divisor, zero), zero, nir_fmul(b, nir_fsign(b, quotient), q));
    /* nir_lower_int_to_float makes the f2i32 of a floor a move, as q is whole already */
    nir_def_replace(&alu->def, nir_f2i32(b, nir_ffloor(b, q)));
    return true;
}

/* The units whose reads are a rectangle texture's. The state tracker has made those 2D ones and
 * divided their coordinates by the texture's size, which no other read asks for. */
static inline uint32_t sgx535_nir_rectangles(const nir_shader *s)
{
    uint32_t units = 0;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        const nir_tex_instr *t = instr->type == nir_instr_type_tex ? nir_instr_as_tex(instr) : NULL;
        if (t && t->texture_index < 32u &&
            (t->op == nir_texop_txs || t->sampler_dim == GLSL_SAMPLER_DIM_RECT))
            units |= 1u << t->texture_index;
    }
    return units;
}

/* Goes ahead of nir_lower_tex, which makes the level of a read with gradients of its own from them
 * and the texture's size, and raises it to the least one given here: gradients of zero make log2(0).
 * A rectangle texture's gradients are in texels already, so RECTANGLES' reads (a unit mask) get
 * their level here. */
static inline bool sgx535_nir_gradient_level(nir_builder *b, nir_tex_instr *t, void *rectangles)
{
    nir_def *dx, *dy, *least, *level;
    if (t->op != nir_texop_txd || nir_tex_instr_src_index(t, nir_tex_src_min_lod) >= 0)
        return false;
    b->cursor = nir_before_instr(&t->instr);
    least = nir_imm_float(b, -30.0f);
    if (t->texture_index >= 32u || !(*(const uint32_t *)rectangles >> t->texture_index & 1u)) {
        nir_tex_instr_add_src(t, nir_tex_src_min_lod, least);
        return true;
    }
    dx = nir_steal_tex_src(t, nir_tex_src_ddx);
    dy = nir_steal_tex_src(t, nir_tex_src_ddy);
    level = nir_flog2(b, nir_fmax(b, nir_fdot(b, dx, dx), nir_fdot(b, dy, dy)));
    level = nir_fmax(b, nir_fmul_imm(b, level, 0.5), least);
    nir_tex_instr_add_src(t, nir_tex_src_lod, level);
    t->op = nir_texop_txl;
    return true;
}

#endif
