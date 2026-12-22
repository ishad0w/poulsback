// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_SIGN_BITS_H
#define NIR_SIGN_BITS_H

#include "nir.h"
#include "nir_builder.h"

/* The mask of an iand with a constant, else 0; OTHER is the source beside it. */
static inline uint32_t sgx535_nir_sign_mask(nir_alu_instr *m, unsigned *other)
{
    if (!m || m->op != nir_op_iand || m->def.bit_size != 32)
        return 0;
    for (unsigned j = 0; j < 2; j++)
        if (nir_src_is_const(m->src[j].src)) {
            *other = 1u - j;
            return (uint32_t)nir_src_comp_as_uint(m->src[j].src, m->src[j].swizzle[0]);
        }
    return 0;
}
/* NIR's sign-bit idioms (asin's and atan's copysign) as float ops, which lose the sign of a zero
 * x. */
static inline bool sgx535_nir_lower_sign_bits(nir_builder *b, nir_alu_instr *alu, void *data)
{
    nir_def *r;
    unsigned o0 = 0, o1 = 0;
    (void)data;
    if (alu->def.bit_size != 32 || alu->def.num_components != 1)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    if (alu->op == nir_op_ior) {
        nir_alu_instr *a0 = nir_src_as_alu(alu->src[0].src), *a1 = nir_src_as_alu(alu->src[1].src);
        uint32_t m0 = sgx535_nir_sign_mask(a0, &o0), m1 = sgx535_nir_sign_mask(a1, &o1);
        nir_alu_instr *sign, *magnitude;
        unsigned os, om;
        nir_def *x, *y;
        if (m0 == 0x80000000u)
            sign = a0, os = o0, magnitude = a1, om = o1;
        else if (m1 == 0x80000000u)
            sign = a1, os = o1, magnitude = a0, om = o0;
        else
            return false;
        /* iand(y, 0x7fffffff), or the fabs(y) opt_algebraic makes of it */
        if (magnitude && magnitude->op == nir_op_fabs)
            om = 0;
        else if (sgx535_nir_sign_mask(magnitude, &om) != 0x7fffffffu)
            return false;
        x = nir_mov_alu(b, sign->src[os], 1), y = nir_mov_alu(b, magnitude->src[om], 1);
        r = nir_bcsel(b, nir_flt(b, x, nir_imm_float(b, 0.0f)), nir_fneg(b, nir_fabs(b, y)),
                      nir_fabs(b, y));
    } else if (sgx535_nir_sign_mask(alu, &o0) == 0x7fffffffu) {
        r = nir_fabs(b, nir_mov_alu(b, alu->src[o0], 1));
    } else
        return false;
    nir_def_replace(&alu->def, r);
    return true;
}

#endif
