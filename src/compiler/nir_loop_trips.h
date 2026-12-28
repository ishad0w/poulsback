// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_LOOP_TRIPS_H
#define NIR_LOOP_TRIPS_H

#include "nir.h"
#include <math.h>
#include "sgx535_loop_budget.h"

/* Both adapters export the loops left after unrolling from the NIR they emit
 * (docs/internals/compiler/index.md#known-bounds says which loops are known). DWORD maps a uniform
 * load to its dword and says whether the upload converts it from an integer; false for any other
 * intrinsic. */
typedef bool (*sgx535_nir_uniform_dword)(const void *data, const nir_intrinsic_instr *in,
                                         uint32_t *dword, bool *integer);

/* Within SGX535_LOOP_EXACT, so that the counter's adds are exact in F32. */
static inline bool sgx535_nir_trip_integer(nir_scalar s, float *out)
{
    if (!nir_scalar_is_const(s) || s.def->bit_size != 32)
        return false;
    const double v = nir_scalar_as_float(s);
    if (!(fabs(v) <= SGX535_LOOP_EXACT) || (double)(int32_t)v != v)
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

/* The counter as a register, for an adapter out of SSA. LOAD and its second store must be in blocks
 * directly in LOOP's body, which every round that goes on runs, as no continue skips them; a LOAD
 * behind the store reads the counter one step ahead, which INIT then includes. */
static inline bool sgx535_nir_trip_register(nir_loop *loop, nir_intrinsic_instr *load, float *init,
                                            float *step)
{
    nir_block *first = nir_loop_first_block(loop);
    if (load->intrinsic != nir_intrinsic_load_reg ||
        load->instr.block->cf_node.parent != &loop->cf_node ||
        sgx535_nir_trip_continues(&loop->body))
        return false;
    nir_intrinsic_instr *decl = nir_reg_get_decl(load->src[0].ssa);
    unsigned stores = 0;
    bool started = false, advanced = false, ahead = false;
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
        } else if (block->cf_node.parent == &loop->cf_node && nir_scalar_is_alu(v) &&
                   nir_scalar_alu_op(v) == nir_op_fadd) {
            for (unsigned k = 0; k < 2 && !advanced; k++) {
                nir_scalar a = nir_scalar_chase_alu_src(v, k);
                advanced = nir_scalar_is_intrinsic(a) &&
                           nir_scalar_intrinsic_op(a) == nir_intrinsic_load_reg &&
                           nir_def_as_intrinsic(a.def)->src[0].ssa == &decl->def &&
                           nir_def_block(a.def)->index >= first->index &&
                           sgx535_nir_trip_integer(nir_scalar_chase_alu_src(v, 1 - k), step);
            }
            ahead = store->instr.index < load->instr.index;
        }
    }
    if (stores != 2 || !started || !advanced)
        return false;
    *init += ahead ? *step : 0.0f;
    return true;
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

/* The limits of a program's loops while they are read. */
struct sgx535_nir_trip_limits {
    sgx535_nir_uniform_dword dword;
    const void *data;
    struct sgx535_loop_trips *out;
    unsigned visits; /* of values, which readers of the same one repeat */
};

/* The number of a value of OUT's, a new one at its end if there is none like it. The number
 * SGX535_LOOP_VALUES is a value that found no room, or that has such an operand. */
static inline uint8_t sgx535_nir_trip_push(struct sgx535_loop_trips *out, uint8_t op, uint8_t a,
                                           uint8_t b, uint8_t c, uint32_t word)
{
    const struct sgx535_loop_value v = {.op = op, .a = a, .b = b, .c = c, .word = word};
    if (MAX3(a, b, c) >= SGX535_LOOP_VALUES)
        return SGX535_LOOP_VALUES;
    for (uint8_t k = 0; k < out->values; k++)
        if (!memcmp(&out->value[k], &v, sizeof(v)))
            return k;
    if (out->values == SGX535_LOOP_VALUES)
        return SGX535_LOOP_VALUES;
    out->value[out->values] = v;
    return out->values++;
}
/* floor(X), or ceil(X) with NEGATED values on both sides. */
static inline uint8_t sgx535_nir_trip_floor(struct sgx535_loop_trips *out, uint8_t x, bool negated)
{
    if (negated)
        x = sgx535_nir_trip_push(out, SGX535_LIMIT_NEG, x, 0, 0, 0);
    const uint8_t part = sgx535_nir_trip_push(out, SGX535_LIMIT_FRACT, x, 0, 0, 0),
                  less = sgx535_nir_trip_push(out, SGX535_LIMIT_NEG, part, 0, 0, 0),
                  down = sgx535_nir_trip_push(out, SGX535_LIMIT_ADD, x, less, 0, 0);
    return negated ? sgx535_nir_trip_push(out, SGX535_LIMIT_NEG, down, 0, 0, 0) : down;
}

