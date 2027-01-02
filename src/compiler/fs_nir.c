// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_fs_nir.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_arrays.h"
#include "nir_lowering.h"
#include "nir_sign_bits.h"
#include "nir_loop_exits.h"
#include "nir_loop_trips.h"
#include "nir_taint.h"
#include "sgx535_spill.h"
#include "nir_uniform_selects.h"
#include "nir_constant_expressions.h"
#include "nir_deref.h"
#include "nir_loop_analyze.h"
#include "nir_range_analysis.h"
#include "util/u_math.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Arrays with a varying index in fewer temporaries than if-else trees need. */

/* The vectors or scalars in TYPE, 0 when it is not made of arrays and matrices of 32-bit ones. */
static unsigned array_leaves(const struct glsl_type *type)
{
    if (glsl_type_is_vector_or_scalar(type))
        return glsl_get_bit_size(type) == 32 ? 1u : 0u;
    if (glsl_type_is_array(type))
        return glsl_get_length(type) * array_leaves(glsl_get_array_element(type));
    return glsl_type_is_matrix(type) && glsl_get_bit_size(type) == 32
               ? glsl_get_matrix_columns(type)
               : 0u;
}

static bool leaf_access(const nir_intrinsic_instr *in)
{
    const struct glsl_type *type = nir_src_as_deref(in->src[0])->type;
    return glsl_type_is_vector_or_scalar(type) &&
           (in->intrinsic == nir_intrinsic_load_deref ||
            nir_intrinsic_write_mask(in) == nir_component_mask(glsl_get_vector_elements(type)));
}

/* The number of DEREF's leaf as a value, and in *CONSTANT when no index varies (*DIRECT). */
static nir_def *leaf_index(nir_builder *b, nir_deref_instr *deref, bool *direct, unsigned *constant)
{
    nir_def *index = nir_imm_int(b, 0);
    *direct = true, *constant = 0;
    for (; deref->deref_type == nir_deref_type_array; deref = nir_deref_instr_parent(deref)) {
        const unsigned stride = array_leaves(deref->type);
        if (nir_src_is_const(deref->arr.index))
            *constant += (unsigned)(stride * nir_src_as_uint(deref->arr.index));
        else
            *direct = false;
        index = nir_iadd(b, index, nir_imul_imm(b, deref->arr.index.ssa, stride));
    }
    return index;
}

/* Whether VAR is an array with a varying index whose every access is a load or full store of a
 * leaf. *BLOCK is the one block that holds them all, if it runs once, else NULL. */
static bool select_array(nir_function_impl *impl, const nir_variable *var, nir_block **block)
{
    bool indirect = false, one_block = true;
    nir_block *only = NULL;
    if (!glsl_type_is_array(var->type) || !array_leaves(var->type))
        return false;
    nir_foreach_block(b, impl) nir_foreach_instr(instr, b)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        if (instr->type == nir_instr_type_deref) {
            nir_deref_instr *deref = nir_instr_as_deref(instr);
            if (nir_deref_instr_get_variable(deref) != var)
                continue;
            if ((deref->deref_type != nir_deref_type_var &&
                 deref->deref_type != nir_deref_type_array) ||
                nir_deref_instr_has_complex_use(deref, 0))
                return false;
        }
        if (!in)
            continue;
        if (!leaf_access(in))
            return false;
        indirect |= nir_deref_instr_has_indirect(nir_src_as_deref(in->src[0]));
        one_block &= !only || only == b;
        only = b;
    }
    for (nir_cf_node *n = only ? &only->cf_node : NULL; n && one_block; n = n->parent)
        one_block = n->type != nir_cf_node_loop;
    *block = one_block ? only : NULL;
    return indirect;
}

/* In a block that runs once a load is selects over the stores before it, the oldest the default, so
 * the array holds no temporaries. What no store wrote is undefined in GLSL. */
static bool array_to_forwards(nir_function_impl *impl, const nir_variable *var, nir_block *block)
{
    nir_builder b = nir_builder_create(impl);
    unsigned stores = 0, count = 0;
    nir_foreach_instr(instr, block)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        stores += in && in->intrinsic == nir_intrinsic_store_deref;
    }
    struct {
        nir_def *index, *value;
    } *store = calloc(stores + 1u, sizeof(*store));
    if (!store)
        return false; /* nothing changed */
    nir_foreach_instr_safe(instr, block)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        bool direct;
        unsigned constant;
        nir_def *index, *r;
        if (!in)
            continue;
        b.cursor = nir_before_instr(instr);
        index = leaf_index(&b, nir_src_as_deref(in->src[0]), &direct, &constant);
        if (in->intrinsic == nir_intrinsic_store_deref) {
            store[count].index = index, store[count++].value = in->src[1].ssa;
            nir_instr_remove(instr);
            continue;
        }
        r = count ? store[0].value : nir_undef(&b, in->def.num_components, 32);
        for (unsigned k = 1; k < count; k++)
            r = nir_bcsel(&b, nir_ieq(&b, index, store[k].index), store[k].value, r);
        nir_def_replace(&in->def, r);
    }
    free(store);
    return true;
}

/* Each component of a leaf becomes a register, which the adapter maps to a VAR: the array needs no
 * phis, and a varying access is selects without a branch. */
static bool array_to_registers(nir_function_impl *impl, const nir_variable *var)
{
    nir_builder b = nir_builder_at(nir_before_impl(impl));
    const unsigned leaves = array_leaves(var->type);
    const unsigned size = glsl_get_vector_elements(glsl_without_array(var->type));
    nir_def **reg = calloc(leaves * size, sizeof(*reg));
    if (!reg)
        return false; /* nothing changed */
    for (unsigned k = 0; k < leaves * size; k++)
        reg[k] = nir_decl_reg(&b, 1, 32, 0);
    nir_foreach_block_safe(block, impl) nir_foreach_instr_safe(instr, block)
    {
        nir_intrinsic_instr *in = array_access(instr, var);
        nir_def *result[NIR_MAX_VEC_COMPONENTS] = {NULL};
        bool direct;
        unsigned constant, low, high;
        nir_def *index;
        if (!in)
            continue;
        b.cursor = nir_before_instr(instr);
        index = leaf_index(&b, nir_src_as_deref(in->src[0]), &direct, &constant);
        direct &= constant < leaves;
        low = direct ? constant : 0u, high = direct ? constant + 1u : leaves;
        if (in->intrinsic == nir_intrinsic_store_deref) {
            for (unsigned k = low; k < high; k++)
                for (unsigned c = 0; c < size; c++) {
                    nir_def *v = nir_channel(&b, in->src[1].ssa, c);
                    if (!direct)
                        v = nir_bcsel(&b, nir_ieq_imm(&b, index, k), v,
                                      nir_load_reg(&b, reg[k * size + c]));
                    nir_store_reg(&b, v, reg[k * size + c]);
                }
            nir_instr_remove(instr);
            continue;
        }
        for (unsigned c = 0; c < size; c++)
            for (unsigned k = high; k-- > low;) {
                nir_def *now = nir_load_reg(&b, reg[k * size + c]);
                result[c] =
                    !result[c] ? now : nir_bcsel(&b, nir_ieq_imm(&b, index, k), now, result[c]);
            }
        nir_def_replace(&in->def, nir_vec(&b, result, size));
    }
    free(reg);
    return true;
}

/* Tried only after the if-else trees ran out of phis or temporaries. An array left alone for lack
 * of memory sets *NO_MEMORY. */
static bool arrays_to_selects(nir_shader *s, bool *no_memory)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    bool progress = false;
    nir_foreach_function_temp_variable(var, impl)
    {
        nir_block *block = NULL;
        if (!select_array(impl, var, &block))
            continue;
        bool changed;
        if (block)
            changed = array_to_forwards(impl, var, block);
        else if (only_f32(var->type) &&
                 array_leaves(var->type) *
                         glsl_get_vector_elements(glsl_without_array(var->type)) <=
                     SGX535_FS_MAX_VARS)
            changed = array_to_registers(impl, var);
        else
            continue;
        *no_memory |= !changed;
        progress |= changed;
    }
    return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* A compare beside each select that reads it, since a shared one stays live across an array's reads
 * and writes. No CSE may run after this. */
static bool compare_per_select(nir_shader *s)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    bool progress = false;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        nir_alu_instr *alu = instr->type == nir_instr_type_alu ? nir_instr_as_alu(instr) : NULL;
        bool selects_only = alu && alu->def.bit_size == 1 && alu->def.num_components == 1 &&
                            nir_op_infos[alu->op].num_inputs == 2 &&
                            !list_is_singular(&alu->def.uses) && !nir_def_used_by_if(&alu->def);
        if (!selects_only)
            continue;
        nir_foreach_use(use, &alu->def)
        {
            nir_instr *user = nir_src_use_instr(use);
            selects_only &= user->type == nir_instr_type_alu && user->block == block &&
                            nir_instr_as_alu(user)->op == nir_op_bcsel &&
                            nir_instr_as_alu(user)->src[0].src.ssa == &alu->def;
        }
        if (!selects_only)
            continue;
        nir_foreach_use_safe(use, &alu->def)
        {
            nir_alu_instr *clone = nir_alu_instr_clone(s, alu);
            nir_instr_insert_before(nir_src_use_instr(use), &clone->instr);
            nir_src_rewrite(use, &clone->def);
            progress = true;
        }
    }
    return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* AND and OR of a compare that nothing else reads become a select by it, which spares the compare
 * its own 1.0 and 0.0 (docs/internals/compiler/fragment.md#conditions). Of two, not the one of
 * uniforms alone, whose 1.0 or 0.0 the draw supplies. */
static bool logic_to_select(nir_builder *b, nir_alu_instr *alu, void *data)
{
    int compare = -1;
    (void)data;
    if (alu->def.bit_size != 1 || (alu->op != nir_op_iand && alu->op != nir_op_ior))
        return false;
    for (unsigned k = 0; k < 2; k++) {
        const nir_alu_instr *x = nir_def_as_alu_or_null(alu->src[k].src.ssa);
        if (x && nir_alu_instr_is_comparison(x) && list_is_singular(&x->def.uses) &&
            (compare < 0 || !nir_src_is_always_uniform(alu->src[k].src)))
            compare = (int)k;
    }
    if (compare < 0)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    nir_def *const c = nir_ssa_for_alu_src(b, alu, (unsigned)compare), *const other =
                                                                           nir_ssa_for_alu_src(
                                                                               b, alu, !compare);
    nir_def_replace(&alu->def, alu->op == nir_op_iand ? nir_bcsel(b, c, other, nir_imm_false(b))
                                                      : nir_bcsel(b, c, nir_imm_true(b), other));
    return true;
}

#define NO_VALUE 0xffffu

/* The FMAD is NIR's fmad, the product rounded before the add, but it is declared as ffma so that
 * only an add that may contract fuses into it. NIR's folding of an ffma rounds once, up to one ulp
 * from the hardware. */
#define LOWERED(field) .field = true,
#define OPTIONS(rounds_without_flow)                                                               \
    {SGX535_NIR_FRAGMENT_LOWERING(LOWERED).float_mul_add32 =                                       \
         (nir_float_muladd_support)(nir_float_muladd_support_has_ffma |                            \
                                    nir_float_muladd_support_fuse),                                \
     .max_unroll_iterations = 16, .max_unroll_iterations_aggressive = rounds_without_flow,         \
     .io_options = nir_io_has_intrinsics}
/* A loop that leaves no control flow unrolls up to 128 rounds, with KEEP_LOOPS only a small one. */
static const nir_shader_compiler_options options = OPTIONS(128), keep_loops_options = OPTIONS(0);

static nir_block *use_block(nir_src *use)
{
    if (nir_src_is_if(use))
        return nir_cf_node_as_block(nir_cf_node_prev(&nir_src_use_if(use)->cf_node));
    if (nir_src_use_instr(use)->type == nir_instr_type_phi)
        nir_foreach_phi_src(
            src, nir_instr_as_phi(nir_src_use_instr(use))) if (&src->src == use) return src->pred;
    return nir_src_use_instr(use)->block;
}

/* Gives each value that LOOP's rounds hand on and code behind it reads a phi there, where the
 * loop's end by the cap can put the value of the last whole round (capped_exit). A phi at the
 * loop's top needs none: the cap is tested behind it. */
static void close_loop(nir_function_impl *impl, nir_loop *loop)
{
    nir_block *exit = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));
    nir_foreach_phi(top, nir_loop_first_block(loop)) nir_foreach_phi_src(back, top)
    {
        nir_def *v = back->src.ssa;
        nir_phi_instr *phi = NULL;
        if (!inside_loop(v, loop) || at_loop_top(v, loop) == v)
            continue;
        nir_foreach_use_including_if_safe(use, v)
        {
            if (block_inside_loop(use_block(use), loop))
                continue;
            if (!phi) {
                phi = nir_phi_instr_create(impl->function->shader);
                nir_def_init(&phi->instr, &phi->def, v->num_components, v->bit_size);
                phi->def.divergent = v->divergent || nir_loop_is_divergent(loop);
                nir_foreach_block_in_cf_node(b, &loop->cf_node) if (b->successors[0] == exit)
                    nir_phi_instr_add_src(phi, b, v);
                nir_instr_insert_before_block(exit, &phi->instr);
            }
            nir_src_rewrite(use, &phi->def);
        }
    }
}
/* Puts the vectors that LOOP's rounds only make for code behind it together there instead, so that
 * close_loop finds each part that the rounds hand on. */
static void vectors_behind(nir_function_impl *impl, nir_loop *loop)
{
    nir_block *exit = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));
    nir_foreach_block_in_cf_node(b, &loop->cf_node) nir_foreach_instr(in, b)
    {
        nir_instr *behind = NULL;
        if (in->type != nir_instr_type_alu || !nir_op_is_vec(nir_instr_as_alu(in)->op))
            continue;
        nir_foreach_use_including_if_safe(use, &nir_instr_as_alu(in)->def)
        {
            if (block_inside_loop(use_block(use), loop))
                continue;
            if (!behind) {
                behind = nir_instr_clone(impl->function->shader, in);
                nir_instr_insert(nir_after_phis(exit), behind);
                nir_instr_as_alu(behind)->def.divergent =
                    nir_instr_as_alu(in)->def.divergent || nir_loop_is_divergent(loop);
            }
            nir_src_rewrite(use, &nir_instr_as_alu(behind)->def);
        }
    }
}
/* CUT: the draw may cut a loop without a known bound, and the vectors count too, but not those of
 * SURE (sure_loop). */
static void close_loops(nir_function_impl *impl, struct exec_list *list, bool cut,
                        const nir_loop *sure)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            close_loops(impl, &nir_cf_node_as_if(node)->then_list, cut, sure);
            close_loops(impl, &nir_cf_node_as_if(node)->else_list, cut, sure);
        } else if (node->type == nir_cf_node_loop) {
            close_loops(impl, &nir_cf_node_as_loop(node)->body, cut, sure);
            if (cut && nir_cf_node_as_loop(node) != sure)
                vectors_behind(impl, nir_cf_node_as_loop(node));
            close_loop(impl, nir_cf_node_as_loop(node));
        }
    }
}

static bool pure_loop_block(nir_block *block)
{
    nir_foreach_instr(in, block) if (in->type != nir_instr_type_phi &&
                                     in->type != nir_instr_type_alu &&
                                     in->type != nir_instr_type_load_const) return false;
    return true;
}

static bool scalar_constant(nir_def *value, nir_const_value *out)
{
    if (value->bit_size != 32 || value->num_components != 1 ||
        nir_def_instr(value)->type != nir_instr_type_load_const)
        return false;
    *out = nir_instr_as_load_const(nir_def_instr(value))->value[0];
    return true;
}

static bool normal_or_zero(nir_const_value value)
{
    uint32_t magnitude = value.u32 & 0x7fffffffu;
    return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7f800000u);
}

static bool induction_changes(nir_def *induction, nir_loop *loop, nir_block *tail)
{
    nir_def *initial = NULL, *update = NULL, *step;
    unsigned sources = 0;
    nir_const_value a, b, next, *inputs[] = {&a, &b};
    if (induction->bit_size != 32 || induction->num_components != 1 ||
        nir_def_instr(induction)->type != nir_instr_type_phi ||
        nir_def_instr(induction)->block != nir_loop_first_block(loop))
        return false;
    nir_foreach_phi_src(src, nir_instr_as_phi(nir_def_instr(induction)))
    {
        ++sources;
        if (src->pred == tail)
            update = src->src.ssa;
        else if (!inside_loop(src->src.ssa, loop))
            initial = src->src.ssa;
    }
    if (sources != 2 || !initial || !update || nir_def_instr(update)->block != tail ||
        nir_def_instr(update)->type != nir_instr_type_alu)
        return false;
    nir_alu_instr *add = nir_instr_as_alu(nir_def_instr(update));
    if (add->op != nir_op_fadd || add->def.bit_size != 32 || add->def.num_components != 1 ||
        add->src[0].swizzle[0] || add->src[1].swizzle[0])
        return false;
    step = add->src[0].src.ssa == induction   ? add->src[1].src.ssa
           : add->src[1].src.ssa == induction ? add->src[0].src.ssa
                                              : NULL;
    if (!step || !scalar_constant(initial, &a) || !scalar_constant(step, &b) ||
        !normal_or_zero(a) || !normal_or_zero(b))
        return false;
    nir_eval_const_opcode(nir_op_fadd, &next, NULL, 1, 32, inputs,
                          nir_cf_node_get_function(&loop->cf_node)
                              ->function->shader->info.float_controls_execution_mode);
    /* A change of a zero's sign is not progress. Denormals and overflow may behave otherwise on the
     * USE. */
    return normal_or_zero(next) && a.f32 != next.f32;
}

static bool requires_invariant_equality(nir_def *condition, nir_loop *loop, nir_block *tail,
                                        unsigned depth)
{
    if (depth > 8 || condition->num_components != 1 ||
        nir_def_instr(condition)->type != nir_instr_type_alu)
        return false;
    nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(condition));
    if (alu->op == nir_op_ior)
        return requires_invariant_equality(alu->src[0].src.ssa, loop, tail, depth + 1) ||
               requires_invariant_equality(alu->src[1].src.ssa, loop, tail, depth + 1);
    if (alu->op != nir_op_fneu || alu->src[0].swizzle[0] || alu->src[1].swizzle[0])
        return false;
    for (unsigned side = 0; side < 2; ++side) {
        nir_def *induction = alu->src[side].src.ssa, *invariant = alu->src[1 - side].src.ssa;
        if (invariant->bit_size == 32 && invariant->num_components == 1 &&
            !inside_loop(invariant, loop) && induction_changes(induction, loop, tail))
            return true;
    }
    return false;
}

static bool bound_one_body(nir_loop *loop)
{
    nir_loop_info *info = loop->info;
    if (!info || info->complex_loop || nir_loop_has_continue_construct(loop) ||
        loop->control == nir_loop_control_dont_unroll ||
        !list_is_singular(&info->loop_terminator_list))
        return false;
    nir_loop_terminator *term =
        list_first_entry(&info->loop_terminator_list, nir_loop_terminator, loop_terminator_link);
    nir_block *header = nir_loop_first_block(loop), *tail = nir_loop_last_block(loop);
    if (term->continue_from_then || nir_cf_node_next(&header->cf_node) != &term->nif->cf_node ||
        nir_cf_node_next(&term->nif->cf_node) != &tail->cf_node ||
        nir_cf_node_next(&tail->cf_node) || !nir_is_trivial_loop_if(term->nif, term->break_block) ||
        !pure_loop_block(header) || !pure_loop_block(tail))
        return false;
    nir_block *yes = nir_if_first_then_block(term->nif), *no = nir_if_first_else_block(term->nif);
    if (yes != nir_if_last_then_block(term->nif) || no != nir_if_last_else_block(term->nif) ||
        exec_list_length(&yes->instr_list) != 1 || !exec_list_is_empty(&no->instr_list) ||
        nir_block_last_instr(yes)->type != nir_instr_type_jump ||
        nir_instr_as_jump(nir_block_last_instr(yes))->type != nir_jump_break ||
        !requires_invariant_equality(term->nif->condition.ssa, loop, tail, 0))
        return false;
    /* The body needs equality with a loop-invariant value, and the induction value changes in every
     * round, so the next round breaks. Mesa's unroller for unknown exact counts keeps zero and one
     * body and the exit phis. */
    info->max_trip_count = 1;
    info->exact_trip_count_known = false;
    info->limiting_terminator = term;
    info->force_unroll = true;
    term->exact_trip_count_unknown = true;
    return true;
}

