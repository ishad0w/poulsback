// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_ARRAYS_H
#define NIR_ARRAYS_H

#include "nir.h"
#include "nir_builder.h"
#include "nir_deref.h"

/* A load_uniform at MEMORY_BASE and up reads the draw's copy of a read-only array's words, in
 * dwords (docs/internals/compiler/fragment.md#indexed-temporaries). */
#define MEMORY_BASE 0x10000u

/* An integer or Boolean needs a conversion, which not every load of a memory word makes. */
static inline bool only_f32(const struct glsl_type *type)
{
    type = glsl_without_array(type);
    if (glsl_type_is_struct(type)) {
        for (unsigned f = 0; f < glsl_get_length(type); f++)
            if (!only_f32(glsl_get_struct_field(type, f)))
                return false;
        return true;
    }
    return glsl_get_base_type(type) == GLSL_TYPE_FLOAT;
}

static inline bool indexable_f32(const struct glsl_type *type)
{
    return (glsl_type_is_array(type) || glsl_type_is_matrix(type)) && only_f32(type);
}
/* An array or a matrix of dwords or Booleans, or a struct with one. */
static inline bool indexable(const struct glsl_type *type)
{
    if (glsl_type_is_struct(type)) {
        for (unsigned f = 0; f < glsl_get_length(type); f++)
            if (indexable(glsl_get_struct_field(type, f)))
                return true;
        return false;
    }
    if (!glsl_type_is_array(type) && !glsl_type_is_matrix(type))
        return false;
    type = glsl_without_array(type);
    return glsl_type_is_struct(type) || glsl_type_is_vector_or_scalar(type) ||
           glsl_type_is_matrix(type);
}

/* INSTR as a load or store of VAR, or NULL. */
static inline nir_intrinsic_instr *array_access(nir_instr *instr, const nir_variable *var)
{
    nir_intrinsic_instr *in;
    if (instr->type != nir_instr_type_intrinsic)
        return NULL;
    in = nir_instr_as_intrinsic(instr);
    if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref)
        return NULL;
    return nir_deref_instr_get_variable(nir_src_as_deref(in->src[0])) == var ? in : NULL;
}

static inline void dword_size_align(const struct glsl_type *type, unsigned *size, unsigned *align)
{
    glsl_get_natural_size_align_bytes(type, size, align);
    *size /= 4u, *align /= 4u;
}

/* Whether constant stores in one block precede every read of VAR and some read has a non-constant
 * index; MEMORY then holds its words. */
static inline bool constant_array(nir_function_impl *impl, const nir_variable *var,
                                  uint32_t *memory, unsigned words)
{
    nir_block *stores = NULL;
    bool read = false, indirect = false;
    nir_metadata_require(impl, nir_metadata_dominance);
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        nir_deref_instr *deref;
        if (instr->type == nir_instr_type_deref) {
            deref = nir_instr_as_deref(instr);
            if (deref->deref_type == nir_deref_type_var && deref->var == var &&
                nir_deref_instr_has_complex_use(deref, 0))
                return false;
            continue;
        }
        if (!in)
            continue;
        deref = nir_src_as_deref(in->src[0]);
        if (in->intrinsic == nir_intrinsic_load_deref) {
            if (!stores || !nir_block_dominates(stores, block))
                return false;
            read = true;
            indirect |= nir_deref_instr_has_indirect(deref);
            continue;
        }
        if ((stores && stores != block) || read || nir_deref_instr_has_indirect(deref) ||
            !nir_src_is_const(in->src[1]))
            return false;
        stores = block;
        const unsigned at = nir_deref_instr_get_const_offset(deref, dword_size_align);
        const nir_const_value *value = nir_src_as_const_value(in->src[1]);
        for (unsigned c = 0; c < in->src[1].ssa->num_components; c++)
            if ((nir_intrinsic_write_mask(in) >> c & 1u) && at + c < words)
                memory[at + c] = in->src[1].ssa->bit_size == 1 ? value[c].b : value[c].u32;
    }
    return indirect;
}