/* S as one of the program's values, behind what it is computed from. */
static inline uint8_t sgx535_nir_trip_value(struct sgx535_nir_trip_limits *l, nir_scalar s)
{
    struct sgx535_loop_trips *const out = l->out;
    uint8_t op = SGX535_LIMIT_ANY, v[3] = {0};
    uint32_t dword;
    bool integer = false;
    s = nir_scalar_chase_movs(s);
    if (nir_scalar_is_const(s) && s.def->bit_size == 32)
        return sgx535_nir_trip_push(out, SGX535_LIMIT_CONSTANT, 0, 0, 0,
                                    (uint32_t)nir_scalar_as_uint(s));
    if (nir_scalar_is_intrinsic(s) &&
        l->dword(l->data, nir_def_as_intrinsic(s.def), &dword, &integer))
        return sgx535_nir_trip_push(out, integer ? SGX535_LIMIT_INTEGER : SGX535_LIMIT_FLOAT, 0, 0,
                                    0, dword + s.comp);
    if (nir_scalar_is_alu(s) && l->visits++ < 4u * SGX535_LOOP_VALUES) {
        switch (nir_scalar_alu_op(s)) {
        case nir_op_fadd:
            op = SGX535_LIMIT_ADD;
            break;
        case nir_op_fmul:
        case nir_op_ffma:
            op = SGX535_LIMIT_MUL;
            break;
        case nir_op_fmin:
            op = SGX535_LIMIT_MIN;
            break;
        case nir_op_fmax:
            op = SGX535_LIMIT_MAX;
            break;
        case nir_op_fneg:
            op = SGX535_LIMIT_NEG;
            break;
        case nir_op_fabs:
            op = SGX535_LIMIT_ABS;
            break;
        case nir_op_ffract:
        case nir_op_ffloor:
        case nir_op_fceil:
        case nir_op_ftrunc:
            op = SGX535_LIMIT_FRACT;
            break;
        case nir_op_frcp:
            op = SGX535_LIMIT_RCP;
            break;
        case nir_op_flt:
        case nir_op_slt:
            op = SGX535_LIMIT_LESS;
            break;
        case nir_op_fge:
        case nir_op_sge:
            op = SGX535_LIMIT_NOT_LESS;
            break;
        case nir_op_bcsel:
        case nir_op_fcsel:
            op = SGX535_LIMIT_SELECT;
            break;
        default:
            break;
        }
    }
    if (op == SGX535_LIMIT_ANY)
        return sgx535_nir_trip_push(out, op, 0, 0, 0, 0);
    for (unsigned k = 0; k < nir_op_infos[nir_scalar_alu_op(s)].num_inputs; k++)
        v[k] = sgx535_nir_trip_value(l, nir_scalar_chase_alu_src(s, k));
    switch (nir_scalar_alu_op(s)) {
    case nir_op_ffma: /* the product is rounded before the sum */
        return sgx535_nir_trip_push(out, SGX535_LIMIT_ADD,
                                    sgx535_nir_trip_push(out, op, v[0], v[1], 0, 0), v[2], 0, 0);
    case nir_op_ffloor:
    case nir_op_fceil:
        return sgx535_nir_trip_floor(out, v[0], nir_scalar_alu_op(s) == nir_op_fceil);
    case nir_op_ftrunc: {
        const uint8_t zero = sgx535_nir_trip_push(out, SGX535_LIMIT_CONSTANT, 0, 0, 0, 0),
                      below = sgx535_nir_trip_push(out, SGX535_LIMIT_LESS, v[0], zero, 0, 0),
                      up = sgx535_nir_trip_floor(out, v[0], true),
                      down = sgx535_nir_trip_floor(out, v[0], false);
        return sgx535_nir_trip_push(out, SGX535_LIMIT_SELECT, below, up, down, 0);
    }
    default:
        return sgx535_nir_trip_push(out, op, v[0], v[1], v[2], 0);
    }
}

