// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_UNIFORM_SELECTS_H
#define NIR_UNIFORM_SELECTS_H

#include "nir.h"
#include "nir_builder.h"
#include "nir_arrays.h"
#include "nir_taint.h"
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
/* A, whose base is a phi of a constant and of STEP more than itself or a multiple of STEP from the
 * constant, as that constant and a multiple of STEP, into OUT: BASE then stands for another number,
 * which has any value. Mesa turns a multiplied loop index into such a phi, and its stride would be
 * lost. False for any other base. */
static inline bool affine_through_phi(struct affine a, struct affine *out)
{
    struct affine next = {.mul = 0};
    int64_t first = 0, step;
    unsigned constants = 0, others = 0;
    if (!nir_def_is_phi(a.base.def) || a.base.def->num_components != 1)
        return false;
    nir_foreach_phi_src(src, nir_def_as_phi(a.base.def))
    {
        const nir_scalar value = nir_scalar_resolved(src->src.ssa, 0);
        if (nir_scalar_is_const(value))
            first = nir_scalar_as_int(value), constants++;
        else
            next = affine_of(value), others++;
    }
    if (constants != 1 || others != 1)
        return false;
    step = next.mul == 1 && next.base.def == a.base.def ? next.add : next.mul;
    if ((step >= -1 && step <= 1) || (step == next.mul && (next.add - first) % step))
        return false;
    a.add = util_mask_sign_extend((uint64_t)a.add + (uint64_t)a.mul * (uint64_t)first, a.bits);
    a.mul = util_mask_sign_extend((uint64_t)a.mul * (uint64_t)step, a.bits);
    *out = a;
    return true;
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

/* The indexed reads that become selects: the integer ones and beside them none, those of one of two
 * dwords in the uniform space, those a branch condition is computed from, or all. READS_FEW and
 * READS_FEW_UNIFORM: those of two dwords, and only the integer ones of up to FEW_ELEMENTS, the
 * latter only at an index that uniforms alone give. */
enum indexed_reads {
    READS_INTEGER,
    READS_PAIRS,
    READS_FEW,
    READS_FEW_UNIFORM,
    READS_CONDITION,
    READS_ALL
};
#define FEW_ELEMENTS 8u
/* integer (by def index): loads whose words the upload converts; chosen: those READS_CONDITION
 * takes. strided: a loop's stride leaves some read fewer elements, which strides makes the selects;
 * without it they are those the index's own arithmetic leaves. */
struct selects {
    BITSET_WORD *integer, *chosen;
    bool all, pairs, few, uniform, strides, strided;
    unsigned variables;
    struct {
        uint32_t base, words;
        BITSET_WORD *integer;
    } *variable;
};
static inline void choose_read(void *data, const nir_intrinsic_instr *x)
{
    BITSET_SET(((struct selects *)data)->chosen, x->def.index);
}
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
/* An indexed read. Offsets are bytes from RANGE_BASE in UBO 0, dwords from BASE in the uniform
 * space: unit is a dword's offsets, origin the dword of offset 0. The range's offsets are low to
 * high, and those the index is known to reach first to last. converted: the draw converts a dword
 * read as an integer for all its reads (the vertex stage), so the selects of an integer read need a
 * known layout; the fragment stage keeps a constant for each kind of read. */
struct indexed_read {
    int64_t unit, low, high, origin, first, last;
    unsigned components;
    bool integer, converted;
};
static inline const BITSET_WORD *read_integers(const struct selects *context,
                                               const struct indexed_read *r)
{
    return variable_integers(context, r->origin + r->low,
                             r->high + r->unit * (int64_t)r->components - r->low, r->unit);
}
static inline bool selectable(const struct indexed_read *r, struct affine a)
{
    return a.single && a.bits <= 32 && (a.mul >= r->unit || a.mul <= -r->unit) &&
           a.mul % r->unit == 0 && a.add % r->unit == 0;
}
/* The elements the offset A's stride and constant reach from R's first to its last, for a base from
 * FROM to TO, into AT; their count as select_offsets returns it. Without a wrap R's first and last
 * move to the offsets of FROM and TO. */
static inline unsigned affine_offsets(const struct selects *context, struct indexed_read *r,
                                      struct affine a, int64_t from, int64_t to, uint32_t *at)
{
    const int64_t half = INT64_C(1) << (a.bits - 1u), stride = a.mul < 0 ? -a.mul : a.mul,
                  least = MIN2(a.mul * from, a.mul * to) + a.add,
                  most = MAX2(a.mul * from, a.mul * to) + a.add;
    unsigned count = SELECT_ELEMENTS + 1u;
    /* The stride reaches every member of a struct, and a float dword among an integer read's
     * selects would be converted as an integer for all its reads. */
    const BITSET_WORD *integers = r->integer ? read_integers(context, r) : NULL;
    if (r->integer && r->converted && !integers)
        return count;
    if (least >= -half && most < half) {
        r->first = MAX2(r->first, least), r->last = MIN2(r->last, most);
        return select_offsets(congruent(r->first, a.add, stride), stride, r->last, r->low, r->unit,
                              r->components, integers, at);
    }
    /* A wrap takes 2^BITS away, which only the stride's power of two divides. An integer read takes
     * that step only where the layout tells the integer dwords. Otherwise the stride stays: a wrap
     * needs an index outside its array, whose read GLSL and ARB programs leave undefined. */
    const int64_t step = stride & -stride;
    if (step != stride && (!r->integer || integers))
        count = select_offsets(congruent(r->first, a.add, step), step, r->last, r->low, r->unit,
                               r->components, integers, at);
    if (count > SELECT_ELEMENTS)
        count = select_offsets(congruent(r->first, a.add, stride), stride, r->last, r->low, r->unit,
                               r->components, integers, at);
    return count;
}
static inline bool uniform_selects_load(nir_builder *b, nir_intrinsic_instr *x, void *data)
{
    struct selects *context = data;
    /* The array words at MEMORY_BASE and up are always fetched. */
    const bool ubo = x->intrinsic == nir_intrinsic_load_ubo;
    unsigned count = SELECT_ELEMENTS + 1u;
    uint32_t elements[2][SELECT_ELEMENTS], *at = elements[0];
    struct affine a, strided;
    nir_def *result = NULL;
    if ((!ubo && x->intrinsic != nir_intrinsic_load_uniform) || nir_src_is_const(x->src[ubo]) ||
        (ubo ? !nir_src_is_const(x->src[0]) || nir_src_as_uint(x->src[0])
             : nir_intrinsic_base(x) >= (int)MEMORY_BASE) ||
        x->def.bit_size != 32)
        return false;
    struct indexed_read r = {.unit = ubo ? 4 : 1,
                             .low = ubo ? nir_intrinsic_range_base(x) : 0,
                             .origin = ubo ? 0 : nir_intrinsic_base(x),
                             .components = x->def.num_components,
                             .integer = BITSET_TEST(context->integer, x->def.index),
                             .converted = ubo};
    const bool pair = context->pairs && !ubo && r.components == 1 && nir_intrinsic_range(x) == 2;
    const bool integer = r.integer && (!context->uniform || nir_src_is_always_uniform(x->src[ubo]));
    if (!context->all && !pair && !integer && !BITSET_TEST(context->chosen, x->def.index))
        return false;
    const int64_t size = r.unit * (int64_t)r.components;
    r.high = r.low + (int64_t)nir_intrinsic_range(x) - size;
    r.first = r.low, r.last = r.high;
    a = affine_of(nir_get_scalar(x->src[ubo].ssa, 0));
    /* The selects are the elements the offset reaches in the range, the last the default. The range
     * bounds the offset, not the base, which may be negative. */
    if (selectable(&r, a)) {
        const int64_t half = INT64_C(1) << (a.bits - 1u);
        int64_t from = -half, to = half - 1;
        struct hash_table *range = a.bits == 32 ? _mesa_pointer_hash_table_create(NULL) : NULL;
        if (range) {
            const uint32_t bound = nir_unsigned_upper_bound(b->shader, range, a.base);
            if (bound < half)
                from = 0, to = bound;
            _mesa_hash_table_destroy(range, NULL);
        }
        count = affine_offsets(context, &r, a, from, to, at);
    } else if (r.integer) {
        const BITSET_WORD *integers = read_integers(context, &r);
        if (integers)
            count =
                select_offsets(r.low, r.unit, r.high, r.low, r.unit, r.components, integers, at);
    } else if (ubo && !(nir_intrinsic_align_offset(x) & 3u)) {
        const int64_t step = MAX2(nir_intrinsic_align_mul(x), 4u);
        count = select_offsets(congruent(r.low, nir_intrinsic_align_offset(x), step), step, r.high,
                               r.low, r.unit, r.components, NULL, at);
    }
    if (affine_through_phi(a, &strided) && selectable(&r, strided)) {
        const int64_t half = INT64_C(1) << (strided.bits - 1u);
        const unsigned fewer = affine_offsets(context, &r, strided, -half, half - 1, elements[1]);
        if (fewer && fewer < count) {
            context->strided = true;
            if (context->strides)
                count = fewer, at = elements[1];
        }
    }
    if (!count || count > (context->few ? FEW_ELEMENTS : SELECT_ELEMENTS))
        return false;
    b->cursor = nir_before_instr(&x->instr);
    for (unsigned k = count; k-- > 0;) {
        nir_def *load =
            ubo ? nir_load_ubo(b, r.components, 32, x->src[0].ssa, nir_imm_int(b, (int)at[k]),
                               .access = nir_intrinsic_access(x),
                               .align_mul = nir_intrinsic_align_mul(x),
                               .align_offset = nir_intrinsic_align_offset(x), .range_base = at[k],
                               .range = (unsigned)size)
                : nir_load_uniform(b, r.components, 32, nir_imm_int(b, (int)at[k]),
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
/* STRIDES: see struct selects. *STRIDED (may be NULL) becomes true where they are or would be of
 * use. */
static inline bool uniform_selects(nir_shader *s, enum indexed_reads reads, bool strides,
                                   bool *strided)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    BITSET_WORD *real = NULL;
    struct selects context = {.all = reads == READS_ALL,
                              .pairs = reads == READS_PAIRS || reads == READS_FEW ||
                                       reads == READS_FEW_UNIFORM,
                              .few = reads == READS_FEW || reads == READS_FEW_UNIFORM,
                              .uniform = reads == READS_FEW_UNIFORM,
                              .strides = strides};
    bool progress = false;
    nir_index_ssa_defs(impl);
    real = BITSET_CALLOC(impl->ssa_alloc);
    context.integer = BITSET_CALLOC(impl->ssa_alloc);
    context.chosen = BITSET_CALLOC(impl->ssa_alloc);
    context.variable = calloc(exec_list_length(&s->variables) + 1u, sizeof(*context.variable));
    nir_foreach_variable_with_modes(var, s, nir_var_uniform)
    {
        const unsigned words = integer_dwords(var->type, 0, NULL); /* a sampler takes none */
        if (!words || !context.variable)
            continue;
        context.variable[context.variables].base = var->data.driver_location;
        context.variable[context.variables].words = words;
        context.variable[context.variables].integer = BITSET_CALLOC(words);
        if (context.variable[context.variables].integer)
            integer_dwords(var->type, 0, context.variable[context.variables].integer);
        context.variables++;
    }
    if (real && context.integer && context.chosen) {
        if (reads == READS_CONDITION)
            sgx535_nir_condition_sources(impl, choose_read, &context);
        nir_gather_types(impl, real, context.integer);
        progress = nir_shader_intrinsics_pass(s, uniform_selects_load, nir_metadata_control_flow,
                                              &context);
    }
    if (strided)
        *strided |= context.strided;
    for (unsigned k = 0; k < context.variables; k++)
        free(context.variable[k].integer);
    free(context.variable);
    free(real);
    free(context.chosen);
    free(context.integer);
    return progress;
}

#endif