/* Moves such arrays of at least FEWEST words to MEMORY, *COUNT words so far of CAPACITY; one that
 * does not fit stays, and with WANTED one whose driver_location is not in that set. INTEGERS: also
 * those of integers and of Booleans, 0 or 1, whose loads have the destination type int32. */
static inline bool arrays_to_memory(nir_shader *s, uint32_t *memory, uint32_t *count,
                                    unsigned capacity, unsigned fewest, const BITSET_WORD *wanted,
                                    bool integers)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    bool progress = false;
    nir_foreach_function_temp_variable(var, impl)
    {
        unsigned words, align;
        const unsigned first = *count;
        const enum glsl_base_type base = glsl_get_base_type(glsl_without_array(var->type));
        const bool boolean = base == GLSL_TYPE_BOOL,
                   integer = boolean || base == GLSL_TYPE_INT || base == GLSL_TYPE_UINT;
        if (!glsl_type_is_array(var->type) || !(integer ? integers : only_f32(var->type)))
            continue;
        dword_size_align(var->type, &words, &align);
        if (wanted && !BITSET_TEST(wanted, var->data.driver_location))
            continue;
        if (words < fewest || words > capacity - first ||
            !constant_array(impl, var, memory + first, words))
            continue;
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block)
        {
            nir_intrinsic_instr *in = array_access(instr, var);
            if (!in)
                continue;
            nir_deref_instr *deref = nir_src_as_deref(in->src[0]);
            if (in->intrinsic == nir_intrinsic_store_deref) {
                nir_instr_remove(instr);
            } else {
                b.cursor = nir_before_instr(instr);
                nir_def *word =
                    nir_load_uniform(&b, in->def.num_components, 32,
                                     nir_build_deref_offset(&b, deref, dword_size_align),
                                     .base = (int)(MEMORY_BASE + first), .range = words,
                                     .dest_type = integer ? nir_type_int32 : nir_type_float32);
                nir_def_replace(&in->def, boolean ? nir_ine_imm(&b, word, 0) : word);
            }
            nir_deref_instr_remove_if_unused(deref);
        }
        *count = first + words;
        progress = true;
    }
    return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* A load_scratch or store_scratch of arrays_to_local, after nir_lower_int_to_float: the address is
 * an F32 dword number. wanted: the components written or read; at: a direct access's dword number,
 * UINT32_MAX outside 0..4095. */
struct scratch_access {
    const nir_src *address;
    const nir_def *value;
    unsigned components, wanted;
    uint32_t at;
    bool store, direct;
};

static inline struct scratch_access scratch_access_of(const nir_intrinsic_instr *x)
{
    struct scratch_access a;
    float dword;
    a.store = x->intrinsic == nir_intrinsic_store_scratch;
    a.address = &x->src[a.store ? 1 : 0];
    a.value = a.store ? x->src[0].ssa : &x->def;
    a.components = a.value->num_components;
    a.wanted = a.store ? nir_intrinsic_write_mask(x) : nir_def_components_read(&x->def);
    a.direct = nir_src_is_const(*a.address);
    dword = a.direct ? (float)nir_src_as_float(*a.address) : 0.0f;
    a.at = dword >= 0.0f && dword < 4096.0f ? (uint32_t)dword : UINT32_MAX;
    return a;
}