static bool bound_one_body_list(struct exec_list *list)
{
    bool progress = false;
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            nir_if *branch = nir_cf_node_as_if(node);
            progress |= bound_one_body_list(&branch->then_list);
            progress |= bound_one_body_list(&branch->else_list);
        } else if (node->type == nir_cf_node_loop) {
            nir_loop *loop = nir_cf_node_as_loop(node);
            progress |= bound_one_body_list(&loop->body);
            progress |= bound_one_body(loop);
        }
    }
    return progress;
}

static void unroll_one_body_loops(nir_shader *s)
{
    bool progress = false;
    nir_foreach_function_impl(impl, s)
    {
        nir_metadata_require(impl, nir_metadata_loop_analysis, s->options->force_indirect_unrolling,
                             (int)s->options->force_indirect_unrolling_sampler);
        progress |= bound_one_body_list(&impl->body);
    }
    if (progress)
        nir_opt_loop_unroll(s);
}

/* Marks an innermost per-pixel loop to unroll when its static trip bound times its NIR cost stays
 * within SGX535_FS_MAX_INSTRUCTIONS; its per-pixel exits stay ifs, which optimize() flattens. A
 * loop around another is never marked. Returns whether LIST holds a loop. */
static bool mark_bounded_list(struct exec_list *list)
{
    bool loops = false;
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            loops |= mark_bounded_list(&nir_cf_node_as_if(node)->then_list);
            loops |= mark_bounded_list(&nir_cf_node_as_if(node)->else_list);
        } else if (node->type == nir_cf_node_loop) {
            nir_loop *loop = nir_cf_node_as_loop(node);
            const nir_loop_info *info = loop->info;
            loops = true;
            if (!mark_bounded_list(&loop->body) && nir_loop_is_divergent(loop) && info &&
                info->limiting_terminator && info->max_trip_count &&
                (uint64_t)info->max_trip_count * info->instr_cost <= SGX535_FS_MAX_INSTRUCTIONS)
                loop->control = nir_loop_control_unroll;
        }
    }
    return loops;
}

static void mark_bounded_loops(nir_shader *s)
{
    /* the induction analysis needs the counter's update to read its phi, not a copy */
    NIR_PASS(_, s, nir_opt_copy_prop);
    nir_divergence_analysis(s);
    nir_foreach_function_impl(impl, s)
    {
        nir_metadata_require(impl, nir_metadata_loop_analysis, s->options->force_indirect_unrolling,
                             (int)s->options->force_indirect_unrolling_sampler);
        mark_bounded_list(&impl->body);
    }
}

/* What a NIR def's component stands for: an IR value with a modifier. */
struct ref {
    uint16_t v;
    uint8_t mod, set;
};

/* The retries of sgx535_fs_from_nir. */
enum {
    ARRAY_SELECTS = 1,
    UNIFORM_SELECTS = 2,
    ARRAY_LOCAL = 4,
    OUTER_GUARD = 8,
    BOUNDED_LOOPS = 16,
    /* Fetches where the quad's invalid pixels run. The backend then runs the whole program there,
     * without .skipinv, so only a program the other forms refuse takes it
     * (docs/internals/compiler/fragment.md#invalid-instances). */
    FETCH_INVALID = 32,
    /* Not for a program: its IR only names the fold candidates (sgx535_fs_nir_fold_candidates). */
    SURVEY = 64,
    /* Global code motion: what several arms compute is computed once, which can make a loop short
     * enough to unroll and so the indexes in its conditions constant. It also copies the values a
     * loop ends with, so only a program the other forms refuse takes it
     * (docs/internals/compiler/fragment.md#indexed-uniform-reads). */
    CODE_MOTION = 128,
    /* An indexed uniform in a per-pixel loop, or in its exit, as a fetch, not selects. */
    PIXEL_FETCH = 256,
    /* An if round loops becomes a first exit of each (guards_into_loops). */
    GUARDS_INTO_LOOPS = 512,
    /* ARRAY_LOCAL also for integers, Booleans and the arrays in structs. */
    ARRAY_LOCAL_ALL = 1024,
    /* Long loops stay (keep_loops_options), for a program that does not fit with them unrolled. */
    KEEP_LOOPS = 2048,
    /* Every indexed integer uniform as selects: for a read that a fetch cannot serve. */
    INTEGER_SELECTS = 4096,
    /* Integer and bool dwords leave the registers with the floats (spill). */
    INTEGER_SPILL = 8192,
    /* Those of a few elements as selects at a pixel's index too: tried before INTEGER_SELECTS, so
     * that the larger ones beside them stay fetches. */
    FEW_SELECTS = 16384,
    /* No keep_values: what they add is past what the IR holds. */
    NO_KEEPS = 32768,
    /* A table that is in memory for a standing loop's counter alone stays a variable
     * (move_arrays). */
    COUNTED_TREES = 131072,
    /* No lowering: first_form's word that its first form has such a table. */
    COUNTED_TABLES = 262144,
    /* Tables of integers and Booleans go to memory as those of floats do (from_nir). */
    INTEGER_TABLES = 524288
};

/* Constant tables of integers or Booleans that INTEGER_TABLES moves: one whose index is no constant
 * in the program's unrolled copy, and one that COUNTED_TREES makes a variable again. */
enum { INDEXED_INTEGERS = 1, COUNTED_INTEGERS = 2 };

struct bounded_loop {
    const nir_loop *loop;
    uint16_t rounds;
};
struct adapter {
    bool array_selects; /* arrays with a varying index as selects, not if-else trees */
    bool uniform_selects, integer_selects, few_selects, integer_spill;
    bool array_local; /* indexed arrays in scratch (arrays_to_local), not trees */
    bool array_local_all;
    bool counted_trees, integer_tables; /* COUNTED_TREES, INTEGER_TABLES */
    uint32_t local_stride, local_mask;  /* the scratch bytes an instance, the index mask */
    /* The block's last LOCAL_INDEX and its address (NULL: dword 0, for constant addresses), reused
     * by the accesses after it. */
    struct {
        const nir_def *address;
        uint16_t index;
        bool set;
    } local_memo;
    bool fetch_invalid;
    bool survey; /* per-pixel flow is taken as uniform flow is */
    bool code_motion;
    bool pixel_fetch;
    struct bounded_loop bounded[32]; /* the loops with a static trip bound (note_bounds) */
    unsigned bounds;
    bool guards_into_loops;
    struct sgx535_fs_nir *out;
    struct ref *def; /* [index * 4 + component] */
    unsigned defs;
    /* The components (as in def) that code behind a loop reads though no round hands them on, each
     * with a VAR (keep_values); NULL when the draw knows every loop's rounds. */
    BITSET_WORD *kept;
    const nir_loop *sure;                 /* sure_loop(), or NULL */
    bool keeps;                           /* there is one */
    uint16_t phi_var[SGX535_FS_MAX_VARS]; /* the VAR of each phi_def, a def index * 4 + component */
    unsigned phi_def[SGX535_FS_MAX_VARS], phis;
    uint16_t location_slot[VARYING_SLOT_MAX];
    uint8_t location_component[VARYING_SLOT_MAX]; /* a guest's dword in its host slot, else 0 */
    bool centroid[VARYING_SLOT_MAX];              /* read at the centroid */
    bool failed, fetches;
    bool fold_tables;  /* a table's index may be a fold candidate without a quad (move_arrays) */
    unsigned integers; /* the INDEXED_INTEGERS and COUNTED_INTEGERS that stayed variables */
    bool varying_flow;
    bool outer_retry;    /* look for an outer guard (find_outer_guard) */
    bool bounded_loops;  /* unroll per-pixel loops with a static bound (mark_bounded_loops) */
    bool keep_loops;     /* KEEP_LOOPS */
    nir_if *outer_guard; /* a per-pixel guard around uniform loops, or NULL */
    /* With uniform dwords past SA: how many of the dwords that may move stay SA registers
     * (UINT32_MAX: all), and those read from the draw's copy instead (spill). quad is the FETCH of
     * vec4 quad_group, shared by the block's reads of that vec4 that follow one another. */
    uint32_t budget, quad_group;
    BITSET_DECLARE(spill, SGX535_FS_UNIFORM_DWORDS);
    BITSET_DECLARE(floats, SGX535_FS_UNIFORM_DWORDS); /* the copy's dwords read as floats */
    uint16_t quad;
};

static bool varying_loop(const struct adapter *a, nir_loop *loop)
{
    return a->varying_flow && loop && (a->outer_guard || nir_loop_is_divergent(loop));
}

/* The innermost loop around NODE, or NULL. */
static nir_loop *enclosing_loop(nir_cf_node *node)
{
    for (nir_cf_node *p = node->parent; p; p = p->parent)
        if (p->type == nir_cf_node_loop)
            return nir_cf_node_as_loop(p);
    return NULL;
}

static bool refuse(struct adapter *a, const char *what)
{
    if (!a->failed)
        snprintf(a->out->reason, sizeof(a->out->reason), "%s", what);
    a->failed = true;
    return false;
}

static uint16_t emit(struct adapter *a, struct sgx535_fs_instruction in)
{
    if (a->out->count >= SGX535_FS_MAX_INSTRUCTIONS) {
        refuse(a, "instructions");
        return 0;
    }
    a->out->ir[a->out->count] = in;
    return (uint16_t)a->out->count++;
}

static struct ref *slot(struct adapter *a, const nir_def *d, unsigned c)
{
    return &a->def[d->index * 4u + c];
}
static void set(struct adapter *a, const nir_def *d, unsigned c, uint16_t v, uint8_t mod)
{
    *slot(a, d, c) = (struct ref){v, mod, 1};
}
static bool bind(struct adapter *a, const nir_def *d, unsigned c, struct sgx535_fs_instruction in)
{
    set(a, d, c, emit(a, in), 0);
    return !a->failed;
}
static struct ref get(struct adapter *a, const nir_def *d, unsigned c)
{
    struct ref r = *slot(a, d, c);
    if (!r.set)
        refuse(a, "value not translated");
    return r;
}

static uint16_t constant(struct adapter *a, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = bits});
}

/* Marks per-pixel ifs to flatten whatever their size; the others take the pass's limit. PER_PIXEL
 * false clears the marks. */
static void mark_ifs(nir_shader *s, bool per_pixel)
{
    if (per_pixel)
        nir_divergence_analysis(s);
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
    {
        nir_if *nif = nir_block_get_following_if(block);
        if (nif)
            nif->control = per_pixel && nir_src_is_divergent(&nif->condition)
                               ? nir_selection_control_flatten
                               : nir_selection_control_none;
    }
}

/* Runs PASS and, once every pass of the round has found nothing in turn, returns: the shader is then
 * what each of them has already seen. mark_ifs() is a change the count does not see: only
 * nir_opt_peephole_select, right behind it, reads its mark. */
#define ROUND_PASS(pass, ...)                                                                      \
    do {                                                                                           \
        bool changed = false;                                                                      \
        NIR_PASS(changed, s, pass, ##__VA_ARGS__);                                                 \
        idle = changed ? 0u : idle + 1u;                                                           \
        if (idle == count)                                                                         \
            return;                                                                                \
    } while (0)

static void optimize(nir_shader *s, bool preserve_loops)
{
    static bool (*const passes[])(nir_shader *) = {
        nir_lower_vars_to_ssa,    nir_opt_copy_prop,  nir_opt_dce,
        nir_opt_dead_cf,          nir_opt_cse,        nir_opt_algebraic,
        nir_opt_constant_folding, nir_opt_loop_unroll};
    /* A task-uniform if keeps its branch above 16 instructions a side: a taken branch costs about
     * one issue slot (measured on GMA 500), a flattened if both sides and a select per merged
     * value. */
    const nir_opt_peephole_select_options flatten = {
        .limit = 16, .indirect_load_ok = true, .expensive_alu_ok = true, .discard_ok = true};
    /* loop_unroll comes last, so that it can be left out */
    const unsigned listed = sizeof(passes) / sizeof(passes[0]) - (preserve_loops ? 1u : 0u),
                   count = listed + 4u;
    unsigned idle = 0;
    for (unsigned rounds = 0; rounds < 64; rounds++) {
        for (unsigned k = 0; k < listed; k++)
            ROUND_PASS(passes[k]);
        ROUND_PASS(nir_opt_if, 0);
        mark_ifs(s, true);
        ROUND_PASS(nir_opt_peephole_select, &flatten);
        ROUND_PASS(nir_lower_alu_to_scalar, NULL, NULL);
        ROUND_PASS(nir_lower_phis_to_scalar, NULL, NULL);
    }
}

/* A per-pixel if that optimize() leaves holds a read or a jump. Its reads then run in every pixel,
 * which also gives an implicit LOD every lane's coordinate. */
static void flatten_per_pixel_reads(nir_shader *s, bool preserve_loops)
{
    const nir_opt_peephole_select_options all = {.limit = ~0u};
    bool progress;
    nir_divergence_analysis(s);
    bool per_pixel = false;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
    {
        nir_if *nif = nir_block_get_following_if(block);
        per_pixel |= nif && nir_src_is_divergent(&nif->condition);
    }
    if (!per_pixel)
        return;
    do {
        progress = false;
        mark_ifs(s, false); /* a flatten control would bound the pass, which then moves no reads */
        NIR_PASS(progress, s, nir_opt_peephole_select, &all);
        if (progress)
            optimize(s, preserve_loops);
    } while (progress);
}

/* ---- guards round loops ---------------------------------------------------- */

static bool holds_loop(nir_cf_node *node)
{
    nir_foreach_block_in_cf_node(b, node) if (enclosing_loop(&b->cf_node) !=
                                              enclosing_loop(node)) return true;
    return false;
}

/* Whether a pixel that NIF's condition keeps out may run both its sides, the loops but for their
 * first exit: no effect but a discard, and no jump outside the loops. */
static bool guard_moves(nir_if *nif)
{
    nir_foreach_block_in_cf_node(b, &nif->cf_node) nir_foreach_instr(instr, b)
    {
        if (instr->type == nir_instr_type_jump &&
            enclosing_loop(&b->cf_node) == enclosing_loop(&nif->cf_node))
            return false;
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
        if (!(nir_intrinsic_infos[op].flags & NIR_INTRINSIC_CAN_ELIMINATE) &&
            op != nir_intrinsic_terminate && op != nir_intrinsic_terminate_if &&
            op != nir_intrinsic_demote && op != nir_intrinsic_demote_if)
            return false;
    }
    return true;
}

/* Makes TAKEN the first exit's inverse in the loops of LIST, a side of an if, and a condition of
 * the discards there. */
static void guard_side(nir_builder *b, struct exec_list *list, nir_def *taken)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_loop) {
            nir_loop *loop = nir_cf_node_as_loop(node);
            nir_block *after = nir_cf_node_as_block(nir_cf_node_next(node));
            b->cursor = nir_after_phis(nir_loop_first_block(loop));
            nir_if *leave = nir_push_if(b, nir_inot(b, taken));
            nir_jump(b, nir_jump_break);
            nir_pop_if(b, leave);
            loop->divergent_break |= taken->divergent;
            /* the value of a pixel that was never in the loop: no select behind it takes it */
            b->cursor = nir_before_impl(b->impl);
            nir_foreach_phi(phi, after)
            {
                nir_def *none = nir_undef(b, phi->def.num_components, phi->def.bit_size);
                nir_phi_src *src = nir_phi_instr_add_src(phi, nir_if_first_then_block(leave), none);
                list_addtail(&src->src.use_link, &none->uses);
            }
            continue;
        }
        nir_foreach_block_in_cf_node(block, node) nir_foreach_instr_safe(instr, block)
        {
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            const bool plain =
                in->intrinsic == nir_intrinsic_terminate || in->intrinsic == nir_intrinsic_demote;
            if (!plain && in->intrinsic != nir_intrinsic_terminate_if &&
                in->intrinsic != nir_intrinsic_demote_if)
                continue;
            b->cursor = nir_before_instr(instr);
            if (plain) {
                nir_terminate_if(b, taken);
                nir_instr_remove(instr);
            } else {
                nir_src_rewrite(&in->src[0], nir_iand(b, taken, in->src[0].ssa));
            }
        }
    }
}

/* Takes the ifs round loops out of LIST: both sides run, one behind the other, a select stands for
 * each merged value, and a pixel that would not have come to a loop leaves it before its first
 * round. ALL: LIST is outside every loop or a side of such an if. Else it is the body of a loop
 * that all pixels leave together, and only the ifs by pixel go: a loop of one of its own keeps
 * them. */
static bool guards_out_of(nir_builder *b, struct exec_list *list, bool all)
{
    bool progress = false, again;
    do {
        again = false;
        foreach_list_typed(nir_cf_node, node, node, list)
        {
            if (node->type == nir_cf_node_loop && !nir_loop_is_divergent(nir_cf_node_as_loop(node)))
                progress |= guards_out_of(b, &nir_cf_node_as_loop(node)->body, false);
            if (node->type != nir_cf_node_if || !holds_loop(node))
                continue;
            nir_if *nif = nir_cf_node_as_if(node);
            if (!guard_moves(nif) || !(all || nir_src_is_divergent(&nif->condition)))
                continue;
            nir_block *join = nir_cf_node_as_block(nir_cf_node_next(node));
            nir_def *taken = nif->condition.ssa;
            nir_cf_list side;
            guards_out_of(b, &nif->then_list, true);
            guards_out_of(b, &nif->else_list, true);
            guard_side(b, &nif->then_list, taken);
            b->cursor = nir_before_cf_node(node);
            guard_side(b, &nif->else_list, nir_inot(b, taken));
            nir_foreach_phi_safe(phi, join)
            {
                nir_def *yes =
                    nir_phi_get_src_from_block(phi, nir_if_last_then_block(nif))->src.ssa;
                nir_def *no = nir_phi_get_src_from_block(phi, nir_if_last_else_block(nif))->src.ssa;
                b->cursor = nir_after_phis(join);
                nir_def_replace(&phi->def, nir_bcsel(b, taken, yes, no));
            }
            nir_cf_extract(&side, nir_before_cf_list(&nif->then_list),
                           nir_after_cf_list(&nif->then_list));
            nir_cf_reinsert(&side, nir_before_cf_node(node));
            nir_cf_extract(&side, nir_before_cf_list(&nif->else_list),
                           nir_after_cf_list(&nif->else_list));
            nir_cf_reinsert(&side, nir_before_cf_node(node));
            nir_cf_node_remove(node);
            again = progress = true;
            break;
        }
    } while (again);
    return progress;
}

/* Moves the condition of every if round a loop into the loop, as its first exit. Per-pixel flow
 * then takes the program: its ifs stand in loops only
 * (docs/internals/compiler/fragment.md#a-guard-as-a-loops-first-exit). */
static bool guards_into_loops(nir_shader *s)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    nir_builder b = nir_builder_create(impl);
    nir_divergence_analysis(s);
    const bool progress = guards_out_of(&b, &impl->body, true);
    if (progress) {
        nir_progress(true, impl, nir_metadata_none);
        /* what a loop's body computed is no value behind it for the pixels that left at once */
        nir_repair_ssa_impl(impl);
    }
    return progress;
}

/* ---- read-only arrays ------------------------------------------------------ */

/* Whether S's read-only arrays may move to the draw's copy: not in per-pixel flow, though that
 * takes the fetches of a uniform array (uniform_fetch). That is the loops that some pixels leave
 * before others, a value read from an array counted as one of the pixel's, and every loop under a
 * branch only some pixels take or in a program retried for its outer guard. */
static bool memory_program(nir_shader *s, bool outer_guard)
{
    nir_divergence_analysis(s); /* unrolling left copies without it */
    nir_foreach_block(block, nir_shader_get_entrypoint(s))
    {
        nir_loop *loop = enclosing_loop(&block->cf_node);
        if (loop && (outer_guard || nir_loop_is_divergent(loop)))
            return false;
        for (nir_cf_node *node = loop ? loop->cf_node.parent : NULL; node; node = node->parent)
            if (node->type == nir_cf_node_if &&
                nir_src_is_divergent(&nir_cf_node_as_if(node)->condition))
                return false;
    }
    return true;
}

static bool indirect_array(nir_instr *instr)
{
    nir_deref_instr *d = instr->type == nir_instr_type_deref ? nir_instr_as_deref(instr) : NULL;
    return d && nir_deref_mode_is(d, nir_var_function_temp) &&
           d->deref_type == nir_deref_type_array && !nir_src_is_const(d->arr.index);
}

static bool has_indirect_array(const nir_shader *source)
{
    nir_foreach_function_impl(impl, source) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block) if (indirect_array(instr)) return true;
    return false;
}