/* Whether value AT of OUT's has an upper end, or with !UP a lower one, for uniforms that are
 * numbers. */
static inline bool sgx535_nir_trip_bounded(const struct sgx535_loop_trips *out, uint8_t at, bool up)
{
    bool end[SGX535_LOOP_VALUES][2]; /* the lower, the upper one */
    for (uint8_t k = 0; k <= at; k++) {
        const struct sgx535_loop_value *v = &out->value[k];
        const bool *const a = end[v->a], *const b = end[v->b], *const c = end[v->c];
        for (unsigned side = 0; side < 2; side++) {
            bool *const e = &end[k][side];
            switch (v->op) {
            case SGX535_LIMIT_ANY:
                *e = false;
                break;
            case SGX535_LIMIT_ADD:
                *e = a[side] && b[side];
                break;
            case SGX535_LIMIT_MUL:
                *e = a[0] && a[1] && b[0] && b[1];
                break;
            case SGX535_LIMIT_MIN:
            case SGX535_LIMIT_MAX:
                *e = side == (v->op == SGX535_LIMIT_MIN) ? a[side] || b[side] : a[side] && b[side];
                break;
            case SGX535_LIMIT_NEG:
                *e = a[!side];
                break;
            case SGX535_LIMIT_SELECT:
                *e = b[side] && c[side];
                break;
            case SGX535_LIMIT_ABS:
            case SGX535_LIMIT_FRACT:
            case SGX535_LIMIT_RCP:
                *e = a[0] && a[1];
                break;
            default:
                *e = true;
            }
        }
    }
    return end[at][up];
}

/* S as a limit whose upper end, or with !UP the lower one, uniforms and constants give. */
static inline bool sgx535_nir_trip_limit(struct sgx535_nir_trip_limits *l, nir_scalar s, bool up,
                                         struct sgx535_loop_trip *t)
{
    const uint8_t before = l->out->values;
    s = nir_scalar_chase_movs(s);
    if (nir_scalar_is_const(s) && s.def->bit_size == 32) {
        /* a denormal may be a zero */
        const struct sgx535_loop_range r = sgx535_loop_point((uint32_t)nir_scalar_as_uint(s));
        t->limit = (float)(up ? r.hi : r.lo);
        return true;
    }
    l->visits = 0;
    const uint8_t at = sgx535_nir_trip_value(l, s);
    if (at < SGX535_LOOP_VALUES && sgx535_nir_trip_bounded(l->out, at, up)) {
        t->value = (uint8_t)(at + 1u);
        return true;
    }
    l->out->values = before;
    return false;
}

/* The comparison C, true (ENDS) or false when it ends LOOP, as the bound *T. A comparison may be
 * one of several any of which ends the loop: the first with a known limit is taken. */
