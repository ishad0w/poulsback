// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_LOOP_TRIPS_H
#define NIR_LOOP_TRIPS_H

#include "nir.h"
#include "sgx535_loop_budget.h"

/* Both adapters export the loops left after unrolling from the NIR they emit
 * (docs/internals/compiler/index.md#known-bounds says which loops are known). DWORD maps a uniform
 * load to its dword and says whether the upload converts it from an integer; false for any other
 * intrinsic. */
typedef bool (*sgx535_nir_uniform_dword)(const void *data, const nir_intrinsic_instr *in,
                                         uint32_t *dword, bool *integer);

/* Below 2^24 in magnitude, so that the counter's adds are exact in F32. */
static inline bool sgx535_nir_trip_integer(nir_scalar s, float *out)
{
    if (!nir_scalar_is_const(s) || s.def->bit_size != 32)
        return false;
    const double v = nir_scalar_as_float(s);
    if (!(v > -16777216.0 && v < 16777216.0) || (double)(int32_t)v != v)
        return false;
    *out = (float)v;
    return true;
}

/* Whether LIST continues its own loop (its inner loops' continues are not looked at). */
static inline bool sgx535_nir_trip_continues(struct exec_list *list)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_block) {
            nir_instr *last = nir_block_last_instr(nir_cf_node_as_block(node));
            if (last && last->type == nir_instr_type_jump &&
                nir_instr_as_jump(last)->type == nir_jump_continue)
                return true;
        } else if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            if (sgx535_nir_trip_continues(&nif->then_list) ||
                sgx535_nir_trip_continues(&nif->else_list))
                return true;
        }
    }
    return false;
}

/* The counter as a register, for an adapter out of SSA. Its second store must be in a block
 * directly in LOOP's body, which every round that goes on runs, as no continue skips it. */
static inline bool sgx535_nir_trip_register(nir_loop *loop, nir_intrinsic_instr *load, float *init,
                                            float *step)
{
    nir_block *first = nir_loop_first_block(loop);
    if (load->intrinsic != nir_intrinsic_load_reg || load->instr.block != first ||
        sgx535_nir_trip_continues(&loop->body))
        return false;
    nir_intrinsic_instr *decl = nir_reg_get_decl(load->src[0].ssa);
    unsigned stores = 0;
    bool started = false, advanced = false;
    if (nir_intrinsic_num_components(decl) != 1 || nir_intrinsic_num_array_elems(decl))
        return false;
    nir_foreach_reg_store(src, decl)
    {
        nir_intrinsic_instr *store = nir_instr_as_intrinsic(nir_src_use_instr(src));
        nir_block *block = store->instr.block;
        nir_scalar v = nir_scalar_chase_movs(nir_get_scalar(store->src[0].ssa, 0));
        stores++;
        if (store->intrinsic != nir_intrinsic_store_reg)
            return false;
        if (block->cf_node.parent == loop->cf_node.parent && block->index < first->index) {
            started = sgx535_nir_trip_integer(v, init);
        } else if (block->cf_node.parent == &loop->cf_node && block != first &&
                   nir_scalar_is_alu(v) && nir_scalar_alu_op(v) == nir_op_fadd) {
            for (unsigned k = 0; k < 2 && !advanced; k++) {
                nir_scalar a = nir_scalar_chase_alu_src(v, k);
                advanced = nir_scalar_is_intrinsic(a) &&
                           nir_scalar_intrinsic_op(a) == nir_intrinsic_load_reg &&
                           nir_def_as_intrinsic(a.def)->src[0].ssa == &decl->def &&
                           sgx535_nir_trip_integer(nir_scalar_chase_alu_src(v, 1 - k), step);
            }
        }
    }
    return stores == 2 && started && advanced;
}

/* S as the loop's counter, or the counter plus a constant, which INIT then includes. */
static inline bool sgx535_nir_trip_counter(nir_loop *loop, nir_scalar s, float *init, float *step)
{
    nir_scalar base = s;
    float ahead = 0.0f;
    if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_fadd) {
        for (unsigned k = 0; k < 2; k++) {
            nir_scalar a = nir_scalar_chase_alu_src(s, k), b = nir_scalar_chase_alu_src(s, 1 - k);
            nir_instr *in = nir_def_instr(a.def);
            if ((in->type == nir_instr_type_phi || in->type == nir_instr_type_intrinsic) &&
                sgx535_nir_trip_integer(b, &ahead))
                base = a;
        }
    }
    nir_instr *instr = nir_def_instr(base.def);
    if (instr->type == nir_instr_type_intrinsic) {
        if (!sgx535_nir_trip_register(loop, nir_instr_as_intrinsic(instr), init, step))
            return false;
        *init += ahead;
        return true;
    }
    if (instr->type != nir_instr_type_phi || instr->block != nir_loop_first_block(loop))
        return false;
    nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));
    unsigned sources = 0;
    bool started = false, advanced = false;
    nir_foreach_phi_src(src, nir_instr_as_phi(instr))
    {
        nir_scalar v = nir_scalar_chase_movs(nir_get_scalar(src->src.ssa, base.comp));
        sources++;
        if (src->pred == before) {
            started = sgx535_nir_trip_integer(v, init);
        } else if (nir_scalar_is_alu(v) && nir_scalar_alu_op(v) == nir_op_fadd) {
            for (unsigned k = 0; k < 2 && !advanced; k++)
                advanced = nir_scalar_equal(nir_scalar_chase_alu_src(v, k), base) &&
                           sgx535_nir_trip_integer(nir_scalar_chase_alu_src(v, 1 - k), step);
        }
    }
    if (sources != 2 || !started || !advanced)
        return false;
    *init += ahead;
    return true;
}