/* A load of the uniform space, not of the array words above it, at an offset that is no
 * constant. */
static bool indexed_uniform(const nir_intrinsic_instr *in)
{
    return in->intrinsic == nir_intrinsic_load_uniform &&
           nir_intrinsic_base(in) < (int)MEMORY_BASE && !nir_src_is_const(in->src[0]);
}

static bool has_indexed_uniform(const nir_shader *s)
{
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(
        instr, block) if (instr->type == nir_instr_type_intrinsic &&
                          indexed_uniform(nir_instr_as_intrinsic(instr))) return true;
    return false;
}

/* Whether IN reads a uniform at a constant offset other than 0. FLOATS: nir_lower_int_to_float has
 * made the offsets floats. */
static bool constant_offset(const nir_intrinsic_instr *in, bool floats, int64_t *offset)
{
    if (in->intrinsic != nir_intrinsic_load_uniform || nir_intrinsic_base(in) >= (int)MEMORY_BASE ||
        !nir_src_is_const(in->src[0]) || !nir_src_as_uint(in->src[0]))
        return false;
    *offset = floats ? (int64_t)CLAMP(nir_src_as_float(in->src[0]), INT32_MIN, INT32_MAX)
                     : nir_src_as_int(in->src[0]);
    return true;
}

/* A constant offset joins the uniform's first dword, so that later passes find it there. */
static bool fold_uniform_offsets(nir_shader *s, bool floats)
{
    bool progress = false;
    nir_foreach_function_impl(impl, s)
    {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        {
            nir_intrinsic_instr *in;
            int64_t offset;
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            in = nir_instr_as_intrinsic(instr);
            if (!constant_offset(in, floats, &offset))
                continue;
            nir_intrinsic_set_base(in, nir_intrinsic_base(in) + (int)offset);
            b.cursor = nir_before_instr(instr);
            nir_src_rewrite(&in->src[0], nir_imm_int(&b, 0));
            progress = true;
        }
        nir_progress(progress, impl, nir_metadata_control_flow);
    }
    return progress;
}

/* Marks a compare that never sees two infinities (of integers or Booleans, or of a float with a
 * converted one) for SEQ's and SNE's imm 1. The mark is no_signed_wrap, which means nothing on a
 * compare and which CSE respects; a compare a later pass builds is unmarked, which only costs the
 * emitter's infinity handling. */
static bool mark_finite_compares(nir_builder *b, nir_alu_instr *alu, void *data)
{
    bool finite = false;
    (void)b, (void)data;
    switch (alu->op) {
    case nir_op_ieq:
    case nir_op_ine:
        finite = true;
        break;
    case nir_op_ixor:
        finite = alu->def.bit_size == 1;
        break;
    case nir_op_feq:
    case nir_op_fneu:
        for (unsigned s = 0; s < 2; s++) {
            const nir_alu_instr *x = nir_def_as_alu_or_null(alu->src[s].src.ssa);
            finite |=
                x && (x->op == nir_op_i2f32 || x->op == nir_op_u2f32 || x->op == nir_op_b2f32);
        }
        break;
    default:
        return false;
    }
    alu->no_signed_wrap = finite;
    return finite;
}

/* The integer ops nir_lower_int_to_float handles; any other is refused by name before it runs. */
static bool integer_ops_supported(nir_shader *s, char *name, size_t size)
{
    static const nir_op handled[] = {
        nir_op_mov,   nir_op_vec2,  nir_op_vec3,  nir_op_vec4,       nir_op_bcsel,
        nir_op_b2i32, nir_op_f2i32, nir_op_f2u32, nir_op_iadd,       nir_op_isub,
        nir_op_imul,  nir_op_idiv,  nir_op_iabs,  nir_op_ineg,       nir_op_imax,
        nir_op_imin,  nir_op_umax,  nir_op_umin,  nir_op_i32csel_gt, nir_op_i32csel_ge};
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        nir_alu_instr *alu;
        nir_alu_type type;
        bool ok = false;
        if (instr->type != nir_instr_type_alu)
            continue;
        alu = nir_instr_as_alu(instr);
        type = nir_alu_type_get_base_type(nir_op_infos[alu->op].output_type);
        if ((type != nir_type_int && type != nir_type_uint) || alu->def.bit_size == 1)
            continue;
        for (unsigned k = 0; k < sizeof(handled) / sizeof(handled[0]); k++)
            ok |= handled[k] == alu->op;
        if (!ok) {
            snprintf(name, size, "integer %s", nir_op_infos[alu->op].name);
            return false;
        }
    }
    return true;
}

static nir_if *find_outer_guard(struct exec_list *list);

/* Whether D is computed from constants and uniforms alone. */
static bool uniform_value(const nir_def *d, unsigned depth)
{
    const nir_instr *instr = nir_def_instr(d);
    if (instr->type == nir_instr_type_intrinsic)
        return nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_uniform &&
               nir_src_is_const(nir_instr_as_intrinsic(instr)->src[0]);
    if (instr->type != nir_instr_type_alu || !depth)
        return instr->type == nir_instr_type_load_const;
    const nir_alu_instr *alu = nir_instr_as_alu(instr);
    for (unsigned k = 0; k < nir_op_infos[alu->op].num_inputs; k++)
        if (!uniform_value(alu->src[k].src.ssa, depth - 1u))
            return false;
    return true;
}
/* Sets in INDEXED the arrays of S that have an index which is no constant, and in COUNTED those with
 * one that uniforms alone do not give, as a loop's counter. */
static void indirect_arrays(const nir_shader *s, BITSET_WORD *indexed, BITSET_WORD *counted)
{
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (!indirect_array(instr))
            continue;
        const nir_deref_instr *deref = nir_instr_as_deref(instr);
        const int number = nir_deref_instr_get_variable(deref)->data.driver_location;
        BITSET_SET(indexed, number);
        if (!uniform_value(deref->arr.index.ssa, 8))
            BITSET_SET(counted, number);
    }
}

/* One of two scalars is a compare and a select, fewer instructions than its fetch. */
enum { FEWEST_WORDS = 3 };

/* The kinds of S's integer tables in INDEXED and COUNTED that memory can take. */
static unsigned integer_tables(nir_shader *s, const BITSET_WORD *indexed,
                               const BITSET_WORD *counted)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    unsigned kinds = 0;
    nir_foreach_function_temp_variable(var, impl)
    {
        const enum glsl_base_type base = glsl_get_base_type(glsl_without_array(var->type));
        unsigned size, align;
        dword_size_align(var->type, &size, &align);
        const unsigned number = var->data.driver_location,
                       kind = BITSET_TEST(indexed, number)   ? INDEXED_INTEGERS
                              : BITSET_TEST(counted, number) ? COUNTED_INTEGERS
                                                             : 0;
        if (kind & ~kinds && glsl_type_is_array(var->type) && size >= FEWEST_WORDS &&
            size <= SGX535_FS_MAX_MEMORY_WORDS &&
            (base == GLSL_TYPE_BOOL || base == GLSL_TYPE_INT || base == GLSL_TYPE_UINT) &&
            constant_array(impl, var, NULL, 0))
            kinds |= kind;
    }
    return kinds;
}

/* Moves to A's memory the constant arrays of S that keep an index that is no constant. optimize()
 * tells on a copy, as only it unrolls whole nests and folds their indices; an array it leaves no
 * such index stays a variable, whose elements are literals. But not where a loop that still stands
 * in S counts the index: the trees of those reads would make the nest too large to unroll, while
 * the reads of memory become literals once it has (memory_literal). from_nir compares that with
 * the variable (COUNTED_TREES). The copy is not the program: an array's element counts as per-pixel
 * there, which flattens ifs that S keeps. False without memory. */
static bool move_arrays(nir_shader *s, struct adapter *a, bool preserve_loops)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    if (!has_indirect_array(s) || !memory_program(s, a->outer_retry))
        return true;
    int number = 0;
    nir_foreach_function_temp_variable(var, impl) var->data.driver_location = number++;
    const unsigned words = BITSET_WORDS(number);
    /* of the copy the arrays indexed and counted, then of S (indirect_arrays) */
    BITSET_WORD *indexed = calloc(4u * words, sizeof(*indexed));
    nir_shader *folded = indexed ? nir_shader_clone(NULL, s) : NULL;
    if (folded) {
        BITSET_WORD *counted = indexed + 3u * words;
        unroll_one_body_loops(folded);
        optimize(folded, preserve_loops);
        indirect_arrays(folded, indexed, indexed + words);
        indirect_arrays(s, indexed + 2u * words, counted);
        /* Beside a loop a table read at a uniform index would be selects, whose index is a fold
         * candidate, so the fetch's is one too. Not where loops read one of the tables as well and
         * all unroll on the copy: each value's variant would save little more than that fetch. */
        nir_foreach_block(block, impl) a->fold_tables |= enclosing_loop(&block->cf_node) != NULL;
        for (unsigned w = 0; w < words; w++)
            if (indexed[w] & counted[w] & ~indexed[words + w])
                a->fold_tables = false;
        if (!a->integer_tables)
            a->integers = integer_tables(s, indexed, counted);
        NIR_PASS(_, s, arrays_to_memory, a->out->memory, &a->out->memory_words,
                 SGX535_FS_MAX_MEMORY_WORDS, FEWEST_WORDS, indexed, a->integer_tables);
        if (!a->counted_trees)
            NIR_PASS(a->out->counted_tables, s, arrays_to_memory, a->out->memory,
                     &a->out->memory_words, SGX535_FS_MAX_MEMORY_WORDS, FEWEST_WORDS, counted,
                     a->integer_tables);
    }
    ralloc_free(folded);
    free(indexed);
    return folded != NULL;
}

/* A read of such an array at an index that has folded: the element, the index clamped as in
 * memory_load(). */
static bool memory_literal(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    const uint32_t *memory = data;
    nir_const_value value[NIR_MAX_VEC_COMPONENTS] = {{0}};
    if (in->intrinsic != nir_intrinsic_load_uniform || nir_intrinsic_base(in) < (int)MEMORY_BASE ||
        !nir_src_is_const(in->src[0]))
        return false;
    const int range = (int)nir_intrinsic_range(in), components = in->def.num_components;
    const int64_t at = CLAMP(nir_src_as_int(in->src[0]), 0, MAX2(range - components, 0));
    memory += nir_intrinsic_base(in) - (int)MEMORY_BASE + at;
    for (int c = 0; c < MIN2(range, components); c++)
        value[c].u32 = memory[c];
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_build_imm(b, in->def.num_components, 32, value));
    return true;
}

/* memory_literal() on S after an optimize(), and both again while an element is another read's index:
 * each time there is a read less, or a loop less that held it. */
static void memory_literals(nir_shader *s, const struct adapter *a, bool preserve_loops)
{
    for (bool literals = a->out->memory_words; literals;) {
        literals = false;
        NIR_PASS(literals, s, nir_shader_intrinsics_pass, memory_literal, nir_metadata_control_flow,
                 a->out->memory);
        if (literals)
            optimize(s, preserve_loops);
    }
}

/* The words of the integer and Boolean arrays that S still reads become the F32 values that
 * nir_lower_int_to_float makes of its integers. Only right before it, after the last
 * memory_literals(), whose elements are the integers themselves: F32 does not hold each. */
static void integers_to_f32(nir_shader *s, uint32_t *memory)
{
    BITSET_DECLARE(done, SGX535_FS_MAX_MEMORY_WORDS) = {0};
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
        if (in->intrinsic != nir_intrinsic_load_uniform ||
            nir_intrinsic_base(in) < (int)MEMORY_BASE ||
            nir_intrinsic_dest_type(in) == nir_type_float32)
            continue;
        const unsigned first = (unsigned)nir_intrinsic_base(in) - MEMORY_BASE;
        for (unsigned w = first; w < first + nir_intrinsic_range(in); w++) {
            const nir_const_value word = {.u32 = memory[w]};
            if (!BITSET_TEST(done, w))
                memory[w] = fui((float)word.i32);
            BITSET_SET(done, w);
        }
    }
}

/* GL cuts a depth that the program writes to 0..1 before the depth test; the ISP compares what
 * depthf gives it, a negative depth without its sign. A depth that Mesa's analysis finds in the
 * range needs no cut, nor one of an internal program (util_blitter's and st's), which copies a
 * texel of a depth texture. gl_FragCoord.z does, as a polygon offset can move it out. */
static bool cut_depth(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    const fp_class_mask outside = FP_CLASS_ANY_NEG | FP_CLASS_GT_POS_ONE | FP_CLASS_POS_INF;
    (void)data;
    if (in->intrinsic != nir_intrinsic_store_output || b->shader->info.internal ||
        nir_intrinsic_io_semantics(in).location != FRAG_RESULT_DEPTH)
        return false;
    nir_fp_analysis_state state = nir_create_fp_analysis_state(b->impl);
    const bool cut = nir_analyze_fp_class(&state, in->src[0].ssa) & outside;
    nir_free_fp_analysis_state(&state);
    if (cut) {
        b->cursor = nir_before_instr(&in->instr);
        nir_src_rewrite(&in->src[0], nir_fsat(b, in->src[0].ssa));
    }
    return cut;
}

/* The lanes of a uniform read at a constant offset outside its variable are 0. An unrolled loop has
 * such reads in rounds that no pixel reaches: of s[i + 1] in the last one, for a loop over all of
 * s. The read left has the lanes inside alone, as the constant buffer may begin with the variable.
 * Before fold_uniform_offsets, as the variable is no longer known after it. A read at offset 0
 * is the variable's own, so a uniform that a draw's buffer lacks is still refused at the draw.
 * DATA: constant_offset()'s FLOATS. */
static bool outside_uniform(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    nir_def *lane[NIR_MAX_VEC_COMPONENTS];
    int64_t offset;
    if (in->def.bit_size != 32 || !constant_offset(in, *(const bool *)data, &offset))
        return false;
    const int64_t range = nir_intrinsic_range(in); /* 0: not known; UINT32_MAX: its end is not */
    const unsigned count = in->def.num_components;
    if (!offset || !range || (offset > 0 && offset + count <= range))
        return false;
    const int64_t first = MAX2(offset, 0), end = MIN2(offset + count, range);
    b->cursor = nir_before_instr(&in->instr);
    nir_def *inside = first < end
                          ? nir_load_uniform(b, (unsigned)(end - first), 32, nir_imm_int(b, 0),
                                             .base = nir_intrinsic_base(in) + (int)first,
                                             .range = (unsigned)(range - first),
                                             .dest_type = nir_intrinsic_dest_type(in))
                          : NULL;
    for (unsigned c = 0; c < count; c++) {
        const int64_t at = offset + c;
        lane[c] = at < first || at >= end ? nir_imm_int(b, 0)
                                          : nir_channel(b, inside, (unsigned)(at - first));
    }
    nir_def_replace(&in->def, nir_vec(b, lane, count));
    return true;
}

/* A read, or a size query, of an array of samplers at an index that is no constant: one of each
 * element, and selects by the index. An index past the array is undefined in GLSL. RANGES: what
 * nir_unsigned_upper_bound knows; the state tracker holds the index under the array's length. */
static bool sampler_selects(nir_builder *b, nir_tex_instr *t, void *ranges)
{
    nir_def *index = NULL, *value = NULL;
    for (unsigned s = 0; s < t->num_srcs; s++)
        if (t->src[s].src_type == nir_tex_src_texture_offset)
            index = t->src[s].src.ssa;
    if (!index)
        return false;
    const uint32_t last = nir_unsigned_upper_bound(b->shader, ranges, nir_get_scalar(index, 0));
    if (last >= SGX535_FS_MAX_SAMPLERS || t->texture_index + last >= SGX535_FS_MAX_SAMPLERS ||
        t->sampler_index + last >= SGX535_FS_MAX_SAMPLERS)
        return false;
    b->cursor = nir_before_instr(&t->instr);
    for (unsigned k = last + 1u; k-- > 0;) {
        nir_tex_instr *one = nir_instr_as_tex(nir_instr_clone(b->shader, &t->instr));
        nir_builder_instr_insert(b, &one->instr);
        for (unsigned s = one->num_srcs; s-- > 0;)
            if (one->src[s].src_type == nir_tex_src_texture_offset ||
                one->src[s].src_type == nir_tex_src_sampler_offset)
                nir_tex_instr_remove_src(one, s);
        one->texture_index += k;
        one->sampler_index += k;
        value = value ? nir_bcsel(b, nir_ieq_imm(b, index, k), &one->def, value) : &one->def;
    }
    nir_def_replace(&t->def, value);
    return true;
}

/* Notes the static trip bounds of IMPL's loops. */
static void note_bounds(struct adapter *a, nir_function_impl *impl)
{
    nir_foreach_block(block, impl)
    {
        const nir_loop *loop = enclosing_loop(&block->cf_node);
        if (loop && block == nir_loop_first_block((nir_loop *)loop) && loop->info &&
            loop->info->limiting_terminator && a->bounds < ARRAY_SIZE(a->bounded))
            a->bounded[a->bounds++] =
                (struct bounded_loop){loop, (uint16_t)MIN2(loop->info->max_trip_count, UINT16_MAX)};
    }
}

/* The values of a loop that a walk (computed) has seen, and those that every round has alike. */
struct round_values {
    nir_loop *loop;
    BITSET_WORD *seen, *steady;
};
static bool steady(nir_def *v, const struct round_values *w)
{
    return !inside_loop(v, w->loop) || BITSET_TEST(w->steady, v->index);
}
static bool source_steady(nir_src *src, void *data)
{
    return steady(src->ssa, data);
}

/* A literal, a uniform or an input that W's loop loads, and what it calculates from these and from
 * values from before it. */
static void note_steady(const struct round_values *w)
{
    nir_foreach_block_in_cf_node(block, &w->loop->cf_node) nir_foreach_instr(in, block)
    {
        nir_def *v = nir_instr_def(in);
        if (v &&
            (in->type == nir_instr_type_load_const || in->type == nir_instr_type_alu ||
             (in->type == nir_instr_type_intrinsic &&
              nir_intrinsic_can_reorder(nir_instr_as_intrinsic(in)))) &&
            nir_foreach_src(in, source_steady, (void *)w))
            BITSET_SET(w->steady, v->index);
    }
}

/* Whether V is TOP, a phi at the top of W's loop, with steady values added to it and multiplied by
 * it, or steady itself. */
static bool counts_on(nir_def *v, const nir_def *top, const struct round_values *w)
{
    while (v != top && !steady(v, w)) {
        nir_alu_instr *alu =
            nir_def_instr(v)->type == nir_instr_type_alu ? nir_def_as_alu(v) : NULL;
        if (!alu || (alu->op != nir_op_iadd && alu->op != nir_op_fadd && alu->op != nir_op_isub &&
                     alu->op != nir_op_fsub && alu->op != nir_op_imul && alu->op != nir_op_fmul))
            return false;
        const bool second = steady(alu->src[0].src.ssa, w);
        if (!second && !steady(alu->src[1].src.ssa, w))
            return false;
        v = alu->src[second].src.ssa;
    }
    return true;
}

static bool computed(nir_def *v, const struct round_values *w);
static bool source_holds(nir_src *src, void *data)
{
    return !computed(src->ssa, data);
}
/* Whether the rounds of W's loop compute V from one another. Not so a value from before the loop, a
 * counter (counts_on), or what is fetched or calculated by these alone. A texel counts as computed,
 * as a march along a ray reads one, and so does what flow in the loop chooses. */
static bool computed(nir_def *v, const struct round_values *w)
{
    nir_instr *in = nir_def_instr(v);
    if (!inside_loop(v, w->loop) || BITSET_TEST(w->seen, v->index))
        return false;
    BITSET_SET(w->seen, v->index);
    if (in->type == nir_instr_type_phi) {
        if (in->block != nir_loop_first_block(w->loop))
            return true;
        nir_foreach_phi_src(src, nir_instr_as_phi(in))
        {
            if (!counts_on(src->src.ssa, v, w))
                return true;
        }
        return false;
    }
    if (in->type == nir_instr_type_tex || (in->type == nir_instr_type_intrinsic &&
                                           !nir_intrinsic_can_reorder(nir_instr_as_intrinsic(in))))
        return true;
    return !nir_foreach_src(in, source_holds, (void *)w);
}

/* Whether a pixel may leave a per-pixel loop of IMPL on a value that the rounds compute. Such an
 * exit (a fractal, an iteration that converges, a march) usually comes long before the bound; one
 * on the counter alone comes after a known share of the rounds. */