static inline bool sgx535_nir_trip_condition(nir_loop *loop, nir_scalar c, bool ends,
                                             struct sgx535_nir_trip_limits *l,
                                             struct sgx535_loop_trip *t)
{
    c = nir_scalar_chase_movs(c);
    if (!nir_scalar_is_alu(c))
        return false;
    /* less: the condition is COUNTER < LIMIT, else COUNTER >= LIMIT, before the swap of the sides
     * and the else form. */
    bool less = false;
    const nir_op op = nir_scalar_alu_op(c);
    switch (op) {
    case nir_op_flt:
    case nir_op_slt:
        less = true;
        break;
    case nir_op_fge:
    case nir_op_sge:
        break;
    case nir_op_inot:
        return sgx535_nir_trip_condition(loop, nir_scalar_chase_alu_src(c, 0), !ends, l, t);
    case nir_op_seq: /* a condition as 0.0 or 1.0, compared with 0.0 */
        for (unsigned k = 0; k < 2; k++) {
            nir_scalar zero = nir_scalar_chase_alu_src(c, k);
            if (nir_scalar_is_const(zero) && nir_scalar_as_float(zero) == 0.0)
                return sgx535_nir_trip_condition(loop, nir_scalar_chase_alu_src(c, 1 - k), !ends, l,
                                                 t);
        }
        return false;
    case nir_op_ior:
    case nir_op_fmax: /* of conditions as 0.0 or 1.0 */
    case nir_op_iand:
    case nir_op_fmul:
        return ends == (op == nir_op_ior || op == nir_op_fmax) &&
               (sgx535_nir_trip_condition(loop, nir_scalar_chase_alu_src(c, 0), ends, l, t) ||
                sgx535_nir_trip_condition(loop, nir_scalar_chase_alu_src(c, 1), ends, l, t));
    default:
        return false;
    }
    for (unsigned side = 0; side < 2; side++) {
        /* indexed by ENDS, whether the sides are swapped, and !less */
        static const uint8_t compare[2][2][2] = {
            {{SGX535_LOOP_GE, SGX535_LOOP_LT}, {SGX535_LOOP_LE, SGX535_LOOP_GT}},
            {{SGX535_LOOP_LT, SGX535_LOOP_GE}, {SGX535_LOOP_GT, SGX535_LOOP_LE}}};
        *t = (struct sgx535_loop_trip){.compare = compare[ends][side][less ? 0 : 1]};
        if (sgx535_nir_trip_counter(loop, nir_scalar_chase_alu_src(c, side), &t->init, &t->step) &&
            sgx535_nir_trip_limit(l, nir_scalar_chase_alu_src(c, 1 - side),
                                  t->compare == SGX535_LOOP_GE || t->compare == SGX535_LOOP_GT, t))
            return true;
    }
    return false;
}

/* The bound that NIF sets LOOP: one of its sides, a single block, ends in a break. */
static inline bool sgx535_nir_trip_terminator(nir_loop *loop, nir_if *nif,
                                              struct sgx535_nir_trip_limits *l,
                                              struct sgx535_loop_trip *t)
{
    nir_block *then = nir_if_first_then_block(nif), *other = nir_if_first_else_block(nif);
    const bool ends = then == nir_if_last_then_block(nif) && nir_block_ends_in_break(then);
    return (ends || (other == nir_if_last_else_block(nif) && nir_block_ends_in_break(other))) &&
           sgx535_nir_trip_condition(loop, nir_get_scalar(nif->condition.ssa, 0), ends, l, t);
}

/* Appends the loops of LIST in program order; returns how many are directly in LIST. */
static inline unsigned sgx535_nir_trips_list(struct exec_list *list,
                                             struct sgx535_nir_trip_limits *l)
{
    struct sgx535_loop_trips *const out = l->out;
    unsigned loops = 0;
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            loops += sgx535_nir_trips_list(&nif->then_list, l) +
                     sgx535_nir_trips_list(&nif->else_list, l);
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
                !sgx535_nir_trip_terminator(loop, nir_cf_node_as_if(statement), l, &t))
                continue;
            /* no inner loop runs before the terminator */
            t.top = nir_cf_node_prev(statement) == &nir_loop_first_block(loop)->cf_node;
            if (!matched || (t.top && !found.top))
                found = t, matched = true;
        }
        out->known &= matched;
        found.inner = (uint8_t)sgx535_nir_trips_list(&loop->body, l);
        out->loop[at] = found;
    }
    return loops;
}

static inline void sgx535_nir_loop_trips(nir_function_impl *impl, sgx535_nir_uniform_dword dword,
                                         const void *data, struct sgx535_loop_trips *out)
{
    *out = (struct sgx535_loop_trips){.known = true};
    nir_metadata_require(impl, nir_metadata_block_index | nir_metadata_instr_index);
    sgx535_nir_trips_list(&impl->body, &(struct sgx535_nir_trip_limits){dword, data, out, 0});
    /* A nest of constant loops whose rounds no draw could run stands in a branch that none
     * takes, or ends another way: no bound. The other loops, endless ones too, count one round
     * here. */
    struct sgx535_loop_trips nest = *out;
    for (unsigned k = 0; k < nest.count; k++)
        if (nest.loop[k].value || sgx535_loop_rounds(&nest.loop[k], NULL) >= SGX535_LOOP_ENDLESS)
            nest.loop[k] = (struct sgx535_loop_trip){
                .inner = nest.loop[k].inner, .top = nest.loop[k].top, .step = 1.0f, .limit = 1.0f};
    out->known &= sgx535_loop_tops(&nest, NULL, 0) < SGX535_LOOP_ENDLESS;
}
#endif
