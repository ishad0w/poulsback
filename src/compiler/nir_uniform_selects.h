// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_UNIFORM_SELECTS_H
#define NIR_UNIFORM_SELECTS_H

#include "nir.h"
#include "nir_builder.h"
#include "nir_arrays.h"
#include "util/bitset.h"

/* Indexed uniform reads as selects among direct reads, for loads of UBO 0 (vertex) and of the
 * uniform space (fragment): docs/internals/compiler/vertex.md#indexed-integer-and-boolean-uniforms,
 * docs/internals/compiler/fragment.md#indexed-uniform-reads. */

/* S as MUL * BASE + ADD modulo 2^BITS, S's bit size, as NIR's integer arithmetic wraps; MUL and ADD
 * are signed residues. SINGLE: BASE is one index, not a sum of several. */
struct affine {
    nir_scalar base;
    int64_t mul, add;
    unsigned bits;
    bool single;
};
static inline struct affine affine_of(nir_scalar s)
{
    struct affine r = {s, 1, 0, s.def->bit_size, true};
    nir_op op;
    if (!nir_scalar_is_alu(s))
        return r;
    op = nir_scalar_alu_op(s);
    if (op == nir_op_ineg) {
        r = affine_of(nir_scalar_chase_alu_src(s, 0));
        r.mul = util_mask_sign_extend(-(uint64_t)r.mul, r.bits);
        r.add = util_mask_sign_extend(-(uint64_t)r.add, r.bits);
        return r;
    }
    if (op != nir_op_iadd && op != nir_op_imul && op != nir_op_ishl)
        return r;
    if (op == nir_op_iadd && !nir_scalar_is_const(nir_scalar_chase_alu_src(s, 0)) &&
        !nir_scalar_is_const(nir_scalar_chase_alu_src(s, 1))) {
        r.single = false;
        return r;
    }
    for (unsigned k = 0; k < 2u; k++) {
        const nir_scalar constant = nir_scalar_chase_alu_src(s, k),
                         value = nir_scalar_chase_alu_src(s, 1u - k);
        uint64_t n, factor;
        if (!nir_scalar_is_const(constant) || nir_scalar_is_const(value) ||
            (op == nir_op_ishl && k == 0))
            continue;
        r = affine_of(value);
        n = nir_scalar_as_uint(constant);
        /* NIR takes the shift count modulo the bit size */
        factor = op == nir_op_ishl ? UINT64_C(1) << (n & (r.bits - 1u)) : n;
        if (op == nir_op_iadd) {
            r.add = util_mask_sign_extend((uint64_t)r.add + n, r.bits);
        } else {
            r.mul = util_mask_sign_extend((uint64_t)r.mul * factor, r.bits);
            r.add = util_mask_sign_extend((uint64_t)r.add * factor, r.bits);
        }
        return r;
    }
    return r;
}

/* Sets in BITS (may be NULL) the integer and Boolean dwords of TYPE placed at WORD; returns TYPE's
 * dwords. */
static inline unsigned integer_dwords(const struct glsl_type *type, unsigned word,
                                      BITSET_WORD *bits)
{
    unsigned size = 0;
    if (glsl_type_is_array(type) || glsl_type_is_struct(type)) {
        for (unsigned k = 0; k < glsl_get_length(type); k++)
            size += integer_dwords(glsl_type_is_array(type) ? glsl_get_array_element(type)
                                                            : glsl_get_struct_field(type, k),
                                   word + size, bits);
        return size;
    }
    size = glsl_count_dword_slots(type, false);
    if (bits &&
        (glsl_get_base_type(type) == GLSL_TYPE_INT || glsl_get_base_type(type) == GLSL_TYPE_UINT ||
         glsl_get_base_type(type) == GLSL_TYPE_BOOL))
        for (unsigned k = 0; k < size; k++)
            BITSET_SET(bits, word + k);
    return size;
}

/* integer (by def index): loads whose words the upload converts. all: every indexed read becomes
 * selects, not only the integer ones. */
struct selects {
    BITSET_WORD *integer;
    bool all;
    unsigned variables;
    struct {
        uint32_t base, words;
        BITSET_WORD *integer;
    } variable[32];
};
/* The integer dwords of the variable at BASE with SIZE offset units, UNIT to the dword. NULL when
 * no variable's own size matches the load's range, as its layout is then unknown. */