static bool exits_on_computed(nir_function_impl *impl)
{
    const unsigned words = BITSET_WORDS(impl->ssa_alloc);
    BITSET_WORD *seen = calloc(words, 2 * sizeof(*seen));
    bool found = false;
    nir_foreach_block(block, impl)
    {
        nir_loop *loop = enclosing_loop(&block->cf_node);
        nir_instr *last = nir_block_last_instr(block);
        if (!seen || found || !loop || !nir_loop_is_divergent(loop) || !last ||
            last->type != nir_instr_type_jump || nir_instr_as_jump(last)->type != nir_jump_break)
            continue;
        memset(seen, 0, 2 * words * sizeof(*seen));
        const struct round_values w = {loop, seen, seen + words};
        note_steady(&w);
        for (nir_cf_node *n = block->cf_node.parent; n != &loop->cf_node; n = n->parent)
            found |= computed(nir_cf_node_as_if(n)->condition.ssa, &w);
    }
    free(seen);
    return found;
}

/* trunc(x) as the floor of |x| with the sign of x. */
static bool truncations(nir_builder *b, nir_alu_instr *alu, void *data)
{
    nir_def *x, *whole;
    (void)data;
    if (alu->op != nir_op_ftrunc)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    x = nir_ssa_for_alu_src(b, alu, 0);
    whole = nir_ffloor(b, nir_fabs(b, x));
    nir_def_replace(&alu->def, nir_bcsel(b, nir_flt_imm(b, x, 0.0), nir_fneg(b, whole), whole));
    return true;
}

/* A shader and, while its forms are tried, what most of them begin with: FIRST, begun() of an adapter
 * without a choice for it, and what that left in the adapter. */
struct source {
    const nir_shader *nir;
    uint8_t core; /* enum sgx_use_core, whose programs its trials are */
    bool once;    /* no try follows */
    bool again;   /* one has */
    nir_shader *first;
    uint32_t *memory, memory_words; /* the memory is FIRST's */
    bool fold_tables, counted_tables;
    unsigned integers; /* the kinds of integer tables that any form left as variables */
};

/* A copy of SOURCE lowered up to its first optimize(), or NULL without memory. */
static nir_shader *begun(const nir_shader *source, struct adapter *a, bool *outer_guard)
{
    nir_shader *s = nir_shader_clone(NULL, source);
    nir_lower_tex_options tex = {
        .lower_txp = ~0u, .lower_rect = true, .lower_1d = true, .lower_txd = true};
    if (!s)
        return NULL;
    s->options = a->keep_loops ? &keep_loops_options : &options;
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    nir_divergence_analysis(s);
    const bool preserve_loops =
        a->outer_retry && find_outer_guard(&nir_shader_get_entrypoint(s)->body) != NULL;
    *outer_guard = preserve_loops;
    /* Unrolling goes first: constant memory stays out of per-pixel loops, and an unrolled loop's
     * accesses need no trees. */
    NIR_PASS(_, s, nir_lower_continue_constructs);
    if (a->bounded_loops)
        mark_bounded_loops(s);
    if (!preserve_loops)
        NIR_PASS(_, s, nir_opt_loop_unroll);
    if (!move_arrays(s, a, preserve_loops)) {
        ralloc_free(s);
        return NULL;
    }
    /* Only a program the trees do not hold comes here, so no array to move is a refusal. */
    if (a->array_local) {
        unsigned words = 0;
        NIR_PASS(_, s, arrays_to_local, &words, a->array_local_all);
        if (!words || !sgx535_use_local_stride_in_range(4u * words)) {
            refuse(a, words ? "scratch stride" : "no array for scratch");
            return s;
        }
        a->local_stride = 4u * words;
        a->local_mask = util_next_power_of_two(words) - 1u;
    }
    if (a->array_selects) {
        bool no_memory = false;
        NIR_PASS(_, s, arrays_to_selects, &no_memory);
        if (no_memory) {
            refuse(a, "memory");
            return s;
        }
    }
    NIR_PASS(_, s, nir_lower_indirect_derefs_to_if_else_trees, nir_var_function_temp, UINT32_MAX);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    uint32_t rectangles = sgx535_nir_rectangles(s);
    NIR_PASS(_, s, nir_shader_tex_pass, sgx535_nir_gradient_level, nir_metadata_control_flow,
             &rectangles);
    NIR_PASS(_, s, nir_lower_tex, &tex);
    struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
    if (!ranges) {
        ralloc_free(s);
        return NULL;
    }
    NIR_PASS(_, s, nir_shader_tex_pass, sampler_selects, nir_metadata_control_flow, ranges);
    _mesa_hash_table_destroy(ranges, NULL);
    NIR_PASS(_, s, nir_shader_alu_pass, sgx535_nir_lower_sincos, nir_metadata_control_flow, NULL);
    NIR_PASS(_, s, nir_lower_alu_to_scalar, NULL, NULL);
    NIR_PASS(_, s, nir_lower_load_const_to_scalar);
    unroll_one_body_loops(s);
    optimize(s, preserve_loops);
    return s;
}

static bool has_loop(const nir_shader *source)
{
    nir_foreach_function_impl(impl, source) nir_foreach_block(block, impl)
    {
        if (enclosing_loop(&block->cf_node))
            return true;
    }
    return false;
}

/* begun() of SOURCE, once for all the tries that no choice of the adapter A sets apart there: each
 * takes a clone of its own. */
static nir_shader *begun_once(struct source *source, struct adapter *a, bool *preserve_loops)
{
    struct sgx535_fs_nir *out = a->out;
    const bool alike = !a->keep_loops && !a->outer_retry && !a->bounded_loops && !a->array_local &&
                       !a->array_selects && !a->counted_trees && !a->integer_tables;
    if (alike && source->first) {
        *preserve_loops = false;
        a->fold_tables = source->fold_tables;
        out->counted_tables = source->counted_tables;
        out->memory_words = source->memory_words;
        memcpy(out->memory, source->memory, source->memory_words * sizeof(*out->memory));
        return nir_shader_clone(NULL, source->first);
    }
    nir_shader *s = begun(source->nir, a, preserve_loops);
    source->integers |= a->integers;
    /* what has neither a loop nor an indexed uniform left is seldom tried again: its second try
     * would keep it */
    if (alike && s && !a->failed && !source->once &&
        (source->again || has_loop(s) || has_indexed_uniform(s))) {
        nir_shader *first = nir_shader_clone(NULL, s);
        uint32_t *memory =
            first ? ralloc_memdup(first, out->memory, out->memory_words * sizeof(*out->memory))
                  : NULL;
        if (memory) {
            source->first = first;
            source->memory = memory;
            source->memory_words = out->memory_words;
            source->counted_tables = out->counted_tables;
            source->fold_tables = a->fold_tables;
        } else {
            ralloc_free(first);
        }
    }
    source->again |= alike;
    return s;
}

static nir_shader *lowered(struct source *source, struct adapter *a)
{
    bool preserve_loops;
    nir_shader *s = begun_once(source, a, &preserve_loops);
    if (!s || a->failed)
        return s;
    if (a->code_motion) {
        NIR_PASS(_, s, nir_opt_gcm, true);
        optimize(s, preserve_loops);
    }
    if (a->guards_into_loops) {
        bool moved = false;
        NIR_PASS(moved, s, guards_into_loops);
        if (!moved) { /* no form of its own: retry() keeps the one before, with its reason */
            a->failed = true;
            return s;
        }
        optimize(s, preserve_loops);
    }
    memory_literals(s, a, preserve_loops);
    /* After optimize(), once the offsets of the unrolled loops have folded. */
    bool floats = false, outside = false;
    NIR_PASS(outside, s, nir_shader_intrinsics_pass, outside_uniform, nir_metadata_control_flow,
             &floats);
    if (outside)
        optimize(s, preserve_loops);
    /* After optimize(), once the constants of the unrolled loops have folded. The offsets are
     * dwords. */
    const bool indexed = has_indexed_uniform(s);
    if (indexed) {
        bool same = false, selects = false;
        /* An unrolled loop leaves phis whose sources are one constant. An index made of them is
         * the same in every pixel, or a constant. */
        NIR_PASS(same, s, nir_opt_remove_phis);
        if (same)
            optimize(s, preserve_loops);
        NIR_PASS(selects, s, uniform_selects,
                 a->uniform_selects   ? READS_ALL
                 : a->integer_selects ? READS_PAIRS
                 : a->few_selects     ? READS_FEW
                                      : READS_FEW_UNIFORM,
                 false, NULL);
        if (selects)
            optimize(s, preserve_loops);
    }
    if (outside || indexed) /* these may have folded an index of a table, too */
        memory_literals(s, a, preserve_loops);
    NIR_PASS(_, s, fold_uniform_offsets, floats);
    NIR_PASS(_, s, nir_shader_alu_pass, sgx535_nir_lower_sign_bits, nir_metadata_control_flow,
             NULL);
    NIR_PASS(_, s, nir_shader_alu_pass, sgx535_nir_lower_idiv, nir_metadata_control_flow, NULL);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_lower_flrp, 32, false);
    if (!integer_ops_supported(s, a->out->reason, sizeof(a->out->reason))) {
        a->failed = true;
        return s;
    }
    /* after an optimize(), which shows the ranges, and before the one that lowers the cut */
    NIR_PASS(_, s, nir_shader_intrinsics_pass, cut_depth, nir_metadata_control_flow, NULL);
    NIR_PASS(_, s, nir_shader_alu_pass, mark_finite_compares, nir_metadata_all, NULL);
    /* A loop's analysis needs its integers, and the later passes keep the loops. */
    nir_foreach_function_impl(impl, s)
    {
        nir_metadata_require(impl, nir_metadata_loop_analysis, s->options->force_indirect_unrolling,
                             (int)s->options->force_indirect_unrolling_sampler);
        note_bounds(a, impl);
        nir_metadata_require(impl, nir_metadata_divergence);
        a->out->leaves_early = exits_on_computed(impl);
    }
    if (a->out->memory_words)
        integers_to_f32(s, a->out->memory);
    NIR_PASS(_, s, nir_lower_int_to_float);
    optimize(s, preserve_loops);
    bool cut = false;
    NIR_PASS(cut, s, nir_shader_alu_pass, truncations, nir_metadata_control_flow, NULL);
    if (cut)
        optimize(s, preserve_loops);
    flatten_per_pixel_reads(s, preserve_loops);
    /* Fuses a product that is only added into an FMAD, precise adds excepted. The USSE's FMAD
     * rounds the product before the add, so only the sign of a zero sum can change
     * (docs/internals/compiler/fragment.md#fmad-fusion-and-reads). */
    bool fused;
    do {
        fused = false;
        NIR_PASS(fused, s, nir_opt_algebraic_late);
        NIR_PASS(_, s, nir_opt_constant_folding);
        NIR_PASS(_, s, nir_opt_copy_prop);
        NIR_PASS(_, s, nir_opt_dce);
    } while (fused);
    /* Again after the last constant folding: a large nest's offsets can fold only here, as each
     * optimize() ends after so many rounds. */
    floats = true;
    NIR_PASS(_, s, nir_shader_intrinsics_pass, outside_uniform, nir_metadata_control_flow, &floats);
    NIR_PASS(_, s, fold_uniform_offsets, floats);
    NIR_PASS(_, s, nir_shader_alu_pass, logic_to_select, nir_metadata_control_flow, NULL);
    if (a->array_selects)
        NIR_PASS(_, s, compare_per_select);
    /* Booleans become floats once, after the control-flow and algebraic passes, which add 1-bit
     * conditions. */
    NIR_PASS(_, s, nir_lower_bool_to_float, true);
    NIR_PASS(_, s, nir_opt_copy_prop);
    NIR_PASS(_, s, nir_lower_load_const_to_scalar);
    NIR_PASS(_, s, nir_opt_dce);
    nir_divergence_analysis(s);
    nir_foreach_function_impl(impl, s) nir_index_ssa_defs(impl);
    return s;
}

/* ---- inputs ------------------------------------------------------------------------- */

static bool is_input(const nir_intrinsic_instr *in)
{
    return in->intrinsic == nir_intrinsic_load_interpolated_input ||
           in->intrinsic == nir_intrinsic_load_input;
}

/* Whether location L may host a guest. The colours take the draw's shade model and may iterate as
 * bytes, and gl_PointCoord is the sprite's. */
static bool host_location(unsigned l)
{
    return (l >= VARYING_SLOT_TEX0 && l <= VARYING_SLOT_TEX7) || l >= VARYING_SLOT_VAR0;
}

/* Assigns TC slots in location order after gl_PointCoord, since the ISP fills a sprite's TC0 and
 * nothing else (HW-PNT-001). A program that needs more than ten slots moves one-component fog or
 * generic varyings into dwords other coordinates do not read
 * (docs/internals/compiler/vertex.md#more-than-ten-varyings). */
static bool varyings(struct adapter *a, nir_function_impl *impl)
{
    uint8_t used[VARYING_SLOT_MAX] = {0}, flat[VARYING_SLOT_MAX] = {0},
            smooth[VARYING_SLOT_MAX] = {0}, read[VARYING_SLOT_MAX] = {0};
    uint16_t host[VARYING_SLOT_MAX];
    bool hosts[VARYING_SLOT_MAX] = {false};
    unsigned slots = 0, needed = 0;
    const bool colours_first = sgx_use_target[a->out->key.core].flat_colours;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        nir_intrinsic_instr *in;
        unsigned location, end;
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        in = nir_instr_as_intrinsic(instr);
        if (!is_input(in))
            continue;
        location = nir_intrinsic_io_semantics(in).location;
        if (location >= VARYING_SLOT_MAX || nir_intrinsic_io_semantics(in).num_slots != 1 ||
            !nir_src_is_const(in->src[in->intrinsic == nir_intrinsic_load_interpolated_input]) ||
            nir_src_as_uint(in->src[in->intrinsic == nir_intrinsic_load_interpolated_input]) ||
            in->def.bit_size != 32)
            return refuse(a, "input form");
        if (location == VARYING_SLOT_POS || location == VARYING_SLOT_FACE)
            continue;
        end = nir_intrinsic_component(in) + in->def.num_components;
        if (end > used[location])
            used[location] = (uint8_t)end;
        read[location] |=
            (uint8_t)(nir_def_components_read(&in->def) << nir_intrinsic_component(in));
        if (in->intrinsic == nir_intrinsic_load_input)
            flat[location] = 1;
        else {
            nir_intrinsic_instr *bary = nir_src_as_intrinsic(in->src[0]);
            if (!bary || (bary->intrinsic != nir_intrinsic_load_barycentric_pixel &&
                          bary->intrinsic != nir_intrinsic_load_barycentric_centroid))
                return refuse(a, "interpolation qualifier");
            if (nir_intrinsic_interp_mode(bary) == INTERP_MODE_NOPERSPECTIVE)
                return refuse(a, "noperspective");
            if (nir_intrinsic_interp_mode(bary) == INTERP_MODE_FLAT)
                flat[location] = 1;
            else
                smooth[location] = 1;
            if (bary->intrinsic == nir_intrinsic_load_barycentric_centroid)
                a->centroid[location] = true;
        }
    }
    for (unsigned l = 0; l < VARYING_SLOT_MAX; l++) {
        host[l] = NO_VALUE;
        a->location_component[l] = 0;
        if (!used[l])
            continue;
        if (flat[l] && smooth[l])
            return refuse(a, "flat and smooth reads of one varying");
        /* Without a flat iteration for it, smooth: a flat input is alike on every vertex, or a
         * colour, which the draw's shade model makes flat. */
        if (colours_first)
            flat[l] = 0;
        needed++;
    }
    /* guests, last location first, each in the first host with r or q free */
    for (unsigned g = VARYING_SLOT_MAX; needed > SGX535_FS_MAX_VARYINGS && g-- > 0;) {
        if (used[g] != 1 || (g != VARYING_SLOT_FOGC && g < VARYING_SLOT_VAR0))
            continue;
        for (unsigned h = 0; h < VARYING_SLOT_MAX && host[g] == NO_VALUE; h++) {
            if (used[h] < 3 || !host_location(h) || hosts[h] || flat[h] != flat[g])
                continue;
            for (unsigned c = 2; c < 4 && host[g] == NO_VALUE; c++)
                if (!(read[h] >> c & 1u)) {
                    host[g] = (uint16_t)h;
                    a->location_component[g] = (uint8_t)c;
                    hosts[h] = true;
                    needed--;
                }
        }
    }
    for (unsigned i = 0; i < VARYING_SLOT_MAX; i++) {
        unsigned l = i == 0 ? VARYING_SLOT_PNTC : i <= VARYING_SLOT_PNTC ? i - 1 : i;
        /* the back colours right behind the front ones, before the fog and the coordinates */
        if (colours_first && l >= VARYING_SLOT_FOGC && l <= VARYING_SLOT_BFC1)
            l = l < VARYING_SLOT_FOGC + 2 ? VARYING_SLOT_BFC0 + (l - VARYING_SLOT_FOGC) : l - 2;
        a->location_slot[l] = NO_VALUE;
        if (!used[l] || host[l] != NO_VALUE)
            continue;
        if (slots == SGX535_FS_MAX_VARYINGS)
            return refuse(a, "more than 10 varyings");
        a->location_slot[l] = (uint16_t)slots;
        a->out->varying_location[slots] = (uint16_t)l;
        /* a coordinate of three components takes four dwords (UVST) and one of one component two
         * (UV), so those after it keep their place (HW-TEX-003) */
        const bool colour = l == VARYING_SLOT_COL0 || l == VARYING_SLOT_COL1 ||
                            l == VARYING_SLOT_BFC0 || l == VARYING_SLOT_BFC1;
        const unsigned size = used[l] == 3 || (colours_first && colour) ? 4
                              : used[l] == 1                            ? 2
                                                                        : used[l];
        a->out->key.varying[slots] = (struct sgx535_fs_varying){
            flat[l] ? SGX535_FS_FLAT : SGX535_FS_SMOOTH, (uint8_t)size, 0};
        slots++;
    }
    for (unsigned l = 0; l < VARYING_SLOT_MAX; l++) {
        if (host[l] == NO_VALUE)
            continue;
        a->location_slot[l] = a->location_slot[host[l]];
        a->out->guest[a->location_slot[l]] =
            (struct sgx535_fs_guest){(uint16_t)l, a->location_component[l]};
    }
    return true;
}

/* ---- instructions ---------------------------------------------------------------- */

static struct ref alu_src(struct adapter *a, nir_alu_instr *alu, unsigned i)
{
    return get(a, alu->src[i].src.ssa, alu->src[i].swizzle[0]);
}

/* Whether a texture, a compare or a vector, of an output for one, reads D: none of them takes a
 * modifier for free. */
static bool read_plain(const nir_def *d)
{
    nir_foreach_use(src, d)
    {
        const nir_instr *user = nir_src_use_instr(src);
        if (user->type == nir_instr_type_tex)
            return true;
        if (user->type != nir_instr_type_alu)
            continue;
        switch (nir_instr_as_alu(user)->op) {
        case nir_op_slt:
        case nir_op_sge:
        case nir_op_seq:
        case nir_op_sne:
        case nir_op_vec2:
        case nir_op_vec3:
        case nir_op_vec4:
            return true;
        default:
            break;
        }
    }
    return false;
}