static inline bool sgx535_nir_trip_terminator(nir_loop *loop, nir_if *nif,
                                              sgx535_nir_uniform_dword dword, const void *data,
                                              struct sgx535_loop_trip *t)
{
    nir_block *then = nir_if_first_then_block(nif), *other = nir_if_first_else_block(nif);
    if (then != nir_if_last_then_block(nif) || other != nir_if_last_else_block(nif))
        return false;
    const bool breaks_then = exec_list_length(&then->instr_list) == 1 &&
                             nir_block_ends_in_break(then) &&
                             exec_list_is_empty(&other->instr_list),
               breaks_else = exec_list_length(&other->instr_list) == 1 &&
                             nir_block_ends_in_break(other) &&
                             exec_list_is_empty(&then->instr_list);
    nir_scalar c = nir_scalar_chase_movs(nir_get_scalar(nif->condition.ssa, 0));
    bool ends_true = breaks_then;
    if (!breaks_then && !breaks_else)
        return false;
    while (nir_scalar_is_alu(c) && nir_scalar_alu_op(c) == nir_op_inot)
        c = nir_scalar_chase_alu_src(c, 0), ends_true = !ends_true;
    if (!nir_scalar_is_alu(c))
        return false;
    /* less: the condition is COUNTER < LIMIT, else COUNTER >= LIMIT, before the swap of the sides
     * and the else form. */
    bool less;
    switch (nir_scalar_alu_op(c)) {
    case nir_op_flt:
    case nir_op_slt:
        less = true;
        break;
    case nir_op_fge:
    case nir_op_sge:
        less = false;
        break;
    default:
        return false;
    }
    for (unsigned side = 0; side < 2; side++) {
        nir_scalar counter = nir_scalar_chase_alu_src(c, side),
                   limit = nir_scalar_chase_alu_src(c, 1 - side);
        bool integer = false;
        float init, step;
        if (!sgx535_nir_trip_counter(loop, counter, &init, &step))
            continue;
        if (nir_scalar_is_const(limit) && limit.def->bit_size == 32) {
            t->limit_kind = SGX535_LOOP_LIMIT_CONSTANT;
            t->limit = (float)nir_scalar_as_float(limit);
        } else if (nir_scalar_is_intrinsic(limit) &&
                   dword(data, nir_def_as_intrinsic(limit.def), &t->dword, &integer)) {
            t->dword += limit.comp;
            t->limit_kind = integer ? SGX535_LOOP_LIMIT_INT : SGX535_LOOP_LIMIT_FLOAT;
        } else {
            continue;
        }
        /* indexed by whether a true condition ends the loop, whether the sides are swapped, and
         * !less */
        static const uint8_t ends[2][2][2] = {
            {{SGX535_LOOP_GE, SGX535_LOOP_LT}, {SGX535_LOOP_LE, SGX535_LOOP_GT}},
            {{SGX535_LOOP_LT, SGX535_LOOP_GE}, {SGX535_LOOP_GT, SGX535_LOOP_LE}}};
        t->compare = ends[ends_true][side][less ? 0 : 1];
        t->init = init, t->step = step;
        return true;
    }
    return false;
}

/* Appends the loops of LIST in program order; returns how many are directly in LIST. */
static inline unsigned sgx535_nir_trips_list(struct exec_list *list, sgx535_nir_uniform_dword dword,
                                             const void *data, struct sgx535_loop_trips *out)
{
    unsigned loops = 0;
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            loops += sgx535_nir_trips_list(&nif->then_list, dword, data, out) +
                     sgx535_nir_trips_list(&nif->else_list, dword, data, out);
            continue;
        }
        if (node->type != nir_cf_node_loop)
            continue;
        nir_loop *loop = nir_cf_node_as_loop(node);
        struct sgx535_loop_trip t = {0}, found = {0};
        bool matched = false;
        loops++;
        if (out->count == SGX535_LOOP_TRIPS) {
            out->known = false;
            continue;
        }
        const unsigned at = out->count++;
        foreach_list_typed(nir_cf_node, statement, node, &loop->body)
        {
            if (statement->type != nir_cf_node_if ||
                !sgx535_nir_trip_terminator(loop, nir_cf_node_as_if(statement), dword, data, &t))
                continue;
            /* no inner loop runs before the terminator */
            t.top = nir_cf_node_prev(statement) == &nir_loop_first_block(loop)->cf_node;
            if (!matched || (t.top && !found.top))
                found = t, matched = true;
        }
        out->known &= matched;
        found.inner = (uint8_t)sgx535_nir_trips_list(&loop->body, dword, data, out);
        out->loop[at] = found;
    }
    return loops;
}

static inline void sgx535_nir_loop_trips(nir_function_impl *impl, sgx535_nir_uniform_dword dword,
                                         const void *data, struct sgx535_loop_trips *out)
{
    *out = (struct sgx535_loop_trips){.known = true};
    nir_metadata_require(impl, nir_metadata_block_index);
    sgx535_nir_trips_list(&impl->body, dword, data, out);
}
#endif