static inline const BITSET_WORD *variable_integers(const struct selects *context, int64_t base,
                                                   int64_t size, int64_t unit)
{
    for (unsigned k = 0; k < context->variables; k++)
        if (context->variable[k].integer && unit * (int64_t)context->variable[k].base == base &&
            unit * (int64_t)context->variable[k].words == size)
            return context->variable[k].integer;
    return NULL;
}
/* The most elements a read selects among; past it the read stays a load. */
#define SELECT_ELEMENTS 192u
/* The offsets from FIRST to END by STEP into AT, with INTEGERS only those whose COMPONENTS dwords
 * are all integer; LOW and UNIT place a dword. Returns their count, SELECT_ELEMENTS + 1 when
 * more. */
static inline unsigned select_offsets(int64_t first, int64_t step, int64_t end, int64_t low,
                                      int64_t unit, unsigned components,
                                      const BITSET_WORD *integers, uint32_t *at)
{
    unsigned count = 0;
    for (int64_t last = first; last <= end && count < SELECT_ELEMENTS + 1u; last += step) {
        bool all_integer = true;
        for (int64_t w = (last - low) / unit; integers && w < (last - low) / unit + components; w++)
            all_integer &= BITSET_TEST(integers, w);
        if (all_integer && count < SELECT_ELEMENTS)
            at[count] = (uint32_t)last;
        count += all_integer;
    }
    return count;
}
/* The lowest offset from FROM congruent to ADD modulo STEP. */
static inline int64_t congruent(int64_t from, int64_t add, int64_t step)
{
    return from + ((add - from) % step + step) % step;
}
static inline bool uniform_selects_load(nir_builder *b, nir_intrinsic_instr *x, void *data)
{
    const struct selects *context = data;
    /* Offsets are bytes from RANGE_BASE in UBO 0, dwords from BASE in the uniform space: unit is a
     * dword's offsets, origin the dword of offset 0. The array words at MEMORY_BASE and up are
     * always fetched. */
    const bool ubo = x->intrinsic == nir_intrinsic_load_ubo;
    const int64_t unit = ubo ? 4 : 1, size = unit * (int64_t)x->def.num_components;
    int64_t step = unit, low, high, origin;
    unsigned count;
    uint32_t at[SELECT_ELEMENTS];
    const BITSET_WORD *integers = NULL;
    struct affine a;
    nir_def *result = NULL;
    if ((!ubo && x->intrinsic != nir_intrinsic_load_uniform) || nir_src_is_const(x->src[ubo]) ||
        (ubo ? !nir_src_is_const(x->src[0]) || nir_src_as_uint(x->src[0])
             : nir_intrinsic_base(x) >= (int)MEMORY_BASE) ||
        x->def.bit_size != 32)
        return false;
    const bool integer = BITSET_TEST(context->integer, x->def.index);
    const unsigned n = x->def.num_components;
    if (!context->all && !integer)
        return false;
    low = ubo ? nir_intrinsic_range_base(x) : 0;
    origin = ubo ? 0 : nir_intrinsic_base(x);
    high = low + (int64_t)nir_intrinsic_range(x) - size;
    a = affine_of(nir_get_scalar(x->src[ubo].ssa, 0));
    if (a.single && a.bits <= 32 && (a.mul >= unit || a.mul <= -unit) && a.mul % unit == 0 &&
        a.add % unit == 0) {
        /* The selects are the elements the offset's stride and constant reach in the range, the
         * last the default. The range bounds the offset, not the base, which may be negative. BASE
         * has all values of BITS bits unless bounded. */
        const int64_t half = INT64_C(1) << (a.bits - 1u), stride = a.mul < 0 ? -a.mul : a.mul;
        int64_t from = -half, to = half - 1, least, most;
        struct hash_table *range = a.bits == 32 ? _mesa_pointer_hash_table_create(NULL) : NULL;
        if (range) {
            const uint32_t bound = nir_unsigned_upper_bound(b->shader, range, a.base);
            if (bound < half)
                from = 0, to = bound;
            _mesa_hash_table_destroy(range, NULL);
        }
        least = MIN2(a.mul * from, a.mul * to) + a.add;
        most = MAX2(a.mul * from, a.mul * to) + a.add;
        if (least >= -half && most < half) {
            count = select_offsets(congruent(MAX2(low, least), a.add, stride), stride,
                                   MIN2(high, most), low, unit, n, NULL, at);
        } else {
            count = SELECT_ELEMENTS + 1u;
            /* A wrap takes 2^BITS away, which only the stride's power of two divides. An integer
             * read may take that step only where the layout tells the integer dwords, since a float
             * dword among the selects would become an integer. Otherwise the stride stays: a wrap
             * needs an index outside its array, whose read GLSL and ARB programs leave
             * undefined. */
            step = stride & -stride;
            if (step != stride && integer)
                integers = variable_integers(context, origin + low, high + size - low, unit);
            if (step != stride && (!integer || integers))
                count = select_offsets(congruent(low, a.add, step), step, high, low, unit, n,
                                       integers, at);
            if (count > SELECT_ELEMENTS)
                count = select_offsets(congruent(low, a.add, stride), stride, high, low, unit, n,
                                       NULL, at);
        }
    } else if (integer) {
        integers = variable_integers(context, origin + low, high + size - low, unit);
        if (!integers)
            return false;
        count = select_offsets(low, step, high, low, unit, n, integers, at);
    } else if (!ubo || (nir_intrinsic_align_offset(x) & 3u)) {
        return false;
    } else {
        step = MAX2(nir_intrinsic_align_mul(x), 4u);
        count = select_offsets(congruent(low, nir_intrinsic_align_offset(x), step), step, high, low,
                               unit, n, NULL, at);
    }
    if (!count || count > SELECT_ELEMENTS)
        return false;
    b->cursor = nir_before_instr(&x->instr);
    for (unsigned k = count; k-- > 0;) {
        nir_def *load =
            ubo ? nir_load_ubo(b, x->def.num_components, 32, x->src[0].ssa,
                               nir_imm_int(b, (int)at[k]), .access = nir_intrinsic_access(x),
                               .align_mul = nir_intrinsic_align_mul(x),
                               .align_offset = nir_intrinsic_align_offset(x), .range_base = at[k],
                               .range = (unsigned)size)
                : nir_load_uniform(b, x->def.num_components, 32, nir_imm_int(b, (int)at[k]),
                                   .access = nir_intrinsic_access(x), .base = nir_intrinsic_base(x),
                                   .range = (unsigned)size,
                                   .dest_type = nir_intrinsic_dest_type(x));
        result = result ? nir_bcsel(b,
                                    nir_replicate(b, nir_ieq_imm(b, x->src[ubo].ssa, at[k]),
                                                  x->def.num_components),
                                    load, result)
                        : load;
    }
    nir_def_replace(&x->def, result);
    return true;
}
static inline bool uniform_selects(nir_shader *s, bool all)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    BITSET_WORD *real = NULL;
    struct selects context = {.all = all};
    bool progress = false;
    nir_index_ssa_defs(impl);
    real = BITSET_CALLOC(impl->ssa_alloc);
    context.integer = BITSET_CALLOC(impl->ssa_alloc);
    nir_foreach_variable_with_modes(var, s, nir_var_uniform)
    {
        const unsigned words =
            glsl_contains_opaque(var->type) ? 0 : integer_dwords(var->type, 0, NULL);
        if (!words || context.variables == ARRAY_SIZE(context.variable))
            continue;
        context.variable[context.variables].base = var->data.driver_location;
        context.variable[context.variables].words = words;
        context.variable[context.variables].integer = BITSET_CALLOC(words);
        if (context.variable[context.variables].integer)
            integer_dwords(var->type, 0, context.variable[context.variables].integer);
        context.variables++;
    }
    if (real && context.integer) {
        nir_gather_types(impl, real, context.integer);
        progress = nir_shader_intrinsics_pass(s, uniform_selects_load, nir_metadata_control_flow,
                                              &context);
    }
    for (unsigned k = 0; k < context.variables; k++)
        free(context.variable[k].integer);
    free(real);
    free(context.integer);
    return progress;
}

#endif