static bool alu(struct adapter *a, nir_alu_instr *alu)
{
    static const nir_op from[] = {
        [SGX535_FS_ADD] = nir_op_fadd,   [SGX535_FS_MUL] = nir_op_fmul,
        [SGX535_FS_MAD] = nir_op_ffma,   [SGX535_FS_MIN] = nir_op_fmin,
        [SGX535_FS_MAX] = nir_op_fmax,   [SGX535_FS_RCP] = nir_op_frcp,
        [SGX535_FS_RSQ] = nir_op_frsq,   [SGX535_FS_LOG2] = nir_op_flog2,
        [SGX535_FS_EXP2] = nir_op_fexp2, [SGX535_FS_FRACT] = nir_op_ffract,
        [SGX535_FS_SLT] = nir_op_slt,    [SGX535_FS_SGE] = nir_op_sge,
        [SGX535_FS_SEQ] = nir_op_seq,    [SGX535_FS_SNE] = nir_op_sne,
        [SGX535_FS_SEL] = nir_op_fcsel};
    nir_def *d = &alu->def;
    struct ref r;
    if (d->bit_size != 32)
        return refuse(a, "not 32-bit");
    switch (alu->op) {
    case nir_op_mov:
    case nir_op_vec2:
    case nir_op_vec3:
    case nir_op_vec4:
        for (unsigned c = 0; c < d->num_components; c++) {
            r = alu->op == nir_op_mov ? get(a, alu->src[0].src.ssa, alu->src[0].swizzle[c])
                                      : alu_src(a, alu, c);
            set(a, d, c, r.v, r.mod);
        }
        return !a->failed;
    case nir_op_fneg:
        r = alu_src(a, alu, 0);
        set(a, d, 0, r.v, (uint8_t)(r.mod ^ SGX535_USE_NEG));
        return !a->failed;
    case nir_op_fabs:
        r = alu_src(a, alu, 0);
        set(a, d, 0, r.v, SGX535_USE_ABS);
        return !a->failed;
    /* Of one instruction, which leaves no sum for a pass to regroup: ceil(x) is -0 - floor(-x),
     * floor(x) its negative at -x, which one move makes for all reads where read_plain finds one
     * (docs/internals/compiler/fragment.md#integer-arithmetic). */
    case nir_op_ffloor:
    case nir_op_fceil: {
        const uint8_t negate = alu->op == nir_op_fceil ? SGX535_USE_NEG : 0;
        r = alu_src(a, alu, 0);
        r.v = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_FRACT,
                                                     .src = {r.v},
                                                     .mod = {(uint8_t)(r.mod ^ negate)},
                                                     .imm = 1});
        if (!negate && read_plain(d))
            return bind(a, d, 0,
                        (struct sgx535_fs_instruction){
                            .op = SGX535_FS_MOV, .src = {r.v}, .mod = {SGX535_USE_NEG}});
        set(a, d, 0, r.v, negate ^ SGX535_USE_NEG);
        return !a->failed;
    }
    default:
        break;
    }
    if (d->num_components != 1)
        return refuse(a, "vector ALU");
    for (uint8_t op = SGX535_FS_ADD; op <= SGX535_FS_SEL; op++) {
        struct sgx535_fs_instruction in = {.op = op};
        if (!from[op] || from[op] != alu->op)
            continue;
        for (unsigned s = 0; s < nir_op_infos[alu->op].num_inputs; s++) {
            r = alu_src(a, alu, s);
            in.src[s] = r.v, in.mod[s] = r.mod;
        }
        in.imm = (op == SGX535_FS_SEQ || op == SGX535_FS_SNE) && alu->no_signed_wrap;
        /* Of a value and itself, a test for a NaN: |x| >= 0 fails for that alone, and max(|x|, -1)
         * is below 0 for that alone, as MAX returns the other operand. */
        if ((op == SGX535_FS_SEQ || op == SGX535_FS_SNE) && in.src[0] == in.src[1] &&
            in.mod[0] == in.mod[1]) {
            const uint16_t zero = constant(a, 0.0f);
            if (op == SGX535_FS_SEQ)
                in = (struct sgx535_fs_instruction){
                    .op = SGX535_FS_SGE, .src = {in.src[0], zero}, .mod = {SGX535_USE_ABS}};
            else
                in = (struct sgx535_fs_instruction){
                    .op = SGX535_FS_SLT,
                    .src = {emit(a,
                                 (struct sgx535_fs_instruction){
                                     .op = SGX535_FS_MAX,
                                     .src = {in.src[0], constant(a, 1.0f)},
                                     .mod = {SGX535_USE_ABS, SGX535_USE_NEG}}),
                            zero}};
        }
        return !a->failed && bind(a, d, 0, in);
    }
    return refuse(a, nir_op_infos[alu->op].name);
}

static bool lanes(struct adapter *a, const nir_def *d, uint8_t op, uint16_t v)
{
    for (unsigned c = 0; c < d->num_components && c < 4; c++)
        bind(a, d, c, (struct sgx535_fs_instruction){.op = op, .comp = (uint8_t)c, .src = {v}});
    return !a->failed;
}

/* The TEX of T in *READ, whose lanes the caller binds; NO_VALUE for a size query, which binds its
 * own. */
static bool tex(struct adapter *a, nir_tex_instr *t, uint16_t *read)
{
    struct sgx535_fs_instruction in = {.op = SGX535_FS_TEX};
    int coord = nir_tex_instr_src_index(t, nir_tex_src_coord);
    int lod =
        nir_tex_instr_src_index(t, t->op == nir_texop_txb ? nir_tex_src_bias : nir_tex_src_lod);
    *read = NO_VALUE;
    if (t->op == nir_texop_txs) {
        /* The size of level 0 of unit texture_index, which the draw then captures like a sampled
         * one. A texture chosen at run time is refused. */
        int l = nir_tex_instr_src_index(t, nir_tex_src_lod);
        for (unsigned s = 0; s < t->num_srcs; s++)
            if (t->src[s].src_type != nir_tex_src_lod &&
                t->src[s].src_type != nir_tex_src_texture_deref &&
                t->src[s].src_type != nir_tex_src_sampler_deref)
                return refuse(a, "dynamic texture size query");
        if (l < 0 || !nir_src_is_const(t->src[l].src) || nir_src_as_uint(t->src[l].src) ||
            t->is_array || t->def.num_components > 3 || t->texture_index >= SGX535_FS_MAX_SAMPLERS)
            return refuse(a, "texture size query");
        for (unsigned c = 0; c < t->def.num_components; c++)
            bind(a, &t->def, c,
                 (struct sgx535_fs_instruction){.op = SGX535_FS_TEXSIZE,
                                                .index = (uint16_t)t->texture_index,
                                                .comp = (uint8_t)c});
        a->out->sampler_mask |= 1u << t->texture_index;
        return !a->failed;
    }
    if (t->op != nir_texop_tex && t->op != nir_texop_txb && t->op != nir_texop_txl)
        return refuse(a, "texture op");
    if (t->is_array || coord < 0 || t->def.bit_size != 32 ||
        t->sampler_index >= SGX535_FS_MAX_SAMPLERS)
        return refuse(a, "texture form");
    for (unsigned s = 0; s < t->num_srcs; s++) {
        nir_tex_src_type type = t->src[s].src_type;
        if (type != nir_tex_src_coord && type != nir_tex_src_bias && type != nir_tex_src_lod &&
            type != nir_tex_src_comparator && type != nir_tex_src_texture_deref &&
            type != nir_tex_src_sampler_deref)
            return refuse(a, "texture source");
    }
    switch (t->sampler_dim) {
    case GLSL_SAMPLER_DIM_2D:       /* 1D too, by nir_lower_tex */
    case GLSL_SAMPLER_DIM_EXTERNAL: /* an RGB EGLImage: st/mesa binds a PIPE_TEXTURE_2D view */
        in.dim = 2;
        break;
    case GLSL_SAMPLER_DIM_3D:
    case GLSL_SAMPLER_DIM_CUBE:
        in.dim = 3;
        break;
    default:
        return refuse(a, "sampler dimension");
    }
    for (unsigned c = 0; c < in.dim; c++) {
        struct ref r = get(a, t->src[coord].src.ssa, c);
        in.src[c] = r.v, in.mod[c] = r.mod;
    }
    if (t->op != nir_texop_tex) {
        struct ref r;
        if (lod < 0)
            return refuse(a, "texture LOD");
        r = get(a, t->src[lod].src.ssa, 0);
        in.src[in.dim] = r.v, in.mod[in.dim] = r.mod;
        in.comp = t->op == nir_texop_txb ? SGX535_FS_TEX_BIAS : SGX535_FS_TEX_LOD;
    }
    if (t->is_shadow) {
        /* the reference follows the coordinates and LOD; the function is in the variant's key */
        int ref = nir_tex_instr_src_index(t, nir_tex_src_comparator);
        unsigned k = in.dim + (in.comp != SGX535_FS_TEX_IMPLICIT ? 1u : 0u);
        struct ref r;
        if (ref < 0 || k > 3)
            return refuse(a, "shadow texture form");
        r = get(a, t->src[ref].src.ssa, 0);
        in.src[k] = r.v, in.mod[k] = r.mod, in.imm = 1;
    }
    in.index = (uint16_t)t->sampler_index;
    in.use = sgx_use_target[a->out->key.core].point_reads_in_use &&
             a->out->ir[in.src[0]].op == SGX535_FS_INPUT &&
             a->out->ir[in.src[0]].index == a->location_slot[VARYING_SLOT_PNTC];
    a->out->sampler_mask |= 1u << t->sampler_index;
    if (a->failed)
        return false;
    *read = emit(a, in);
    return !a->failed;
}

/* D from a FETCH of the draw's copy at FIRST plus the F32 index R clamped to [0, TOP]: an index out
 * of range reads the variable's first or last dwords. TABLE: of the program's own array words. The
 * MAX is never left out, as a negative F32 must not reach the index conversion. */
static bool indexed_fetch(struct adapter *a, const nir_def *d, struct ref r, unsigned first,
                          unsigned top, bool table)
{
    uint16_t index =
        emit(a, (struct sgx535_fs_instruction){
                    .op = SGX535_FS_MIN, .src = {r.v, constant(a, (float)top)}, .mod = {r.mod}});
    index = emit(
        a, (struct sgx535_fs_instruction){.op = SGX535_FS_MAX, .src = {index, constant(a, 0.0f)}});
    if (first)
        index = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_ADD,
                                                       .src = {index, constant(a, (float)first)}});
    index = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_FETCH,
                                                   .index = table && a->fold_tables,
                                                   .src = {index},
                                                   .imm = a->fetch_invalid});
    a->fetches = true;
    return lanes(a, d, SGX535_FS_FETCHC, index);
}

/* A load of the program's own array words. */
static bool memory_load(struct adapter *a, nir_intrinsic_instr *in)
{
    const unsigned first = (unsigned)nir_intrinsic_base(in) - MEMORY_BASE;
    nir_def *d = &in->def;
    if (nir_src_is_const(in->src[0])) {
        /* Clamped as the fetch below: a flattened dead branch can leave a constant out of range. */
        const float f = (float)nir_src_as_float(in->src[0]);
        const unsigned top =
            nir_intrinsic_range(in) - MIN2(nir_intrinsic_range(in), d->num_components);
        const unsigned at = first + (f > 0.0f ? (f < (float)top ? (unsigned)f : top) : 0u);
        for (unsigned c = 0; c < d->num_components; c++)
            bind(a, d, c,
                 (struct sgx535_fs_instruction){
                     .op = SGX535_FS_CONST,
                     .imm = at + c < a->out->memory_words ? a->out->memory[at + c] : 0});
        return !a->failed;
    }
    return indexed_fetch(a, d, get(a, in->src[0].ssa, 0), first,
                         nir_intrinsic_range(in) - MIN2(nir_intrinsic_range(in), d->num_components),
                         true);
}

/* The first dword a load_uniform at a constant offset reads. */
static bool uniform_first(const nir_intrinsic_instr *in, unsigned *first)
{
    if (!nir_src_is_const(in->src[0]) || in->def.bit_size != 32)
        return false;
    *first = (unsigned)((uint64_t)nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]));
    return true;
}

/* 0 a float, 1 an integer, 2 a Boolean: the last two are converted at the upload. */
static uint8_t uniform_kind(const nir_intrinsic_instr *in)
{
    const nir_alu_type type = nir_alu_type_get_base_type(nir_intrinsic_dest_type(in));
    return type == nir_type_bool ? 2 : type == nir_type_int || type == nir_type_uint ? 1 : 0;
}

/* sgx535_nir_uniform_dword for the loop bounds. */
static bool limit_dword(const void *data, const nir_intrinsic_instr *in, uint32_t *dword,
                        bool *integer)
{
    unsigned first;
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_uniform || nir_intrinsic_base(in) >= (int)MEMORY_BASE ||
        !uniform_first(in, &first) || uniform_kind(in) == 2)
        return false;
    *dword = first;
    *integer = uniform_kind(in) == 1;
    return true;
}

void sgx535_fs_nir_fold(nir_shader *s, const struct sgx535_fs_fold *fold, const uint32_t *value,
                        uint32_t count)
{
    NIR_PASS(_, s, nir_opt_constant_folding);
    nir_foreach_function_impl(impl, s)
    {
        nir_builder b = nir_builder_create(impl);
        bool progress = false;
        nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        {
            nir_intrinsic_instr *in;
            nir_def *lane[NIR_MAX_VEC_COMPONENTS] = {NULL};
            unsigned first;
            bool any = false;
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_uniform || !uniform_first(in, &first))
                continue;
            b.cursor = nir_after_instr(instr);
            for (unsigned c = 0; c < in->def.num_components; c++)
                for (uint32_t k = 0; k < count && !lane[c]; k++) {
                    if (fold[k].dword != first + c)
                        continue;
                    /* a bool's key is its truth alone, so only its bool reads take it */
                    if (fold[k].kind == 2 && uniform_kind(in) == 2)
                        lane[c] = nir_imm_int(&b, value[k] ? -1 : 0);
                    else if (fold[k].kind == 1)
                        lane[c] = nir_imm_int(&b, (int32_t)value[k]);
                    else if (fold[k].kind == 0 && value[k])
                        lane[c] = nir_imm_float(&b, value[k] == SGX535_FS_FOLD_ONE ? 1.0f : 0.0f);
                    any |= lane[c] != NULL;
                }
            if (!any)
                continue;
            for (unsigned c = 0; c < in->def.num_components; c++)
                if (!lane[c])
                    lane[c] = nir_channel(&b, &in->def, c);
            nir_def_rewrite_uses_after(&in->def, nir_vec(&b, lane, in->def.num_components));
            progress = true;
        }
        nir_progress(progress, impl, nir_metadata_control_flow);
    }
}

/* The COUNT dwords from FIRST are read from the draw's copy as KIND (uniform_kind). It holds one
 * value of a dword, so another kind of read of it there is refused. */
static bool copied(struct adapter *a, unsigned first, unsigned count, uint8_t kind)
{
    BITSET_WORD *const of[] = {a->floats, a->out->cb_int, a->out->cb_bool};
    if (a->out->memory_words + first + count > SGX535_FS_UNIFORM_DWORDS)
        return refuse(a, "uniform words");
    for (unsigned w = first; w < first + count; w++) {
        for (unsigned k = 0; k < ARRAY_SIZE(of); k++)
            if (k != kind && BITSET_TEST(of[k], w))
                return refuse(a, "indexed uniform of two types");
        BITSET_SET(of[kind], w);
    }
    a->out->cb_integers |= kind != 0;
    a->out->cb_words = MAX2(a->out->cb_words, first + count);
    return true;
}
void sgx535_fs_nir_integers(const struct sgx535_fs_nir *p, const void *cb0, void *copy)
{
    unsigned w;
    if (!p->cb_integers)
        return;
    BITSET_FOREACH_SET(w, p->cb_int, p->cb_words)
    {
        int32_t i;
        memcpy(&i, (const uint8_t *)cb0 + 4u * w, 4);
        const float f = (float)i;
        memcpy((uint8_t *)copy + 4u * w, &f, 4);
    }
    BITSET_FOREACH_SET(w, p->cb_bool, p->cb_words)
    {
        uint32_t u;
        memcpy(&u, (const uint8_t *)cb0 + 4u * w, 4);
        const float f = u ? 1.0f : 0.0f;
        memcpy((uint8_t *)copy + 4u * w, &f, 4);
    }
}

/* An indexed read of the constant buffer as a FETCH of the draw's copy, behind the program's array
 * words. sgx535_fs_from_nir retries the "indexed uniform" refusals by that name. */
static bool uniform_fetch(struct adapter *a, nir_intrinsic_instr *in)
{
    const uint64_t base = (uint64_t)nir_intrinsic_base(in), range = nir_intrinsic_range(in);
    if (in->def.bit_size != 32)
        return refuse(a, "not 32-bit");
    if (a->varying_flow && (!a->pixel_fetch || a->outer_guard))
        return refuse(a, "indexed uniform in a per-pixel loop");
    if (range < in->def.num_components)
        return refuse(a, "indexed uniform range");
    if (base + range > SGX535_FS_UNIFORM_DWORDS)
        return refuse(a, "uniform words");
    if (!copied(a, (unsigned)base, (unsigned)range, uniform_kind(in)))
        return false;
    return indexed_fetch(a, &in->def, get(a, in->src[0].ssa, 0),
                         a->out->memory_words + (unsigned)base,
                         (unsigned)range - MIN2((unsigned)range, in->def.num_components), false);
}

/* Whether IN loads the constant buffer at a constant offset; its first dword and components
 * read. */
static bool buffer_load(const nir_intrinsic_instr *in, unsigned *first, nir_component_mask_t *used)
{
    if (in->intrinsic != nir_intrinsic_load_uniform || nir_intrinsic_base(in) >= (int)MEMORY_BASE ||
        !uniform_first(in, first))
        return false;
    *used = nir_def_components_read(&in->def);
    return true;
}

/* Marks in DATA, a set of SGX535_FS_UNIFORM_DWORDS, the dwords branch conditions are computed from. */
static void condition_word(void *data, const nir_intrinsic_instr *in)
{
    BITSET_WORD *words = data;
    nir_component_mask_t used;
    unsigned first;
    if (buffer_load(in, &first, &used))
        for (unsigned c = 0; c < in->def.num_components && first + c < SGX535_FS_UNIFORM_DWORDS;
             c++)
            if (used >> c & 1u)
                BITSET_SET(words, first + c);
}

/* A budget that only counts the other SA words: every uniform dword that may move is read from the
 * copy. */
#define COUNTING (UINT32_MAX - 1u)

/* Marks in SPILL the uniform dwords that do not stay SA registers (sgx535_spill_plan). Those read
 * as two types stay, as the copy holds one value of a dword. */
static bool plan_spill(struct adapter *a, nir_function_impl *impl)
{
    uint32_t *reads = calloc(SGX535_FS_UNIFORM_DWORDS, sizeof(*reads));
    BITSET_DECLARE(as[3], SGX535_FS_UNIFORM_DWORDS) = {{0}};
    BITSET_DECLARE(condition, SGX535_FS_UNIFORM_DWORDS) = {0};
    bool ok;
    if (!reads)
        return false;
    sgx535_nir_condition_sources(impl, condition_word, condition);
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        const nir_intrinsic_instr *in;
        nir_component_mask_t used;
        unsigned first;
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        in = nir_instr_as_intrinsic(instr);
        if (indexed_uniform(in)) {
            for (unsigned c = 0; c < nir_intrinsic_range(in) &&
                                 nir_intrinsic_base(in) + c < SGX535_FS_UNIFORM_DWORDS;
                 c++)
                BITSET_SET(as[uniform_kind(in)], nir_intrinsic_base(in) + c);
            continue;
        }
        if (!buffer_load(in, &first, &used))
            continue;
        for (unsigned c = 0; c < in->def.num_components && first + c < SGX535_FS_UNIFORM_DWORDS;
             c++) {
            if (!(used >> c & 1u))
                continue;
            reads[first + c]++;
            BITSET_SET(as[uniform_kind(in)], first + c);
        }
    }
    for (unsigned w = 0; w < SGX535_FS_UNIFORM_DWORDS; w++)
        if (BITSET_TEST(as[0], w) + BITSET_TEST(as[1], w) + BITSET_TEST(as[2], w) > 1 ||
            (!a->integer_spill && !BITSET_TEST(as[0], w)))
            reads[w] = 0;
    ok = sgx535_spill_plan(reads, condition, SGX535_FS_UNIFORM_DWORDS,
                           a->budget == COUNTING ? 0 : a->budget, a->spill);
    free(reads);
    return ok;
}

static bool spill_seed(const void *data, const nir_intrinsic_instr *in)
{
    const struct adapter *a = data;
    nir_component_mask_t used;
    unsigned first;
    if (!buffer_load(in, &first, &used))
        return false;
    for (unsigned c = 0; c < in->def.num_components && first + c < SGX535_FS_UNIFORM_DWORDS; c++)
        if (used >> c & 1u && BITSET_TEST(a->spill, first + c))
            return true;
    return false;
}
static bool indexed_seed(const void *data, const nir_intrinsic_instr *in)
{
    (void)data;
    return indexed_uniform(in);
}
static bool array_seed(const void *data, const nir_intrinsic_instr *in)
{
    (void)data;
    return in->intrinsic == nir_intrinsic_load_uniform &&
           nir_intrinsic_base(in) >= (int)MEMORY_BASE && !nir_src_is_const(in->src[0]);
}
static bool spill_in_condition(const struct adapter *a, nir_function_impl *impl)
{
    return sgx535_nir_condition_reads(impl, spill_seed, a);
}