static inline bool local_array(nir_function_impl *impl, const nir_variable *var)
{
    bool indirect = false;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        nir_deref_instr *deref;
        if (in) {
            indirect |= nir_deref_instr_has_indirect(nir_src_as_deref(in->src[0]));
            continue;
        }
        if (instr->type != nir_instr_type_deref)
            continue;
        deref = nir_instr_as_deref(instr);
        if (nir_deref_instr_get_variable(deref) != var)
            continue;
        if ((deref->deref_type == nir_deref_type_var &&
             nir_deref_instr_has_complex_use(deref, 0)) ||
            (deref->deref_type == nir_deref_type_array && deref->arr.index.ssa->bit_size != 32))
            return false;
    }
    return indirect;
}
static inline void local_clamp(nir_builder *b, nir_function_impl *impl, const nir_variable *var)
{
    nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block)
    {
        nir_deref_instr *deref;
        int64_t last;
        if (instr->type != nir_instr_type_deref)
            continue;
        deref = nir_instr_as_deref(instr);
        if (deref->deref_type != nir_deref_type_array || nir_deref_instr_get_variable(deref) != var)
            continue;
        last = (int64_t)glsl_get_length(nir_deref_instr_parent(deref)->type) - 1;
        b->cursor = nir_before_instr(instr);
        if (!nir_src_is_const(deref->arr.index))
            nir_src_rewrite(&deref->arr.index,
                            nir_imin(b, nir_imax(b, deref->arr.index.ssa, nir_imm_int(b, 0)),
                                     nir_imm_int(b, (int)last)));
        else if (nir_src_as_int(deref->arr.index) < 0 || nir_src_as_int(deref->arr.index) > last)
            nir_src_rewrite(&deref->arr.index,
                            nir_imm_int(b, nir_src_as_int(deref->arr.index) < 0 ? 0 : (int)last));
    }
}
/* Moves the F32 arrays and matrices a non-constant index reaches to scratch, one after another from
 * dword *WORDS; ALL: also those of integers and of Booleans, and those in a struct, whose fields
 * are arrays of their own then. An integer or a Boolean is stored as the F32 value that
 * nir_lower_int_to_float makes of it, 1 for true: a constant one is converted here, as nothing
 * tells that pass its type. Offsets are in dwords, not NIR's bytes. Each index is clamped to its
 * array: the stage's address mask alone keeps an access in the area but not in the instance's own
 * slice. A NaN index does not pass the clamp: MIN and MAX return the operand that is no NaN
 * (HW-SHADER-019), so it reads element 0. */
static inline bool arrays_to_local(nir_shader *s, unsigned *words, bool all)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    nir_builder b = nir_builder_create(impl);
    bool progress = all && nir_split_struct_vars(s, nir_var_function_temp);
    nir_foreach_function_temp_variable(var, impl)
    {
        unsigned size, align;
        const struct glsl_type *element = glsl_without_array(var->type);
        const enum glsl_base_type base = all ? glsl_get_base_type(element) : GLSL_TYPE_FLOAT;
        if (!(all ? indexable(var->type) && !glsl_type_is_struct(element)
                  : indexable_f32(var->type)) ||
            !local_array(impl, var))
            continue;
        dword_size_align(var->type, &size, &align);
        local_clamp(&b, impl, var);
        nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block)
        {
            nir_intrinsic_instr *in = array_access(instr, var);
            nir_deref_instr *deref;
            nir_def *offset;
            if (!in)
                continue;
            deref = nir_src_as_deref(in->src[0]);
            b.cursor = nir_before_instr(instr);
            offset = nir_iadd_imm(&b, nir_build_deref_offset(&b, deref, dword_size_align), *words);
            if (in->intrinsic == nir_intrinsic_load_deref) {
                nir_def *value =
                    nir_load_scratch(&b, in->def.num_components, 32, offset, .align_mul = 4);
                nir_def_replace(&in->def,
                                base == GLSL_TYPE_BOOL ? nir_fneu_imm(&b, value, 0.0) : value);
            } else {
                nir_def *value = in->src[1].ssa;
                if (base != GLSL_TYPE_FLOAT)
                    value = base == GLSL_TYPE_BOOL ? nir_b2f32(&b, value) : nir_i2f32(&b, value);
                nir_store_scratch(&b, value, offset, .align_mul = 4,
                                  .write_mask = nir_intrinsic_write_mask(in));
                nir_instr_remove(instr);
            }
            nir_deref_instr_remove_if_unused(deref);
        }
        *words += size;
        progress = true;
    }
    return nir_progress(progress, impl, nir_metadata_control_flow);
}

#endif