/* Dword WORD, read as KIND, of the draw's copy, behind the memory words, as component C of D. */
static bool fetch_word(struct adapter *a, const nir_def *d, unsigned c, unsigned word, uint8_t kind)
{
    if (!copied(a, word, 1, kind))
        return false;
    if (a->quad_group != word / 4u) {
        a->quad = emit(a, (struct sgx535_fs_instruction){
                              .op = SGX535_FS_FETCH,
                              .comp = 1,
                              .imm = a->fetch_invalid,
                              .index = (uint16_t)(a->out->memory_words + (word & ~3u))});
        a->quad_group = word / 4u;
    }
    a->fetches = true;
    return bind(a, d, c,
                (struct sgx535_fs_instruction){.op = SGX535_FS_FETCHC,
                                               .comp = (uint8_t)(word & 3u),
                                               .src = {a->quad},
                                               .index = (uint16_t)word,
                                               .imm = kind});
}

static uint16_t phi_var(struct adapter *a, const nir_def *d, unsigned c)
{
    unsigned key = d->index * 4u + c;
    for (unsigned k = 0; k < a->phis; k++)
        if (a->phi_def[k] == key)
            return a->phi_var[k];
    if (a->phis == SGX535_FS_MAX_VARS) {
        refuse(a, "phis");
        return 0;
    }
    a->phi_def[a->phis] = key;
    a->phi_var[a->phis] = (uint16_t)a->phis;
    return a->phi_var[a->phis++];
}

/* A scratch access (arrays_to_local), whose address is clamped already: one dword a component at
 * the byte offset stride << 16 | 4 c; the hardware adds the instance's multiple of the stride. */
static bool local_access(struct adapter *a, const nir_intrinsic_instr *x)
{
    const struct scratch_access s = scratch_access_of(x);
    if (!a->local_stride || s.value->bit_size != 32 || s.address->ssa->bit_size != 32 ||
        s.address->ssa->num_components != 1 ||
        (s.direct && (s.at == UINT32_MAX || s.at + s.components > a->local_stride / 4u)))
        return refuse(a, "scratch access");
    if (!a->local_memo.set || a->local_memo.address != (s.direct ? NULL : s.address->ssa)) {
        const struct ref r =
            s.direct ? (struct ref){constant(a, 0.0f), 0, 1} : get(a, s.address->ssa, 0);
        a->local_memo.index = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_LOCAL_INDEX,
                                                                     .src = {r.v},
                                                                     .mod = {r.mod},
                                                                     .imm = a->local_mask});
        a->local_memo.address = s.direct ? NULL : s.address->ssa;
        a->local_memo.set = true;
    }
    for (unsigned c = 0; c < s.components && !a->failed; c++) {
        const uint32_t offset = a->local_stride << 16 | 4u * (s.at + c);
        if (!(s.wanted >> c & 1u))
            continue;
        if (!s.store) {
            bind(a, &x->def, c,
                 (struct sgx535_fs_instruction){
                     .op = SGX535_FS_LOCAL_LOAD, .src = {a->local_memo.index}, .imm = offset});
        } else {
            const struct ref r = get(a, s.value, c);
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_LOCAL_STORE,
                                                   .src = {a->local_memo.index, r.v},
                                                   .mod = {0, r.mod},
                                                   .imm = offset});
        }
    }
    return !a->failed;
}

static bool intrinsic(struct adapter *a, nir_intrinsic_instr *in)
{
    nir_def *d = &in->def;
    switch (in->intrinsic) {
    case nir_intrinsic_load_barycentric_pixel:
    case nir_intrinsic_load_barycentric_centroid:
        return true;
    case nir_intrinsic_load_interpolated_input:
    case nir_intrinsic_load_input: {
        unsigned location = nir_intrinsic_io_semantics(in).location,
                 first = nir_intrinsic_component(in);
        for (unsigned c = 0; c < d->num_components; c++) {
            uint16_t v;
            if (location == VARYING_SLOT_POS)
                v = emit(a, (struct sgx535_fs_instruction){
                                .op = SGX535_FS_SYSTEM,
                                .index = (uint16_t)(SGX535_FS_FRAG_X + first + c)});
            else if (location == VARYING_SLOT_FACE &&
                     nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) == nir_type_bool)
                v = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_SYSTEM,
                                                           .index = SGX535_FS_FRONT_FACING});
            else if (location == VARYING_SLOT_FACE) {
                /* a float FACE input: 1.0 front, -1.0 back */
                uint16_t f = emit(a, (struct sgx535_fs_instruction){
                                         .op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRONT_FACING});
                uint16_t two = constant(a, 2.0f), one = constant(a, 1.0f);
                v = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_MAD,
                                                           .src = {f, two, one},
                                                           .mod = {0, 0, SGX535_USE_NEG}});
            } else
                v = emit(a, (struct sgx535_fs_instruction){
                                .op = SGX535_FS_INPUT,
                                .index = a->location_slot[location],
                                .comp = (uint8_t)(a->location_component[location] + first + c)});
            set(a, d, c, v, 0);
        }
        return !a->failed;
    }
    case nir_intrinsic_load_frag_coord:
        for (unsigned c = 0; c < d->num_components; c++)
            bind(a, d, c,
                 (struct sgx535_fs_instruction){.op = SGX535_FS_SYSTEM,
                                                .index = (uint16_t)(SGX535_FS_FRAG_X + c)});
        return !a->failed;
    case nir_intrinsic_load_front_face:
        bind(a, d, 0,
             (struct sgx535_fs_instruction){.op = SGX535_FS_SYSTEM,
                                            .index = SGX535_FS_FRONT_FACING});
        return !a->failed;
    case nir_intrinsic_load_uniform: {
        unsigned first;
        if (nir_intrinsic_base(in) >= (int)MEMORY_BASE)
            return memory_load(a, in);
        if (!uniform_first(in, &first))
            return uniform_fetch(a, in);
        /* The upload converts integers and Booleans to F32, as nir_lower_int_to_float and
         * nir_lower_bool_to_float made their uses. */
        const uint8_t is_int = uniform_kind(in);
        /* with a budget, a component nothing reads is neither fetched nor kept */
        const nir_component_mask_t used =
            a->budget == UINT32_MAX ? UINT16_MAX : nir_def_components_read(d);
        for (unsigned c = 0; c < d->num_components; c++) {
            if (first + c >= SGX535_FS_UNIFORM_DWORDS)
                return refuse(a, "uniform words");
            if (!(used >> c & 1u))
                continue;
            if (BITSET_TEST(a->spill, first + c))
                fetch_word(a, d, c, first + c, is_int);
            else
                bind(a, d, c,
                     (struct sgx535_fs_instruction){
                         .op = SGX535_FS_UNIFORM, .comp = is_int, .index = (uint16_t)(first + c)});
        }
        return !a->failed;
    }
    case nir_intrinsic_store_output: {
        nir_io_semantics io = nir_intrinsic_io_semantics(in);
        unsigned mask = nir_intrinsic_write_mask(in), first = nir_intrinsic_component(in);
        nir_def *value = in->src[0].ssa;
        if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) ||
            io.dual_source_blend_index || value->bit_size != 32)
            return refuse(a, "output form");
        for (unsigned c = 0; c < value->num_components; c++) {
            struct ref r;
            uint16_t index;
            if (!(mask >> c & 1u))
                continue;
            if (io.location == FRAG_RESULT_DEPTH)
                index = SGX535_FS_DEPTH;
            else if (io.location == FRAG_RESULT_COLOR || io.location == FRAG_RESULT_DATA0)
                index = (uint16_t)(first + c);
            else
                return refuse(a, "output other than COLOR0 and depth");
            r = get(a, value, c);
            emit(a, (struct sgx535_fs_instruction){
                        .op = SGX535_FS_OUTPUT, .index = index, .src = {r.v}, .mod = {r.mod}});
        }
        return !a->failed;
    }
    case nir_intrinsic_ddx:
    case nir_intrinsic_ddx_fine:
    case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy:
    case nir_intrinsic_ddy_fine:
    case nir_intrinsic_ddy_coarse: {
        bool y = in->intrinsic == nir_intrinsic_ddy || in->intrinsic == nir_intrinsic_ddy_fine ||
                 in->intrinsic == nir_intrinsic_ddy_coarse;
        if (d->bit_size != 32)
            return refuse(a, "derivative size");
        for (unsigned c = 0; c < d->num_components; c++) {
            struct ref r = get(a, in->src[0].ssa, c);
            bind(a, d, c,
                 (struct sgx535_fs_instruction){
                     .op = y ? SGX535_FS_DDY : SGX535_FS_DDX, .src = {r.v}, .mod = {r.mod}});
        }
        return !a->failed;
    }
    case nir_intrinsic_load_scratch:
    case nir_intrinsic_store_scratch:
        return local_access(a, in);
    case nir_intrinsic_decl_reg:
        return true;
    case nir_intrinsic_load_reg:
        for (unsigned c = 0; c < d->num_components; c++)
            bind(a, d, c,
                 (struct sgx535_fs_instruction){.op = SGX535_FS_LOAD,
                                                .index = phi_var(a, in->src[0].ssa, c)});
        return !a->failed;
    case nir_intrinsic_store_reg:
        for (unsigned c = 0; c < in->src[0].ssa->num_components; c++) {
            struct ref r = get(a, in->src[0].ssa, c);
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                   .index = phi_var(a, in->src[1].ssa, c),
                                                   .src = {r.v},
                                                   .mod = {r.mod}});
        }
        return !a->failed;
    case nir_intrinsic_terminate:
    case nir_intrinsic_demote:
        emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_KILL, .src = {constant(a, 1.0f)}});
        return !a->failed;
    case nir_intrinsic_terminate_if:
    case nir_intrinsic_demote_if: {
        struct ref r = get(a, in->src[0].ssa, 0);
        emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_KILL, .src = {r.v}, .mod = {r.mod}});
        return !a->failed;
    }
    default:
        return refuse(a, nir_intrinsic_infos[in->intrinsic].name);
    }
}

static void phi_stores(struct adapter *a, nir_block *block)
{
    for (unsigned s = 0; s < 2; s++) {
        nir_block *succ = block->successors[s];
        if (!succ)
            continue;
        nir_foreach_phi(phi, succ)
        {
            nir_foreach_phi_src(src, phi)
            {
                if (src->pred != block)
                    continue;
                for (unsigned c = 0; c < phi->def.num_components; c++) {
                    struct ref r = get(a, src->src.ssa, c);
                    emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                           .index = phi_var(a, &phi->def, c),
                                                           .src = {r.v},
                                                           .mod = {r.mod}});
                }
            }
        }
    }
}

/* Behind a loop the draw's cap has ended: no BREAK stored the phis there, so each takes the value
 * its first break would have given at the top the cap was found passed, or 0 when no round hands
 * that value on. */
static void capped_exit(struct adapter *a, nir_loop *loop)
{
    struct sgx535_fs_instruction store[SGX535_FS_MAX_VARS];
    unsigned n = 0;
    nir_foreach_phi(phi, nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node)))
    {
        nir_def *v = NULL;
        nir_foreach_block_in_cf_node(b, &loop->cf_node) nir_foreach_phi_src(src, phi)
        {
            if (!v && src->pred == b && !nir_src_is_undef(src->src))
                v = at_loop_top(src->src.ssa, loop);
        }
        for (unsigned c = 0; c < phi->def.num_components && n < SGX535_FS_MAX_VARS; c++) {
            struct ref r;
            if (!v)
                r = (struct ref){.v = constant(a, 0.0f)};
            else if (inside_loop(v, loop)) /* its VAR still holds it */
                r = (struct ref){
                    .v = emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_LOAD,
                                                                .index = phi_var(a, v, c)})};
            else
                r = get(a, v, c);
            store[n++] = (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                        .index = phi_var(a, &phi->def, c),
                                                        .src = {r.v},
                                                        .mod = {r.mod},
                                                        .imm = 1};
        }
    }
    for (unsigned k = 0; k < n; k++)
        emit(a, store[k]);
}

/* Whether the backend runs INSTR, of a loop's first block, before it tests the cap (hands_on): a phi,
 * or a register's load that nothing else of the round precedes. */
static bool ahead_of_cap(nir_instr *instr)
{
    for (; instr; instr = nir_instr_prev(instr))
        if (instr->type != nir_instr_type_phi && instr->type != nir_instr_type_load_const &&
            (instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_reg))
            return false;
    return true;
}
/* Whether S has no value before code of LOOP has run: neither a constant nor a uniform the draw
 * keeps beside the program, nor what the loop's top reads before it tests the cap. */
static bool made_by_round(const struct adapter *a, nir_scalar s, nir_loop *loop)
{
    unsigned first;
    for (s = nir_scalar_chase_movs(s);
         nir_scalar_is_alu(s) &&
         (nir_scalar_alu_op(s) == nir_op_fneg || nir_scalar_alu_op(s) == nir_op_fabs);)
        s = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
    nir_instr *instr = nir_def_instr(s.def);
    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
        if (in->intrinsic == nir_intrinsic_load_uniform &&
            nir_intrinsic_base(in) < (int)MEMORY_BASE && uniform_first(in, &first) &&
            first + s.comp < SGX535_FS_UNIFORM_DWORDS && !BITSET_TEST(a->spill, first + s.comp))
            return false;
    }
    return inside_loop(s.def, loop) && instr->type != nir_instr_type_load_const &&
           instr->type != nir_instr_type_undef &&
           !(instr->block == nir_loop_first_block(loop) && ahead_of_cap(instr));
}
/* The program's first outermost loop, if every draw lets a round of it run: no loop before or around
 * it uses the cap up, and the reads in the loops, each as many as it may become, leave a cap of 1 at
 * least. */
static const nir_loop *sure_loop(const struct adapter *a, nir_function_impl *impl)
{
    const nir_loop *first = NULL;
    uint32_t reads = 0;
    nir_foreach_block(b, impl)
    {
        nir_loop *loop = enclosing_loop(&b->cf_node);
        for (nir_loop *l = first ? NULL : loop; l; l = enclosing_loop(&l->cf_node))
            first = l;
        nir_foreach_instr(instr, b)
        {
            const nir_tex_instr *t =
                loop && instr->type == nir_instr_type_tex ? nir_instr_as_tex(instr) : NULL;
            if (!t || t->op == nir_texop_txs)
                continue;
            const bool flat = t->sampler_dim == GLSL_SAMPLER_DIM_2D ||
                              t->sampler_dim == GLSL_SAMPLER_DIM_EXTERNAL;
            reads += sgx535_fs_most_reads(flat ? 2 : 3, t->is_shadow, a->varying_flow);
        }
    }
    return reads <= SGX535_LOOP_SURE_READS ? first : NULL;
}
/* Whether each whole round of the sure loop runs B, so that the cap leaves what B makes with a
 * value. An inner loop's code is no such B: the cap may end that loop in the first round. */
static bool surely_run(const struct adapter *a, nir_block *b)
{
    const nir_loop *loop = enclosing_loop(&b->cf_node);
    if (!loop || loop != a->sure)
        return false;
    nir_foreach_block_in_cf_node(back, (nir_cf_node *)&loop->cf_node)
    {
        if ((back->successors[0] == nir_loop_first_block((nir_loop *)loop) ||
             back->successors[1] == nir_loop_first_block((nir_loop *)loop)) &&
            !nir_block_dominates(b, back))
            return false;
    }
    return true;
}
static bool read_behind(nir_def *d, nir_loop *loop)
{
    nir_foreach_use_including_if(use, d) if (!block_inside_loop(use_block(use), loop)) return true;
    return false;
}
/* A value that a round of LOOP makes anew and code behind the loop reads: the cap may end the loop
 * before any round, but the sure loop. So a VAR holds it, 0 from in front of the outermost such loop
 * (ENTRY) and then what each round stores (keep_stores), and the code behind the loop reads that. The
 * mark on these (comp 1) lets the backend leave them out of a program that has no room for them. */
static void keep_values(struct adapter *a, nir_loop *loop, bool entry)
{
    nir_foreach_block_in_cf_node(b, &loop->cf_node) nir_foreach_instr(instr, b)
    {
        nir_def *d = nir_instr_def(instr);
        if (!d || !read_behind(d, loop) || surely_run(a, b))
            continue;
        for (unsigned c = 0; c < d->num_components; c++) {
            if (!made_by_round(a, nir_get_scalar(d, c), loop))
                continue;
            if (!entry)
                bind(a, d, c,
                     (struct sgx535_fs_instruction){
                         .op = SGX535_FS_LOAD, .comp = 1, .index = phi_var(a, d, c)});
            else if (!BITSET_TEST(a->kept, d->index * 4u + c))
                emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                       .comp = 1,
                                                       .index = phi_var(a, d, c),
                                                       .src = {constant(a, 0.0f)}});
            BITSET_SET(a->kept, d->index * 4u + c);
            a->keeps = true;
        }
    }
}
/* At the end of B: a phi's VAR holds it already. */
static void keep_stores(struct adapter *a, nir_block *b)
{
    nir_foreach_instr(instr, b)
    {
        const nir_def *d = nir_instr_def(instr);
        for (unsigned c = 0; d && instr->type != nir_instr_type_phi && c < d->num_components; c++) {
            if (!BITSET_TEST(a->kept, d->index * 4u + c))
                continue;
            const struct ref r = get(a, d, c);
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                   .comp = 1,
                                                   .index = phi_var(a, d, c),
                                                   .src = {r.v},
                                                   .mod = {r.mod}});
        }
    }
}
/* The same where the values are in registers (outer_guard): 0, ahead of the outermost LOOP, in each
 * register that its rounds write and code behind the writing loop reads. One written earlier keeps
 * what it has, and one that each whole round of the sure loop writes, and no inner loop, needs none. */
static void keep_registers(struct adapter *a, nir_function_impl *impl, nir_loop *loop)
{
    nir_metadata_require(impl, nir_metadata_block_index);
    const unsigned first = nir_loop_first_block(loop)->index,
                   last = nir_loop_last_block(loop)->index;
    nir_foreach_reg_decl(reg, impl)
    {
        unsigned end = UINT_MAX; /* the first end of a loop that writes it */
        bool before = false, read = false, sure = false;
        nir_foreach_reg_store(store, reg)
        {
            nir_block *b = nir_src_use_instr(store)->block;
            before |= b->index < first;
            if (b->index >= first && b->index <= last)
                end = MIN2(end, nir_loop_last_block(enclosing_loop(&b->cf_node))->index);
            sure |= surely_run(a, b);
        }
        before |= sure && end == last;
        nir_foreach_reg_load(load, reg) read |= nir_src_use_instr(load)->block->index > end;
        for (unsigned c = 0; read && !before && c < nir_intrinsic_num_components(reg); c++) {
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_STORE,
                                                   .comp = 1,
                                                   .index = phi_var(a, &reg->def, c),
                                                   .src = {constant(a, 0.0f)}});
            a->keeps = true;
        }
    }
}

/* Reads whose lanes wait for the first instruction that uses one of them, so that the backend
 * issues several reads before it waits for any. */
struct held_reads {
    nir_tex_instr *tex[7]; /* the most reads one DRC holds */
    uint16_t read[7];
    unsigned count;
    bool used;
};
static bool uses_held(nir_src *src, void *data)
{
    struct held_reads *h = data;
    for (unsigned k = 0; k < h->count; k++)
        h->used |= src->ssa == &h->tex[k]->def;
    return true;
}
static void lanes_of_held(struct adapter *a, struct held_reads *h)
{
    for (unsigned k = 0; k < h->count; k++)
        lanes(a, &h->tex[k]->def, SGX535_FS_TEXC, h->read[k]);
    h->count = 0;
}

static bool block(struct adapter *a, nir_block *b)
{
    nir_jump_instr *jump = NULL;
    a->quad_group = UINT32_MAX;
    a->local_memo.set = false;
    nir_foreach_phi(phi, b)
    {
        for (unsigned c = 0; c < phi->def.num_components; c++)
            bind(a, &phi->def, c,
                 (struct sgx535_fs_instruction){.op = SGX535_FS_LOAD,
                                                .index = phi_var(a, &phi->def, c)});
    }
    struct held_reads held = {.count = 0};
    nir_foreach_instr(instr, b)
    {
        held.used = held.count == ARRAY_SIZE(held.tex) && instr->type == nir_instr_type_tex;
        nir_foreach_src(instr, uses_held, &held);
        if (held.used)
            lanes_of_held(a, &held);
        switch (instr->type) {
        case nir_instr_type_phi:
            break;
        case nir_instr_type_alu:
            alu(a, nir_instr_as_alu(instr));
            break;
        case nir_instr_type_load_const: {
            nir_load_const_instr *k = nir_instr_as_load_const(instr);
            if (k->def.bit_size != 32 || k->def.num_components != 1)
                return refuse(a, "constant size");
            bind(a, &k->def, 0,
                 (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = k->value[0].u32});
            break;
        }
        case nir_instr_type_undef: {
            nir_undef_instr *u = nir_instr_as_undef(instr);
            for (unsigned c = 0; c < u->def.num_components; c++)
                set(a, &u->def, c, constant(a, 0.0f), 0);
            break;
        }
        case nir_instr_type_intrinsic:
            intrinsic(a, nir_instr_as_intrinsic(instr));
            break;
        case nir_instr_type_tex: {
            nir_tex_instr *t = nir_instr_as_tex(instr);
            if (tex(a, t, &held.read[held.count]) && held.read[held.count] != NO_VALUE)
                held.tex[held.count++] = t;
            break;
        }
        case nir_instr_type_jump:
            jump = nir_instr_as_jump(instr);
            break;
        default:
            return refuse(a, "instruction type");
        }
        if (a->failed)
            return false;
    }
    lanes_of_held(a, &held);
    if (a->kept)
        keep_stores(a, b);
    phi_stores(a, b);
    if (jump) {
        if (jump->type == nir_jump_break)
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_BREAK});
        else if (jump->type == nir_jump_continue && varying_loop(a, enclosing_loop(&b->cf_node)) &&
                 b == nir_loop_last_block(enclosing_loop(&b->cf_node)))
            return !a->failed; /* the terminal back edge is ENDLOOP */
        else if (jump->type == nir_jump_continue)
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_CONTINUE});
        else
            return refuse(a, "return");
    }
    return !a->failed;
}

static bool cf_list(struct adapter *a, struct exec_list *list)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        switch (node->type) {
        case nir_cf_node_block:
            if (!block(a, nir_cf_node_as_block(node)))
                return false;
            break;
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            struct ref cond;
            uint32_t mark;
            if (nir_src_is_divergent(&nif->condition) && !a->survey &&
                !(a->varying_flow && (enclosing_loop(node) || nif == a->outer_guard)))
                return refuse(a, "per-pixel branch (not yet qualified on the device)");
            cond = get(a, nif->condition.ssa, 0);
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_IF,
                                                   .src = {cond.v},
                                                   .mod = {cond.mod},
                                                   .imm = nif == a->outer_guard});
            if (!cf_list(a, &nif->then_list))
                return false;
            mark = a->out->count;
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_ELSE});
            if (!cf_list(a, &nif->else_list))
                return false;
            if (a->out->count == mark + 1u)
                a->out->count = mark; /* an empty ELSE */
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_ENDIF});
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            if (nir_loop_is_divergent(loop) && !a->survey && !varying_loop(a, loop))
                return refuse(a, "loop with a per-pixel exit (not yet qualified on the device)");
            if (nir_loop_has_continue_construct(loop))
                return refuse(a, "continue construct");
            uint16_t rounds = 0;
            for (unsigned k = 0; k < a->bounds; k++)
                if (a->bounded[k].loop == loop)
                    rounds = a->bounded[k].rounds;
            if (a->kept)
                keep_values(a, loop, true);
            if (a->kept && a->outer_guard && !enclosing_loop(node))
                keep_registers(a, nir_cf_node_get_function(node), loop);
            emit(a, (struct sgx535_fs_instruction){
                        .op = SGX535_FS_LOOP, .index = rounds, .imm = varying_loop(a, loop)});
            if (!cf_list(a, &loop->body))
                return false;
            emit(a, (struct sgx535_fs_instruction){.op = SGX535_FS_ENDLOOP});
            if (a->kept)
                keep_values(a, loop, false);
            capped_exit(a, loop);
            break;
        }
        default:
            return refuse(a, "control flow");
        }
        if (a->failed)
            return false;
    }
    return true;
}

/* False when a per-pixel if is outside every loop. fs_flow.c checks the rest of per-pixel flow's
 * contract on the IR. */
static bool scan_flow(struct exec_list *list, bool in_loop, bool *divergent_loop, bool *any_loop)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            if (nir_src_is_divergent(&nif->condition) && !in_loop)
                return false;
            if (!scan_flow(&nif->then_list, in_loop, divergent_loop, any_loop) ||
                !scan_flow(&nif->else_list, in_loop, divergent_loop, any_loop))
                return false;
        } else if (node->type == nir_cf_node_loop) {
            nir_loop *loop = nir_cf_node_as_loop(node);
            *divergent_loop |= nir_loop_is_divergent(loop);
            *any_loop = true;
            if (!scan_flow(&loop->body, true, divergent_loop, any_loop))
                return false;
        }
    }
    return true;
}

/* A lone per-pixel if around uniform loops, which then run with per-pixel flow. */
static nir_if *find_outer_guard(struct exec_list *list)
{
    nir_if *guard = NULL;
    bool loops = false, divergent = false, else_loops = false;
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_loop)
            return NULL;
        if (node->type != nir_cf_node_if)
            continue;
        nir_if *nif = nir_cf_node_as_if(node);
        if (guard || !nir_src_is_divergent(&nif->condition))
            return NULL;
        guard = nif;
        if (!scan_flow(&nif->then_list, true, &divergent, &loops) || divergent ||
            !scan_flow(&nif->else_list, false, &divergent, &else_loops) || else_loops)
            return NULL;
    }
    return loops ? guard : NULL;
}

/* Splits a smooth coordinate whose x, y and z, w are each read only as 2D coordinates into two
 * slots, so that both reads can be the pixel PDS's own
 * (docs/internals/compiler/vertex.md#split-coordinate-pairs). Needs a free slot. */
static void split_pairs(struct sgx535_fs_nir *out, const bool *centroid)
{
    uint32_t slots = 0;
    while (slots < SGX535_FS_MAX_VARYINGS && out->key.varying[slots].components)
        slots++;
    for (uint32_t v = 0; v < slots && slots < SGX535_FS_MAX_VARYINGS; v++) {
        const unsigned location = out->varying_location[v];
        unsigned halves = 0, pair;
        uint32_t read;
        bool only = true;
        if (out->key.varying[v].interp != SGX535_FS_SMOOTH ||
            out->key.varying[v].components != 4u || out->guest[v].component ||
            !host_location(location) || centroid[location])
            continue;
        for (uint32_t i = 0; only && i < out->count; i++)
            for (unsigned k = 0; only && k < sgx535_fs_sources(&out->ir[i]); k++) {
                const struct sgx535_fs_instruction *x = &out->ir[out->ir[i].src[k]];
                if (x->op != SGX535_FS_INPUT || x->index != v)
                    continue;
                only = k < 2u && sgx535_fs_pair_read(out->ir, &out->ir[i], &read, &pair);
                halves |= only ? 1u << pair : 0u;
            }
        if (!only || halves != 3u)
            continue;
        for (uint32_t u = slots; u > v + 1u; u--) {
            out->key.varying[u] = out->key.varying[u - 1u];
            out->varying_location[u] = out->varying_location[u - 1u];
            out->varying_component[u] = out->varying_component[u - 1u];
            out->guest[u] = out->guest[u - 1u];
        }
        for (uint32_t i = 0; i < out->count; i++) {
            struct sgx535_fs_instruction *x = &out->ir[i];
            if (x->op != SGX535_FS_INPUT || x->index < v || (x->index == v && x->comp < 2u))
                continue;
            if (x->index == v)
                x->comp = (uint8_t)(x->comp - 2u);
            x->index++;
        }
        out->key.varying[v].components = 2;
        out->key.varying[v + 1u] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        out->varying_location[v + 1u] = (uint16_t)location;
        out->varying_component[v + 1u] = 2;
        out->guest[v + 1u] = (struct sgx535_fs_guest){0, 0};
        slots++, v++;
    }
}

static enum sgx535_fs_status adapt(struct source *source, struct sgx535_fs_nir *out,
                                   unsigned selects, uint32_t budget)
{
    struct adapter a = {.out = out,
                        .array_selects = selects & ARRAY_SELECTS,
                        .uniform_selects = selects & UNIFORM_SELECTS,
                        .integer_selects = selects & INTEGER_SELECTS,
                        .few_selects = selects & FEW_SELECTS,
                        .integer_spill = selects & INTEGER_SPILL,
                        .array_local = selects & ARRAY_LOCAL,
                        .array_local_all = selects & ARRAY_LOCAL_ALL,
                        .counted_trees = selects & COUNTED_TREES,
                        .integer_tables = selects & INTEGER_TABLES,
                        .outer_retry = selects & OUTER_GUARD,
                        .bounded_loops = selects & BOUNDED_LOOPS,
                        .keep_loops = selects & KEEP_LOOPS,
                        .fetch_invalid = selects & (FETCH_INVALID | SURVEY),
                        .survey = selects & SURVEY,
                        .code_motion = selects & CODE_MOTION,
                        .pixel_fetch = selects & PIXEL_FETCH,
                        .guards_into_loops = selects & GUARDS_INTO_LOOPS,
                        .budget = budget};
    nir_shader *s;
    nir_function_impl *impl;
    memset(out, 0, sizeof(*out));
    out->key.core = source->core;
    out->unrolled = a.bounded_loops;
    s = lowered(source, &a);
    if (!s) {
        refuse(&a, "memory");
        return SGX535_FS_ERR_LIMIT;
    }
    if (a.failed) {
        ralloc_free(s);
        return SGX535_FS_ERR_UNSUPPORTED;
    }
    impl = nir_shader_get_entrypoint(s);
    {
        bool divergent_loop = false, any_loop = false;
        a.varying_flow = !a.survey && scan_flow(&impl->body, false, &divergent_loop, &any_loop) &&
                         divergent_loop;
        if (a.outer_retry && !a.varying_flow && (a.outer_guard = find_outer_guard(&impl->body))) {
            /* Coalesces the phi webs, so that they fit the VARs. */
            NIR_PASS(_, s, nir_convert_from_ssa, true, true);
            nir_foreach_function_impl(f, s) nir_index_ssa_defs(f);
            nir_divergence_analysis(s);
            a.varying_flow = true;
        }
    }
    sgx535_nir_loop_trips(impl, limit_dword, NULL, &out->trips);
    out->key.witness = !out->trips.known;
    a.sure = sure_loop(&a, impl);
    if (!a.outer_guard)
        close_loops(impl, &impl->body, !out->trips.known, a.sure);
    /* Per-pixel flow runs every instruction in the invalid pixels, whatever its fetches decide. */
    a.fetch_invalid |= a.pixel_fetch && a.varying_flow && !a.outer_guard;
    if (budget != UINT32_MAX) {
        if (!plan_spill(&a, impl)) {
            refuse(&a, "memory");
            ralloc_free(s);
            return SGX535_FS_ERR_LIMIT;
        }
        /* a count is never the program, so it may fetch a condition's dwords */
        if (budget != COUNTING && !a.fetch_invalid && spill_in_condition(&a, impl))
            refuse(&a, "constant buffer word in a branch condition");
    }
    if (!a.failed && !a.fetch_invalid && has_indexed_uniform(s) &&
        sgx535_nir_condition_reads(impl, indexed_seed, &a))
        refuse(&a, "indexed uniform in a branch condition");
    if (!a.failed && !a.fetch_invalid && out->memory_words &&
        sgx535_nir_condition_reads(impl, array_seed, NULL))
        refuse(&a, "constant array in a branch condition");
    a.defs = impl->ssa_alloc;
    a.def = calloc((size_t)a.defs * 4u + 4u, sizeof(*a.def));
    const bool keep = !out->trips.known && !(selects & NO_KEEPS);
    if (keep)
        nir_metadata_require(impl, nir_metadata_dominance);
    if (keep)
        a.kept = BITSET_CALLOC(a.defs * 4u);
    if (!a.def || (keep && !a.kept)) {
        free(a.def);
        free(a.kept);
        refuse(&a, "memory");
        ralloc_free(s);
        return SGX535_FS_ERR_LIMIT;
    }
    if (!a.failed && varyings(&a, impl) && cf_list(&a, &impl->body) && !a.failed)
        split_pairs(out, a.centroid);
    free(a.def);
    free(a.kept);
    ralloc_free(s);
    if (!a.fetches)
        out->memory_words = 0;
    if (a.failed && a.keeps &&
        (!strcmp(out->reason, "phis") || !strcmp(out->reason, "instructions")))
        return adapt(source, out, selects | NO_KEEPS, budget);
    if (a.failed)
        return !strcmp(out->reason, "instructions") ? SGX535_FS_ERR_LIMIT
                                                    : SGX535_FS_ERR_UNSUPPORTED;
    return SGX535_FS_OK;
}

/* What a trial of a program tells. */
struct outcome {
    const char *reason; /* a refusal's */
    uint32_t constants; /* the SA words its body took */
    uint32_t price;     /* the program's */
    uint64_t round;     /* the price of a round of its loops */
};
/* Compiles IR with the program's own key, its temporaries in registers only or SPILLED where they do
 * not fit. PRICED: as a draw compiles it that does the work on uniforms itself, for the prices. */
static enum sgx535_fs_status trial(const struct sgx535_fs_nir *ir, bool spilled, bool priced,
                                   struct outcome *o)
{
    struct sgx535_fs_program *program = malloc(sizeof(*program));
    struct sgx535_fs_key key = ir->key;
    enum sgx535_fs_status status;
    key.compute = priced;
    *o = (struct outcome){.reason = "memory"};
    if (!program)
        return SGX535_FS_ERR_LIMIT;
    status = (spilled ? sgx535_fs_compile : sgx535_fs_compile_registers)(ir->ir, ir->count, &key,
                                                                         program);
    *o = (struct outcome){program->reason, program->constant_count, program->price, 0};
    for (uint32_t k = 1; status == SGX535_FS_OK && k < program->constant_count; k++)
        if (program->constant[k].kind == SGX535_FS_CONSTANT_LOOP_CAP)
            o->round = sgx535_loop_pixel_price(program->constant[k].value & 0xffffu,
                                               program->constant[k].value >> 16);
    free(program);
    return status;
}

static bool per_pixel_flow(const struct sgx535_fs_nir *ir)
{
    for (uint32_t i = 0; i < ir->count; i++)
        if ((ir->ir[i].op == SGX535_FS_LOOP || ir->ir[i].op == SGX535_FS_IF) && ir->ir[i].imm)
            return true;
    return false;
}

static bool compiles(const struct sgx535_fs_nir *ir, bool spilled)
{
    struct outcome o;
    return trial(ir, spilled, false, &o) == SGX535_FS_OK;
}

/* The SA words that IR takes where a draw wants RESERVED more of them free, UINT32_MAX when it does
 * not compile. */
static uint32_t words_beside(struct sgx535_fs_nir *ir, uint32_t reserved)
{
    struct outcome o;
    ir->key.reserved = (uint8_t)MIN2(reserved, SGX535_FS_BODY_CONSTANTS);
    const bool ok = trial(ir, true, false, &o) == SGX535_FS_OK;
    ir->key.reserved = 0;
    return ok ? o.constants : UINT32_MAX;
}

/* Whether IR compiles and leaves RESERVED words free. */
static bool leaves_room(struct sgx535_fs_nir *ir, uint32_t reserved)
{
    const uint32_t words = words_beside(ir, reserved),
                   room = SGX535_FS_BODY_CONSTANTS - MIN2(reserved, SGX535_FS_BODY_CONSTANTS);
    return words <= (reserved ? room : UINT32_MAX - 1u);
}

/* SOURCE adapted under SELECTS into a program of its own, which the caller frees. NULL without
 * memory for it, and STATUS is no success then. */
static struct sgx535_fs_nir *form(struct source *source, unsigned selects,
                                  enum sgx535_fs_status *status)
{
    struct sgx535_fs_nir *ir = malloc(sizeof(*ir));
    *status = ir ? adapt(source, ir, selects, UINT32_MAX) : SGX535_FS_ERR_LIMIT;
    return ir;
}

/* Whether a form of price STRAIGHT without per-pixel loops beats LOOPS, the form with them, whose
 * price is ROUNDS. A price tells the time (measured on GMA 500 and GMA 600) of a pixel that stays
 * to every bound. Of a loop that is left by its counter the pixels run a share between none and all
 * of the rounds; two thirds of the price stand for it. One that is left on what its rounds compute
 * is usually left early, so there the form without loops has to cost no more than a quarter
 * (docs/internals/compiler/fragment.md#unrolling-a-per-pixel-loop). */
static bool straight_pays(uint32_t straight, const struct sgx535_fs_nir *loops, uint32_t rounds)
{
    return loops->leaves_early ? 4u * (uint64_t)straight <= rounds
                               : 3u * (uint64_t)straight < 2u * (uint64_t)rounds;
}

/* The program with its per-pixel loops unrolled to their static bound, taken only when no per-pixel
 * flow is left and it compiles. Beside a program whose loops compile it is taken when it needs no
 * spill and pays (straight_pays). No loop cap stops it, so its draws charge the whole program for
 * each pixel (docs/internals/compiler/fragment.md#unrolling-a-per-pixel-loop). */
static enum sgx535_fs_status bounded_choice(struct source *source, unsigned *selects,
                                            struct sgx535_fs_nir *out, enum sgx535_fs_status status)
{
    /* The unrolled form of a read takes every sampler's form, per-pixel flow the unit's own alone;
     * and it may spill, which per-pixel flow cannot. */
    struct outcome straight, rounds;
    const bool loops = status == SGX535_FS_OK && !out->sampler_mask &&
                       trial(out, false, true, &rounds) == SGX535_FS_OK;
    const unsigned bounded = (*selects & ~(unsigned)OUTER_GUARD) | BOUNDED_LOOPS;
    enum sgx535_fs_status got;
    struct sgx535_fs_nir *flat = form(source, bounded, &got);
    if (got == SGX535_FS_OK && !per_pixel_flow(flat) &&
        trial(flat, !loops, true, &straight) == SGX535_FS_OK &&
        (!loops || straight_pays(straight.price, out, rounds.price))) {
        *out = *flat;
        *selects = bounded;
        status = SGX535_FS_OK;
    }
    free(flat);
    return status;
}

/* Whether the if-else trees ran out of phis, instructions or temporaries. A body that compiles only
 * by spilling to the local area (a LOCAL word without a local access in the IR) counts too: each
 * value there costs a store and a load, which the forms without the trees may not need. */
static bool arrays_exhausted(struct sgx535_fs_nir *out, enum sgx535_fs_status status)
{
    struct sgx535_fs_program *program;
    bool exhausted = false, local = false;
    if (status != SGX535_FS_OK)
        return !strcmp(out->reason, "phis") || !strcmp(out->reason, "instructions");
    program = malloc(sizeof(*program));
    if (!program)
        return false;
    status = sgx535_fs_compile(out->ir, out->count, &out->key, program);
    if (status == SGX535_FS_ERR_LIMIT)
        exhausted = program->reason && !strcmp(program->reason, "temporaries");
    for (uint32_t i = 0; status == SGX535_FS_OK && i < out->count; i++)
        local |= out->ir[i].op == SGX535_FS_LOCAL_LOAD || out->ir[i].op == SGX535_FS_LOCAL_STORE;
    for (uint32_t k = 0; status == SGX535_FS_OK && !local && k < program->constant_count; k++)
        exhausted |= program->constant[k].kind == SGX535_FS_CONSTANT_LOCAL;
    free(program);
    return exhausted;
}

/* Whether the uniform dwords alone take half of SA, less what a draw wants RESERVED. With fewer, the
 * literals and texture words are what overflows, and reading uniforms from the draw's copy would not
 * help. */
static bool uniforms_fill(const struct sgx535_fs_nir *ir, uint32_t reserved)
{
    BITSET_DECLARE(seen, SGX535_FS_UNIFORM_DWORDS) = {0};
    unsigned n = 0;
    for (uint32_t i = 0; i < ir->count; i++)
        if (ir->ir[i].op == SGX535_FS_UNIFORM && !BITSET_TEST(seen, ir->ir[i].index)) {
            BITSET_SET(seen, ir->ir[i].index);
            n++;
        }
    return n + reserved >= SGX535_FS_MAX_CONSTANTS / 2u;
}

/* The refusals FETCH_INVALID answers. */
static bool fetch_invalid_reason(const char *reason)
{
    return reason && (!strcmp(reason, "indexed uniform in a branch condition") ||
                      !strcmp(reason, "constant array in a branch condition") ||
                      !strcmp(reason, "constant buffer word in a branch condition"));
}

/* Whether IR reads an int or a bool uniform from an SA word. */
static bool register_integers(const struct sgx535_fs_nir *ir)
{
    for (uint32_t i = 0; i < ir->count; i++)
        if (ir->ir[i].op == SGX535_FS_UNIFORM && ir->ir[i].comp)
            return true;
    return false;
}

/* A program whose constants do not fit SA beside the epilogue's words, adapted again with
 * uniform dwords read from the draw's copy: first all of them, to count the other SA words, then
 * all but those that fit beside these and the epilogue's
 * (docs/internals/compiler/fragment.md#bodies-with-too-many-uniforms). When the backend refuses the
 * count itself, no dword is kept, since a draw's own key may still compile that. A program that fits
 * without the epilogue's words stays as it is when the other form does not compile, but for a refusal
 * that first_form answers with FETCH_INVALID. Integer and bool dwords move only when the floats alone
 * do not do; where they make the program too long, the form without stays, which the backend refuses
 * but may take with a draw's values (sgx535_fs_nir_fold). SPILLED: the trials' temporaries and
 * literals (trial). RESERVED words more stay free for a draw's texture forms. */
static enum sgx535_fs_status spill(struct source *source, unsigned selects, bool spilled,
                                   uint32_t reserved, struct sgx535_fs_nir *out)
{
    const uint32_t room = SGX535_FS_BODY_CONSTANTS - MIN2(reserved, SGX535_FS_BODY_CONSTANTS);
    struct outcome o;
    enum sgx535_fs_status status = trial(out, spilled, false, &o);
    const bool fits = status == SGX535_FS_OK;
    if (fits ? o.constants <= room
             : status != SGX535_FS_ERR_LIMIT || !o.reason || strcmp(o.reason, "constants"))
        return SGX535_FS_OK;
    struct sgx535_fs_nir *floats = NULL; /* the form with the floats alone moved */
    for (unsigned form = selects;; form |= INTEGER_SPILL) {
        status = adapt(source, out, form, COUNTING);
        if (status == SGX535_FS_OK) {
            if (trial(out, spilled, false, &o) != SGX535_FS_OK)
                o.constants = room;
            status = adapt(source, out, form, o.constants < room ? room - o.constants : 0);
        }
        if (status == SGX535_FS_ERR_UNSUPPORTED && !(selects & (FETCH_INVALID | ARRAY_LOCAL)) &&
            fetch_invalid_reason(out->reason))
            break;
        if (status == SGX535_FS_OK && compiles(out, spilled))
            break;
        if (!spilled || form & INTEGER_SPILL || !register_integers(out)) {
            if (fits)
                status = adapt(source, out, selects, UINT32_MAX);
            else if (status != SGX535_FS_OK && floats)
                *out = *floats, status = SGX535_FS_OK;
            break;
        }
        if (status == SGX535_FS_OK && (floats = malloc(sizeof(*floats))))
            *floats = *out;
    }
    free(floats);
    return status;
}

/* Only then can a round of the scratch form be cheaper than one of the trees'. *ALL: whether there
 * is such an array that ARRAY_LOCAL alone leaves. */
static bool array_written_in_loop(const nir_shader *source, bool *all)
{
    bool written = false;
    nir_foreach_function_impl(impl, source) nir_foreach_block(block, impl)
    {
        if (!enclosing_loop(&block->cf_node))
            continue;
        nir_foreach_instr(instr, block)
        {
            const nir_variable *var;
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_deref)
                continue;
            var = nir_deref_instr_get_variable(
                nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]));
            if (!var || var->data.mode != nir_var_function_temp || !indexable(var->type))
                continue;
            written = true;
            *all |= !indexable_f32(var->type);
        }
    }
    return written;
}

/* The same source with the arrays that LOCAL says in scratch replaces OUT when only it compiles or
 * a round of its loops costs less
 * (docs/internals/compiler/fragment.md#arrays-in-scratch-memory). */
static enum sgx535_fs_status scratch_choice(struct source *source, unsigned selects, unsigned local,
                                            uint32_t reserved, struct sgx535_fs_nir *out,
                                            enum sgx535_fs_status status)
{
    struct outcome trees, memory;
    enum sgx535_fs_status other;
    selects = (selects & ~(unsigned)ARRAY_SELECTS) | local;
    struct sgx535_fs_nir *scratch = form(source, selects, &other);
    if (other == SGX535_FS_OK && uniforms_fill(scratch, reserved))
        other = spill(source, selects, true, reserved, scratch);
    if (other == SGX535_FS_OK && trial(scratch, true, true, &memory) == SGX535_FS_OK &&
        (status != SGX535_FS_OK || trial(out, true, true, &trees) != SGX535_FS_OK ||
         memory.round < trees.round)) {
        *out = *scratch;
        status = SGX535_FS_OK;
    }
    free(scratch);
    return status;
}

enum retry_accept { RETRY_COMPILES, RETRY_ARRAYS_FIT, RETRY_GUARD_TRIES };
/* Adapts again under SELECTS; OUT and STATUS change only when ACCEPT holds: it adapts, its arrays
 * also fit, or the backend also compiles the guard. */
static bool retry(struct source *source, unsigned selects, enum retry_accept accept,
                  struct sgx535_fs_nir *out, enum sgx535_fs_status *status)
{
    enum sgx535_fs_status got;
    struct sgx535_fs_nir *again = form(source, selects, &got);
    const bool take =
        got == SGX535_FS_OK &&
        (accept == RETRY_COMPILES ||
         (accept == RETRY_ARRAYS_FIT ? !arrays_exhausted(again, got) : compiles(again, true)));
    if (take) {
        *out = *again;
        *status = got;
    }
    free(again);
    return take;
}

/* The program under OTHER in place of SELECTS, with the uniform dwords moved that do not fit beside
 * its other words: OUT, SELECTS and STATUS change only when it compiles and takes fewer SA words
 * where RESERVED are wanted, or OUT does not compile. */
static void roomier(struct source *source, unsigned other, unsigned *selects, uint32_t reserved,
                    struct sgx535_fs_nir *out, enum sgx535_fs_status *status)
{
    enum sgx535_fs_status got;
    struct sgx535_fs_nir *again = form(source, other, &got);
    if (got == SGX535_FS_OK)
        got = spill(source, other, true, reserved, again);
    if (got == SGX535_FS_OK &&
        words_beside(again, reserved) <
            (*status == SGX535_FS_OK ? words_beside(out, reserved) : UINT32_MAX)) {
        *out = *again;
        *status = got;
        *selects = other;
    }
    free(again);
}

/* The program in the first form that adapts, *CHOSEN its lowerings; the selects of indexed uniforms
 * that a fetch cannot serve only where ARRAYS allows them, PIXEL_FETCH only where it does not,
 * OUTER_GUARD only with GUARD, COUNTED_TREES and INTEGER_TABLES only where *CHOSEN has them before.
 * SPILLED and RESERVED as in spill(). */
static enum sgx535_fs_status first_form(struct source *source, bool arrays, bool guard,
                                        bool spilled, uint32_t reserved, unsigned *chosen,
                                        struct sgx535_fs_nir *out)
{
    enum sgx535_fs_status status;
    const unsigned first =
        (*chosen & (COUNTED_TREES | INTEGER_TABLES)) | (arrays ? 0 : PIXEL_FETCH);
    unsigned selects = first;
    status = adapt(source, out, selects, UINT32_MAX);
    const unsigned counted = out->counted_tables ? COUNTED_TABLES : 0;
    /* An indexed uniform the fetch cannot serve becomes selects over its array, the integer ones
     * first, and of these the short: the others keep their fetches beside them. */
    if (arrays && status == SGX535_FS_ERR_UNSUPPORTED &&
        !strncmp(out->reason, "indexed uniform", 15) &&
        retry(source, first | FEW_SELECTS, RETRY_COMPILES, out, &status))
        selects = first | FEW_SELECTS;
    if (arrays && status == SGX535_FS_ERR_UNSUPPORTED &&
        !strncmp(out->reason, "indexed uniform", 15) &&
        retry(source, first | INTEGER_SELECTS, RETRY_COMPILES, out, &status))
        selects = first | INTEGER_SELECTS;
    if (arrays && status == SGX535_FS_ERR_UNSUPPORTED &&
        !strncmp(out->reason, "indexed uniform", 15) &&
        retry(source, first | UNIFORM_SELECTS, RETRY_COMPILES, out, &status))
        selects = first | UNIFORM_SELECTS;
    /* Selects that do not fit either: the fetch runs in the invalid pixels too. */
    if (status == SGX535_FS_ERR_UNSUPPORTED && fetch_invalid_reason(out->reason) &&
        retry(source, first | FETCH_INVALID, RETRY_COMPILES, out, &status))
        selects = first | FETCH_INVALID;
    if (status == SGX535_FS_ERR_UNSUPPORTED &&
        !strcmp(out->reason, "indexed uniform in a branch condition") &&
        retry(source, first | CODE_MOTION, RETRY_COMPILES, out, &status))
        selects = first | CODE_MOTION;
    if (has_indirect_array(source->nir) && arrays_exhausted(out, status) &&
        retry(source, selects | ARRAY_SELECTS, RETRY_ARRAYS_FIT, out, &status))
        selects |= ARRAY_SELECTS;
    /* A program the ordinary lowering takes, with flattened reads, keeps that form. */
    if (guard && status == SGX535_FS_ERR_UNSUPPORTED &&
        !strcmp(out->reason, "per-pixel branch (not yet qualified on the device)") &&
        retry(source, selects | OUTER_GUARD, RETRY_GUARD_TRIES, out, &status))
        selects |= OUTER_GUARD;
    if (status == SGX535_FS_OK ? per_pixel_flow(out)
                               : strstr(out->reason, "per-pixel") ||
                                     !strcmp(out->reason, "indexed uniform in a branch condition"))
        status = bounded_choice(source, &selects, out, status);
    if ((status != SGX535_FS_OK || (per_pixel_flow(out) && !compiles(out, false))) &&
        retry(source, selects | GUARDS_INTO_LOOPS, RETRY_GUARD_TRIES, out, &status))
        selects |= GUARDS_INTO_LOOPS;
    if (status == SGX535_FS_OK && uniforms_fill(out, reserved)) {
        /* without the selects there is no other form to try before the search */
        spilled |= arrays && !(selects & (UNIFORM_SELECTS | INTEGER_SELECTS));
        status = spill(source, selects, spilled, reserved, out);
        /* a branch condition's dwords past the registers: fetched in the invalid pixels too */
        if (status == SGX535_FS_ERR_UNSUPPORTED && fetch_invalid_reason(out->reason)) {
            selects |= FETCH_INVALID;
            status = adapt(source, out, selects, UINT32_MAX);
            if (status == SGX535_FS_OK)
                status = spill(source, selects, spilled, reserved, out);
        }
    }
    *chosen = selects | counted;
    return status;
}

/* Whether FETCHED, with fetches in its per-pixel loops, costs a pixel less than OUT, a form without
 * them. */
static bool fetches_pay(const struct sgx535_fs_nir *out, bool spilled,
                        const struct sgx535_fs_nir *fetched)
{
    struct outcome selects, fetches;
    return per_pixel_flow(fetched) && trial(out, spilled, true, &selects) == SGX535_FS_OK &&
           trial(fetched, false, true, &fetches) == SGX535_FS_OK &&
           (per_pixel_flow(out) ? fetches.price < selects.price
                                : !straight_pays(selects.price, fetched, fetches.price));
}

/* Selects over an array of uniforms hold all of it: a program they leave without registers or code
 * space takes the fetches, in the invalid pixels too or in its per-pixel loops, or its per-pixel
 * loop unrolled, when it compiles so. One with per-pixel loops that compiles takes them where they
 * cost less. Both are tried without a search for spills first, as that search is a compile for each
 * value it moves. */
static enum sgx535_fs_status fetch_choice(struct source *source, bool guard, unsigned *selects,
                                          uint32_t reserved, struct sgx535_fs_nir *out,
                                          enum sgx535_fs_status status)
{
    struct sgx535_fs_nir *fetched = malloc(sizeof(*fetched));
    for (unsigned spilled = 0; fetched && spilled < 2; spilled++) {
        unsigned chosen = *selects;
        if (spilled)
            status = first_form(source, true, guard, true, reserved, selects, out);
        const bool held = status == SGX535_FS_OK && compiles(out, spilled);
        if (held && !per_pixel_flow(out) && !(*selects & BOUNDED_LOOPS))
            break;
        if (first_form(source, false, guard, spilled, reserved, &chosen, fetched) == SGX535_FS_OK &&
            (held ? fetches_pay(out, spilled, fetched) : compiles(fetched, spilled))) {
            *out = *fetched;
            *selects = chosen;
            status = SGX535_FS_OK;
            break;
        }
        if (held)
            break;
    }
    free(fetched);
    return status;
}

/* What the forms that best_form tried have: a table that COUNTED_TREES makes a variable, in the first
 * or the last, and the kinds of integer tables that stayed variables, in any. */
struct tables {
    bool counted;
    unsigned integers;
};

/* The program in the form that its reads and loops ask for, under SELECTS: COUNTED_TREES,
 * INTEGER_TABLES, both or 0. */
static enum sgx535_fs_status best_form(uint8_t core, const nir_shader *nir, bool guard,
                                       unsigned selects, uint32_t reserved, struct tables *found,
                                       struct sgx535_fs_nir *out)
{
    enum sgx535_fs_status status;
    *found = (struct tables){0};
    if (!nir || !out || nir->info.stage != MESA_SHADER_FRAGMENT)
        return SGX535_FS_ERR_ARGUMENT;
    struct source from = {.nir = nir, .core = core}, *source = &from;
    status = first_form(source, true, guard, false, reserved, &selects, out);
    found->counted = selects & COUNTED_TABLES;
    if (selects & (UNIFORM_SELECTS | INTEGER_SELECTS | FEW_SELECTS) ||
        (status != SGX535_FS_OK &&
         (!strncmp(out->reason, "indexed uniform", 15) ||
          (strstr(out->reason, "per-pixel") && has_indexed_uniform(nir)))))
        status = fetch_choice(source, guard, &selects, reserved, out, status);
    /* The other way round: integers read from the draw's copy at an index keep every dword that
     * lies among them and is read as another type, a structure's floats, in the registers. A
     * program that does not compile so, or leaves too few words, takes the selects. */
    if (status == SGX535_FS_OK && !(selects & (UNIFORM_SELECTS | INTEGER_SELECTS)) &&
        out->cb_integers && !leaves_room(out, reserved))
        roomier(source, selects | INTEGER_SELECTS, &selects, reserved, out, &status);
    /* what an unrolled loop may have overrun, and no other form of its reads cured */
    if (has_loop(nir) && (status == SGX535_FS_OK ? !leaves_room(out, reserved)
                                                 : !strcmp(out->reason, "instructions") ||
                                                       !strcmp(out->reason, "phis")))
        roomier(source, selects | KEEP_LOOPS, &selects, reserved, out, &status);
    bool all = false;
    if (has_indirect_array(nir) && array_written_in_loop(nir, &all)) {
        status = scratch_choice(source, selects, ARRAY_LOCAL, reserved, out, status);
        if (all)
            status = scratch_choice(source, selects, ARRAY_LOCAL | ARRAY_LOCAL_ALL, reserved, out,
                                    status);
    }
    out->folds_counts =
        selects & (PIXEL_FETCH | GUARDS_INTO_LOOPS) && per_pixel_flow(out) && !out->leaves_early;
    out->key.reserved = (uint8_t)MIN2(reserved, SGX535_FS_BODY_CONSTANTS);
    found->counted |= out->counted_tables;
    found->integers = from.integers;
    ralloc_free(from.first);
    return status;
}

/* Whether every pixel runs the rounds that IR's price counts: each loop left has a static bound, and
 * none is left, or passed by, by single pixels. */
static bool rounds_known(const struct sgx535_fs_nir *ir)
{
    for (uint32_t i = 0; i < ir->count; i++)
        if (ir->ir[i].op == SGX535_FS_LOOP && !ir->ir[i].index)
            return false;
    return !per_pixel_flow(ir);
}

static uint32_t loops_left(const struct sgx535_fs_nir *ir)
{
    uint32_t loops = 0;
    for (uint32_t i = 0; i < ir->count; i++)
        loops += ir->ir[i].op == SGX535_FS_LOOP;
    return loops;
}

/* best_form(), where TREES with *SELECTS changed to the form that stays: a program with a table in
 * memory for a standing loop's counter alone is made with that table a variable as well, which stays
 * where it compiles and the other form is not known to run less
 * (docs/internals/compiler/fragment.md#indexed-temporaries). */
static enum sgx535_fs_status counted_form(uint8_t core, const nir_shader *source, bool guard,
                                          bool trees, unsigned *selects, uint32_t reserved,
                                          struct tables *found, struct sgx535_fs_nir *out)
{
    struct outcome variable, memory;
    struct tables none;
    enum sgx535_fs_status status = best_form(core, source, guard, *selects, reserved, found, out);
    if (!trees || !found->counted)
        return status;
    struct sgx535_fs_nir *other = malloc(sizeof(*other));
    if (other &&
        best_form(core, source, guard, *selects | COUNTED_TREES, reserved, &none, other) ==
            SGX535_FS_OK &&
        trial(other, true, true, &variable) == SGX535_FS_OK &&
        (status != SGX535_FS_OK || !rounds_known(out) || !rounds_known(other) ||
         trial(out, true, true, &memory) != SGX535_FS_OK || variable.price < memory.price ||
         (variable.price == memory.price && other->count <= out->count))) {
        *out = *other;
        *selects |= COUNTED_TREES;
        status = SGX535_FS_OK;
    }
    free(other);
    return status;
}

/* A program that leaves a constant table of integers or Booleans a variable is made with it in
 * memory as well, which stays where the other does not compile or is known to run more. Not for a
 * table that only a loop's counter indexes where no loop is left: its elements are literals then.
 * COUNTED_TREES is not tried again beside INTEGER_TABLES where a table of floats has asked for it,
 * so there are three forms at most
 * (docs/internals/compiler/fragment.md#indexed-temporaries). */
static enum sgx535_fs_status from_nir(uint8_t core, const nir_shader *source, bool guard,
                                      uint32_t reserved, struct sgx535_fs_nir *out)
{
    struct outcome trees, memory;
    struct tables found, moved;
    unsigned selects = 0;
    enum sgx535_fs_status status =
        counted_form(core, source, guard, true, &selects, reserved, &found, out);
    if (status == SGX535_FS_OK && !loops_left(out))
        found.integers &= ~(unsigned)COUNTED_INTEGERS;
    if (!found.integers)
        return status;
    selects = INTEGER_TABLES | (found.integers & COUNTED_INTEGERS ? 0 : selects);
    const bool both = found.integers == (INDEXED_INTEGERS | COUNTED_INTEGERS);
    struct sgx535_fs_nir *other = malloc(sizeof(*other));
    if (other &&
        counted_form(core, source, guard, both && !found.counted, &selects, reserved, &moved,
                     other) == SGX535_FS_OK &&
        trial(other, true, true, &memory) == SGX535_FS_OK &&
        (status != SGX535_FS_OK || trial(out, true, true, &trees) != SGX535_FS_OK ||
         (rounds_known(out) && rounds_known(other) && memory.price < trees.price))) {
        *out = *other;
        status = SGX535_FS_OK;
    }
    free(other);
    return status;
}
enum sgx535_fs_status sgx535_fs_from_nir_reserved(uint8_t core, const nir_shader *source,
                                                  uint32_t reserved, struct sgx535_fs_nir *out)
{
    return from_nir(core, source, true, reserved, out);
}
enum sgx535_fs_status sgx535_fs_from_nir(uint8_t core, const nir_shader *source,
                                         struct sgx535_fs_nir *out)
{
    return from_nir(core, source, true, 0, out);
}
enum sgx535_fs_status sgx535_fs_from_nir_unguarded(uint8_t core, const nir_shader *source,
                                                   uint32_t reserved, struct sgx535_fs_nir *out)
{
    return from_nir(core, source, false, reserved, out);
}

uint32_t sgx535_fs_nir_fold_candidates(const nir_shader *source,
                                       struct sgx535_fs_fold fold[SGX535_FS_FOLDS])
{
    struct sgx535_fs_nir *ir = malloc(sizeof(*ir));
    if (!ir)
        return 0;
    /* a refusal leaves the IR up to its place */
    struct source once = {.nir = source, .once = true};
    (void)adapt(&once, ir, SURVEY, UINT32_MAX);
    /* No floats, which stand as inputs here: their conditions would take the places of a loop's
     * bound behind them, and every zero among them a variant of its own. */
    for (uint32_t k = 0; k < ir->count; ++k)
        if (ir->ir[k].op == SGX535_FS_UNIFORM && !ir->ir[k].comp)
            ir->ir[k].op = SGX535_FS_INPUT;
    const uint32_t count = sgx535_fs_fold_candidates(ir->ir, ir->count, fold);
    free(ir);
    return count;
}
