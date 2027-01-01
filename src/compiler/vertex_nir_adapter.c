// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Mesa NIR vertex shaders as SGX535 vertex programs (docs/internals/compiler/vertex.md). Works on a
 * clone of the source NIR. Booleans are floats, exactly 0.0 or 1.0. */
#include "nir.h"
#include "nir_builder.h"
#include "nir_arrays.h"
#include "nir_lowering.h"
#include "nir_sign_bits.h"
#include "nir_loop_exits.h"
#include "nir_loop_trips.h"
#include "nir_taint.h"
#include "nir_uniform_selects.h"
#include "sgx535_fs.h"
#include "sgx535_spill.h"
#include "sgx535_vertex_nir.h"
#include "util/bitset.h"
#include "util/u_math.h"
#include <stdlib.h>
#include <string.h>

/* Vertex programs take two sets of NIR options, one in the state tracker and one here, and they are
 * not to be joined: with the adapter's lowerings in the first set too, Mesa's passes run on lowered
 * forms and other code comes out, longer where flrp is lowered early
 * (tests/compiler/vs-blend-written-out.vert: 23 instructions for 21).
 *
 * Both hold these fields. Unrolling is budgeted for four scalar lanes: Mesa's cost limit is 26 times
 * max_unroll_iterations. The others keep Mesa from forming byte, word, carry and saturating integer
 * operations, which the adapter refuses, and make a dot product one that fills every lane. */
#define SHARED_OPTIONS                                                                             \
    .max_unroll_iterations = 3, .fdot_replicates = true, .lower_extract_byte = true,               \
    .lower_extract_word = true, .lower_insert_byte = true, .lower_insert_word = true,              \
    .lower_uadd_carry = true, .lower_usub_borrow = true, .lower_uadd_sat = true,                   \
    .lower_usub_sat = true

/* The state tracker's set. Of the adapter's lowerings it has three. Uniforms are reads of UBO 0,
 * whose offsets are bytes in every program: the offset of a plain uniform counts dwords in a GL
 * program (packed_uniforms), but vec4s in one from TGSI or of Mesa's HUD. */
const nir_shader_compiler_options sgx535_vertex_frontend_options = {
    SHARED_OPTIONS, .lower_fdph = true, .lower_fmod = true, .lower_bitops = true,
    .lower_uniforms_to_ubo = true};

/* The adapter's set: the lowerings both stages take from NIR; this stage has its own floor, ceil,
 * fract, sign and trunc. */
#define LOWERED(field) .field = true,
static const nir_shader_compiler_options adapter_options = {SGX535_NIR_LOWERING(LOWERED)
                                                                SHARED_OPTIONS};
#undef LOWERED

/* A loop being read: where its rounds start, the last branch that leaves it, plus one (0: none),
 * and the cap's way out (cap_break), read behind the loop, when CAPPED. Until they land, each
 * leaving branch's target is the one before it (leave). */
struct loop {
    uint32_t top;
    uint16_t exits;
    nir_if *cap;
    bool capped;
    struct loop *outer;
};
struct work {
    struct sgx535_vertex_nir_program *p;
    struct sgx535_vertex_source (*def)[4]; /* each SSA definition's components */
    bool *defined;
    uint32_t position_written;
    /* With more constants than SA holds, how many of the spill's CANDIDATES stay SA registers
     * (UINT32_MAX: all; COUNTING: all, those past the table counted in OVER instead of refused).
     * The others, the CB0 dwords a bit each in SPILL, are read from the draw's copy: FETCHED and
     * QUAD (of vec4 QUAD_GROUP) are this block's. LAST: attempt.last. */
    uint32_t budget, candidates, spill_bits, excess, fetched_count, quad_group;
    bool last;
    struct sgx535_vertex_source quad;
    BITSET_WORD *spill;
    struct sgx535_vertex_constant over[2u * SGX535_VERTEX_CONSTANTS];
    struct {
        uint32_t word;
        bool integer;
        struct sgx535_vertex_source value;
    } fetched[16];
    /* REG is each decl_reg's first register + 1, ROUNDS the register counting every loop's rounds,
     * LOOP_INSTRUCTIONS the loop cap's cost a round. */
    bool branching, reused;
    /* a loop whose break or continue differs between instances (vertex_invariant) */
    bool divergent_loop;
    uint8_t *reg;
    uint32_t instruction_limit, registers, register_limit, depth, rounds, loop_instructions;
    bool uniform;
    struct loop *loop;
    struct sgx535_vertex_source cache[SGX535_VERTEX_REGISTERS];
    bool cached[SGX535_VERTEX_REGISTERS], cache_uniform[SGX535_VERTEX_REGISTERS];
    /* Arrays in scratch: the instance's stride in bytes (0: none), the dword index mask, whether
     * the area is declared, and the block's index of dword 0 for constant addresses. */
    uint32_t local_stride, local_mask;
    bool local_open, local_zero_ready;
    struct sgx535_vertex_source local_zero;
};
/* Allocates the NIR registers by liveness. */
struct register_block {
    uint64_t in, out, read, write;
};
struct register_decl {
    unsigned def, offset, width;
};
static bool register_access(nir_instr *instr, const unsigned *offset, bool *write, uint64_t *mask)
{
    *write = false;
    *mask = 0;
    if (instr->type != nir_instr_type_intrinsic)
        return true;
    nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
    if (x->intrinsic != nir_intrinsic_load_reg && x->intrinsic != nir_intrinsic_store_reg)
        return true;
    unsigned source = x->intrinsic == nir_intrinsic_load_reg ? 0u : 1u;
    unsigned start = offset[x->src[source].ssa->index];
    if (!start || nir_intrinsic_base(x))
        return false;
    if (x->intrinsic == nir_intrinsic_load_reg) {
        if (!x->def.num_components || x->def.num_components > 4)
            return false;
        *mask = ((UINT64_C(1) << x->def.num_components) - 1u) << (start - 1u);
    } else {
        *write = true;
        *mask = (uint64_t)nir_intrinsic_write_mask(x) << (start - 1u);
    }
    return true;
}
static void register_interfere(uint64_t edges[64], uint64_t a, uint64_t b)
{
    for (uint64_t rest = a; rest; rest &= rest - 1u) {
        unsigned i = (unsigned)__builtin_ctzll(rest);
        edges[i] |= b & ~(UINT64_C(1) << i);
    }
    for (uint64_t rest = b; rest; rest &= rest - 1u) {
        unsigned i = (unsigned)__builtin_ctzll(rest);
        edges[i] |= a & ~(UINT64_C(1) << i);
    }
}
static bool reuse_registers(struct work *w, nir_function_impl *impl)
{
    nir_index_blocks(impl);
    unsigned *offset = calloc(impl->ssa_alloc + 1u, sizeof(*offset));
    struct register_block *state = calloc(impl->num_blocks + 1u, sizeof(*state));
    struct register_decl decl[64];
    uint64_t edges[64] = {0};
    unsigned total = 0, count = 0;
    bool ok = false;
    if (!offset || !state)
        goto done;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
        if (x->intrinsic != nir_intrinsic_decl_reg)
            continue;
        unsigned n = nir_intrinsic_num_components(x);
        if (!n || n > 4u || total + n > 64u || nir_intrinsic_num_array_elems(x) ||
            (nir_intrinsic_bit_size(x) != 1u && nir_intrinsic_bit_size(x) != 32u))
            goto done;
        decl[count++] = (struct register_decl){x->def.index, total, n};
        offset[x->def.index] = total + 1u;
        total += n;
    }
    nir_foreach_block(block, impl)
    {
        struct register_block *p = &state[block->index];
        nir_foreach_instr(instr, block)
        {
            bool write;
            uint64_t use;
            if (!register_access(instr, offset, &write, &use))
                goto done;
            if (write)
                p->write |= use;
            else
                p->read |= use & ~p->write;
        }
    }
    bool moved;
    do {
        moved = false;
        nir_foreach_block_reverse(block, impl)
        {
            struct register_block *p = &state[block->index];
            p->out = 0;
            for (unsigned i = 0; i < 2u; i++)
                if (block->successors[i])
                    p->out |= state[block->successors[i]->index].in;
            uint64_t in = p->read | (p->out & ~p->write);
            moved |= in != p->in;
            p->in = in;
        }
    } while (moved);
    unsigned peak = 0;
    nir_foreach_block(block, impl)
    {
        uint64_t live = state[block->index].out;
        register_interfere(edges, live, live);
        nir_foreach_instr_reverse(instr, block)
        {
            bool write;
            uint64_t use;
            if (!register_access(instr, offset, &write, &use))
                goto done;
            if (write) {
                /* a store destroys the lane even if its written value is dead */
                register_interfere(edges, use, live);
                live &= ~use;
            } else {
                live |= use;
                register_interfere(edges, live, live);
            }
            unsigned n = (unsigned)__builtin_popcountll(live);
            if (n > peak)
                peak = n;
        }
    }

    if (peak > w->register_limit)
        goto done;

    uint64_t physical[SGX535_VERTEX_REGISTERS] = {0};
    bool assigned[64] = {0};
    unsigned highest = 0;
    for (unsigned k = 0; k < count; k++) {
        unsigned i = count, score = 0;
        for (unsigned j = 0; j < count; j++) {
            if (assigned[j])
                continue;
            unsigned s = 64u * decl[j].width;
            for (unsigned c = 0; c < decl[j].width; c++)
                s += (unsigned)__builtin_popcountll(edges[decl[j].offset + c]);
            if (i == count || s > score) {
                i = j;
                score = s;
            }
        }
        assigned[i] = true;
        unsigned n = decl[i].width, base;
        for (base = 0; base + n <= w->register_limit; base++) {
            bool overlap = false;
            for (unsigned c = 0; c < n; c++)
                overlap |= (edges[decl[i].offset + c] & physical[base + c]) != 0;
            if (!overlap)
                break;
        }
        if (base + n > w->register_limit)
            goto done;
        w->reg[decl[i].def] = (uint8_t)(base + 1u);
        for (unsigned c = 0; c < n; c++)
            physical[base + c] |= UINT64_C(1) << (decl[i].offset + c);
        if (base + n > highest)
            highest = base + n;
    }
    w->registers = highest;

    ok = true;
done:
    free(offset);
    free(state);
    return ok;
}

static bool refuse(struct work *w, const char *what)
{
    if (!w->p->refusal)
        w->p->refusal = what;
    return false;
}
static struct sgx535_vertex_source sa(uint32_t index)
{
    return (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)index};
}
static const char instruction_limit[] = "instructions";
static const char constant_refusal[] = "constant registers";
/* The counting attempt: every float dword stays an SA register and the words past SA are counted.
 * The fragment stage's COUNTING does the opposite: it fetches every one. */
#define COUNTING (UINT32_MAX - 1u)
/* The SA register holding KIND/VALUE, appended once. */
static bool constant(struct work *w, uint32_t kind, uint32_t value,
                     struct sgx535_vertex_source *out)
{
    struct sgx535_vertex_nir_program *p = w->p;
    for (uint32_t k = 0; k < p->constant_count; k++)
        if (p->constant[k].kind == kind && p->constant[k].value == value) {
            *out = sa(k);
            return true;
        }
    if (p->constant_count == SGX535_VERTEX_CONSTANTS) {
        if (w->budget == UINT32_MAX)
            return refuse(w, constant_refusal);
        /* A counting attempt's program is not kept, so sa0 stands in for each word past the
         * table. */
        *out = sa(0);
        for (uint32_t k = 0; k < w->excess; k++)
            if (w->over[k].kind == kind && w->over[k].value == value)
                return true;
        if (w->excess == ARRAY_SIZE(w->over))
            return refuse(w, constant_refusal);
        w->over[w->excess++] = (struct sgx535_vertex_constant){kind, value};
        return true;
    }
    p->constant[p->constant_count] = (struct sgx535_vertex_constant){kind, value};
    *out = sa(p->constant_count++);
    return true;
}
static bool emit(struct work *w, uint8_t opcode, struct sgx535_vertex_source a,
                 struct sgx535_vertex_source b, struct sgx535_vertex_source c,
                 struct sgx535_vertex_source *out)
{
    struct sgx535_vertex_nir_program *p = w->p;
    if (p->count == w->instruction_limit)
        return refuse(w, instruction_limit);
    p->instruction[p->count] = (struct sgx535_vertex_instruction){
        .opcode = opcode, .output = -1, .source = {a, b, c}, .uniform = w->uniform};
    *out = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)p->count++};
    return true;
}
/* Appends an instruction that defines no value; AT is its index. */
static bool place(struct work *w, struct sgx535_vertex_instruction x, uint32_t *at)
{
    struct sgx535_vertex_nir_program *p = w->p;
    if (p->count == w->instruction_limit)
        return refuse(w, instruction_limit);
    x.output = -1;
    x.uniform = w->uniform;
    if (at)
        *at = p->count;
    p->instruction[p->count++] = x;
    return true;
}
static struct sgx535_vertex_source register_source(uint32_t r)
{
    return (struct sgx535_vertex_source){SGX535_VERTEX_REGISTER, 0, 0, (uint16_t)r};
}
static bool binary(struct work *w, uint8_t opcode, struct sgx535_vertex_source a,
                   struct sgx535_vertex_source b, struct sgx535_vertex_source *out);
static bool write_register(struct work *w, uint32_t r, struct sgx535_vertex_source v)
{
    w->cached[r] = false;
    /* A move takes no modifiers, which a phi of a negated value brings here. */
    if ((v.negate || v.absolute) && !binary(w, SGX535_VERTEX_MAX, v, v, &v))
        return false;
    return place(w,
                 (struct sgx535_vertex_instruction){
                     .opcode = SGX535_VERTEX_MOV, .source = {v}, .reg = (uint8_t)(r + 1u)},
                 NULL);
}
/* A forward branch continues at the instruction appended next. */
static void land(struct work *w, uint32_t at)
{
    w->p->instruction[at].target = (uint16_t)w->p->count;
}
static const struct sgx535_vertex_source none;
static bool unary(struct work *w, uint8_t opcode, struct sgx535_vertex_source a,
                  struct sgx535_vertex_source *out)
{
    return emit(w, opcode, a, none, none, out);
}
static bool binary(struct work *w, uint8_t opcode, struct sgx535_vertex_source a,
                   struct sgx535_vertex_source b, struct sgx535_vertex_source *out)
{
    return emit(w, opcode, a, b, none, out);
}
static bool mul(struct work *w, struct sgx535_vertex_source a, struct sgx535_vertex_source b,
                struct sgx535_vertex_source *out)
{
    return emit(w, SGX535_VERTEX_MAD, a, b, sa(w->p->zero), out);
}
static struct sgx535_vertex_source negated(struct sgx535_vertex_source s)
{
    s.negate ^= 1u;
    return s;
}

static bool source(struct work *w, const nir_alu_instr *alu, unsigned i, unsigned c,
                   struct sgx535_vertex_source *out)
{
    const nir_def *d = alu->src[i].src.ssa;
    if ((d->bit_size != 32 && d->bit_size != 1) || !w->defined[d->index])
        return refuse(w, "source");
    *out = w->def[d->index][alu->src[i].swizzle[c]];
    return true;
}

/* clamp(X * 2^126, LOW, 1): 1.0 for a positive X, LOW for a negative one, 0.0 for zero. The product
 * of a normal float reaches 1. */
static bool clamp_scaled(struct work *w, struct sgx535_vertex_source x,
                         struct sgx535_vertex_source low, struct sgx535_vertex_source *out)
{
    struct sgx535_vertex_source big, t;
    return constant(w, SGX535_VERTEX_LITERAL, 0x7e800000u, &big) && mul(w, x, big, &t) &&
           binary(w, SGX535_VERTEX_MAX, t, low, &t) &&
           binary(w, SGX535_VERTEX_MIN, t, sa(w->p->one), out);
}
/* A < B is clamp(D * 2^126, 0, 1) with D = B - A, A != B the same of |D|; the other comparisons
 * (COMPLEMENT) are clamp(1 - D * 2^126, 0, 1), one minus these: true for a NaN D, as two equal
 * infinities have, which the MIN before the MAX makes. EXACT says that unequal operands differ by
 * at least 2^-126. Otherwise the difference of two normal floats below 2^-102 can be a denormal,
 * which the scale leaves below 1 or the USSE flushes, so D is the larger of B - A and S = B * 2^126
 * - A * 2^126 (of their absolute values). Below 2^-102 S has the sign of B - A and is at least
 * 2^-23 from zero. Where a scaled operand overflows, B - A decides and S is an infinity of its sign
 * or a NaN, which MAX drops. The products add -0 because the link's fuse() folds a product with a
 * +0 addend into its reader: S must not depend on whether the USSE's MAD rounds the product first.
 */
static bool step(struct work *w, struct sgx535_vertex_source a, struct sgx535_vertex_source b,
                 bool unequal, bool complement, bool exact, struct sgx535_vertex_source *out)
{
    struct sgx535_vertex_source d, big, t, tb, scaled = {0};
    if (!emit(w, SGX535_VERTEX_MAD, b, sa(w->p->one), negated(a), &d))
        return false;
    if (!exact && (!constant(w, SGX535_VERTEX_LITERAL, 0x7e800000u, &big) ||
                   !emit(w, SGX535_VERTEX_MAD, a, big, negated(sa(w->p->zero)), &t) ||
                   !emit(w, SGX535_VERTEX_MAD, b, big, negated(sa(w->p->zero)), &tb) ||
                   !emit(w, SGX535_VERTEX_MAD, tb, sa(w->p->one), negated(t), &scaled)))
        return false;
    if (unequal) {
        d.absolute = 1;
        d.negate = 0;
        scaled.absolute = 1;
        scaled.negate = 0;
    }
    if (!exact && !binary(w, SGX535_VERTEX_MAX, d, scaled, &d))
        return false;
    if (!complement)
        return clamp_scaled(w, d, sa(w->p->zero), out);
    return constant(w, SGX535_VERTEX_LITERAL, 0x7e800000u, &big) &&
           emit(w, SGX535_VERTEX_MAD, d, negated(big), sa(w->p->one), &t) &&
           binary(w, SGX535_VERTEX_MIN, t, sa(w->p->one), &t) &&
           binary(w, SGX535_VERTEX_MAX, t, sa(w->p->zero), out);
}
/* step()'s EXACT: an operand is a constant that is zero or has a biased exponent of 25 or more
 * (2^-102) and is not NaN. */
static bool exact_difference(const nir_alu_instr *x)
{
    for (unsigned k = 0; k < 2u; ++k) {
        if (!nir_src_is_const(x->src[k].src))
            continue;
        const uint32_t v = nir_src_as_const_value(x->src[k].src)[x->src[k].swizzle[0]].u32;
        const uint32_t exponent = v >> 23 & 0xffu;
        if (!(v & 0x7fffffffu) || (exponent >= 25u && (exponent < 255u || !(v & 0x7fffffu))))
            return true;
    }
    return false;
}
/* Marks a compare of a value with itself, before each operand loads a register of its own. The mark
 * is no_signed_wrap, which means nothing on a compare. */
static bool mark_own_compare(nir_builder *b, nir_alu_instr *x, void *data)
{
    (void)b, (void)data;
    if (x->op != nir_op_feq && x->op != nir_op_fneu && x->op != nir_op_seq && x->op != nir_op_sne)
        return false;
    x->no_signed_wrap = nir_alu_srcs_equal(x, x, 0, 1);
    return x->no_signed_wrap;
}
/* X compared with itself: no but for a NaN, which MIN and MAX leave out: max(min(-|x|, 1), 0) is
 * 1 for it and 0 for every number and infinity. */
static bool own_nan(struct work *w, struct sgx535_vertex_source x, bool equal,
                    struct sgx535_vertex_source *out)
{
    x.absolute = x.negate = 1;
    return binary(w, SGX535_VERTEX_MIN, x, sa(w->p->one), out) &&
           binary(w, SGX535_VERTEX_MAX, *out, sa(w->p->zero), out) &&
           (!equal || emit(w, SGX535_VERTEX_MAD, *out, negated(sa(w->p->one)), sa(w->p->one), out));
}
/* Of two 32-bit operands (integers are floats by now) or, for ine, ixor and ieq, two 1-bit
 * Booleans. */
static bool compare(struct work *w, const nir_alu_instr *x, const struct sgx535_vertex_source *s,
                    struct sgx535_vertex_source *out)
{
    const nir_op op = x->op;
    const bool bools = op == nir_op_ine || op == nir_op_ixor || op == nir_op_ieq;
    const bool ordering =
        op == nir_op_flt || op == nir_op_slt || op == nir_op_fge || op == nir_op_sge;
    const bool complement = op == nir_op_fge || op == nir_op_sge || op == nir_op_feq ||
                            op == nir_op_seq || op == nir_op_ieq;
    if (!bools && !ordering && x->no_signed_wrap)
        return own_nan(w, s[0], complement, out);
    return nir_src_bit_size(x->src[0].src) == (bools ? 1u : 32u) &&
           step(w, s[0], s[1], !ordering, complement, bools || exact_difference(x), out);
}
static bool direct_if_compare(const struct work *w, const nir_alu_instr *x)
{
    if (!w->reused || !x || (x->op != nir_op_flt && x->op != nir_op_fge) ||
        x->def.num_components != 1u || x->def.bit_size != 1u)
        return false;
    bool finite_constant = false;
    for (unsigned k = 0; k < 2u; ++k) {
        const nir_def *d = x->src[k].src.ssa;
        const unsigned c = x->src[k].swizzle[0];
        if (!w->defined[d->index] || w->def[d->index][c].negate || w->def[d->index][c].absolute)
            return false;
        if (nir_src_is_const(x->src[k].src)) {
            const nir_const_value *v = nir_src_as_const_value(x->src[k].src);
            finite_constant |= (v[c].u32 & 0x7f800000u) != 0x7f800000u;
        }
    }
    /* FSUB keeps an ordered comparison with a finite constant. Two infinities would make a NaN, and
     * the branch must test the predicate itself, not its inverse. */
    if (!finite_constant)
        return false;
    bool seen = false;
    nir_foreach_use_including_if(use, &x->def)
    {
        if (!nir_src_is_if(use))
            return false;
        seen = true;
    }
    return seen;
}

static bool alu(struct work *w, const nir_alu_instr *x)
{
    const nir_def *d = &x->def;
    unsigned n = d->num_components, inputs = nir_op_infos[x->op].num_inputs;
    struct sgx535_vertex_source s[4], r = none, t;
    struct sgx535_vertex_source *out = w->def[d->index];
    if (d->bit_size != 32 && d->bit_size != 1)
        return refuse(w, "bit size");
    if (x->op == nir_op_mov || x->op == nir_op_vec2 || x->op == nir_op_vec3 ||
        x->op == nir_op_vec4) {
        for (unsigned c = 0; c < n; c++)
            if (!source(w, x, x->op == nir_op_mov ? 0 : c, x->op == nir_op_mov ? c : 0, &out[c]))
                return false;
        w->defined[d->index] = true;
        return true;
    }
    /* the vector-reading operations; everything else is scalar here */
    if (x->op == nir_op_fdot2 || x->op == nir_op_fdot3 || x->op == nir_op_fdot4) {
        unsigned size = x->op == nir_op_fdot2 ? 2 : x->op == nir_op_fdot3 ? 3 : 4;
        if (n != 1)
            return refuse(w, "vector dot product");
        for (unsigned c = 0; c < size; c++) {
            if (!source(w, x, 0, c, &s[0]) || !source(w, x, 1, c, &s[1]) ||
                !emit(w, SGX535_VERTEX_MAD, s[0], s[1], c ? r : sa(w->p->zero), &r))
                return false;
        }
        out[0] = r;
        w->defined[d->index] = true;
        return true;
    }
    if (n != 1 || inputs > 3)
        return refuse(w, "vector operation");
    for (unsigned i = 0; i < inputs; i++)
        if (!source(w, x, i, 0, &s[i]))
            return false;
    if (direct_if_compare(w, x))
        return true;
    switch (x->op) {
    case nir_op_fneg:
        r = negated(s[0]);
        break;
    case nir_op_fabs:
        r = s[0];
        r.negate = 0;
        r.absolute = 1;
        break;
    case nir_op_fadd:
        if (!emit(w, SGX535_VERTEX_MAD, s[0], sa(w->p->one), s[1], &r))
            return false;
        break;
    case nir_op_fmul:
        if (!mul(w, s[0], s[1], &r))
            return false;
        break;
    case nir_op_ffma:
        if (!emit(w, SGX535_VERTEX_MAD, s[0], s[1], s[2], &r))
            return false;
        break;
    case nir_op_fmin:
    case nir_op_fmax:
        if (!binary(w, x->op == nir_op_fmin ? SGX535_VERTEX_MIN : SGX535_VERTEX_MAX, s[0], s[1],
                    &r))
            return false;
        break;
    case nir_op_frcp:
    case nir_op_frsq:
    case nir_op_fexp2:
    case nir_op_flog2:
        if (!unary(w,
                   x->op == nir_op_frcp    ? SGX535_VERTEX_RCP
                   : x->op == nir_op_frsq  ? SGX535_VERTEX_RSQ
                   : x->op == nir_op_fexp2 ? SGX535_VERTEX_EXP
                                           : SGX535_VERTEX_LOG,
                   s[0], &r))
            return false;
        break;
    case nir_op_ffract: /* x - floor(x) */
        if (!binary(w, SGX535_VERTEX_FRC, s[0], s[0], &r))
            return false;
        break;
    case nir_op_ffloor: /* -(0 - floor(x)) */
        if (!binary(w, SGX535_VERTEX_FRC, sa(w->p->zero), s[0], &t))
            return false;
        r = negated(t);
        break;
    case nir_op_fceil: /* 0 - floor(-x) */
        if (!binary(w, SGX535_VERTEX_FRC, sa(w->p->zero), negated(s[0]), &r))
            return false;
        break;
    case nir_op_fsign:
        if (!clamp_scaled(w, s[0], negated(sa(w->p->one)), &r))
            return false;
        break;
    case nir_op_ftrunc: /* sign(x) floor(|x|), the floor as 0 - floor(|x|) negated */
        r = s[0];
        r.negate = 0;
        r.absolute = 1;
        if (!clamp_scaled(w, s[0], negated(sa(w->p->one)), &t) ||
            !binary(w, SGX535_VERTEX_FRC, sa(w->p->zero), r, &r) ||
            !emit(w, SGX535_VERTEX_MAD, t, negated(r), sa(w->p->zero), &r))
            return false;
        break;
    case nir_op_flt:
    case nir_op_slt:
    case nir_op_fge:
    case nir_op_sge:
    case nir_op_fneu:
    case nir_op_sne:
    case nir_op_feq:
    case nir_op_seq:
    case nir_op_ine:
    case nir_op_ixor:
    case nir_op_ieq:
        if (!compare(w, x, s, &r))
            return false;
        break;
    case nir_op_b2f32:
        r = s[0];
        break;
    case nir_op_b2b1: /* a 32-bit Boolean's dword, 0 or ~0 (0.0 or -1.0 at upload), != 0.0 */
        if (!step(w, s[0], sa(w->p->zero), true, false, true, &r))
            return false;
        break;
    case nir_op_inot:
        if (d->bit_size != 1 ||
            !emit(w, SGX535_VERTEX_MAD, s[0], negated(sa(w->p->one)), sa(w->p->one), &r))
            return false;
        break;
    case nir_op_iand:
    case nir_op_ior:
        if (d->bit_size != 1 ||
            !binary(w, x->op == nir_op_iand ? SGX535_VERTEX_MIN : SGX535_VERTEX_MAX, s[0], s[1],
                    &r))
            return false;
        break;
    case nir_op_bcsel: /* of a 1-bit bool, 0.0 or 1.0 */
    case nir_op_fcsel: /* s0 != 0.0 ? s1 : s2 */
        if ((x->op == nir_op_bcsel && nir_src_bit_size(x->src[0].src) != 1) ||
            !emit(w, SGX535_VERTEX_SELECT, s[0], s[1], s[2], &r))
            return false;
        break;
    default:
        return refuse(w, nir_op_infos[x->op].name);
    }
    out[0] = r;
    w->defined[d->index] = true;
    return true;
}

static bool constant_offset(const nir_src *src, uint32_t *value)
{
    if (!nir_src_is_const(*src) || src->ssa->num_components != 1)
        return false;
    *value = (uint32_t)nir_src_as_uint(*src);
    return true;
}
/* The first CB0 dword a uniform load at a constant offset reads. */
static bool uniform_word(const nir_intrinsic_instr *x, uint32_t *offset)
{
    uint32_t base;
    if (x->intrinsic == nir_intrinsic_load_ubo) {
        if (!constant_offset(&x->src[0], &base) || base || !constant_offset(&x->src[1], offset) ||
            (*offset & 3u))
            return false;
        *offset /= 4u;
        return true;
    }
    if (!constant_offset(&x->src[0], offset))
        return false;
    *offset += (uint32_t)nir_intrinsic_base(x);
    return true;
}
/* Whether a uniform load reads integers or Booleans (integers_as_floats). */
static bool integer_load(const nir_intrinsic_instr *x)
{
    return x->intrinsic == nir_intrinsic_load_uniform &&
           nir_intrinsic_dest_type(x) == nir_type_int32;
}
/* sgx535_nir_uniform_dword for the loop limits. */
static bool limit_dword(const void *data, const nir_intrinsic_instr *in, uint32_t *dword,
                        bool *integer)
{
    (void)data;
    if ((in->intrinsic != nir_intrinsic_load_uniform && in->intrinsic != nir_intrinsic_load_ubo) ||
        !uniform_word(in, dword) || *dword >= MEMORY_BASE)
        return false;
    *integer = integer_load(in);
    return true;
}
static bool spilled(const struct work *w, uint32_t word)
{
    return word < w->spill_bits && BITSET_TEST(w->spill, word);
}
/* The integer ops nir_lower_int_to_float handles; any other is refused by name before it runs. */
static bool lowered_integer_op(nir_op op)
{
    switch (op) {
    case nir_op_mov:
    case nir_op_vec2:
    case nir_op_vec3:
    case nir_op_vec4:
    case nir_op_bcsel:
    case nir_op_i32csel_gt:
    case nir_op_i32csel_ge:
        return true;
    case nir_op_b2i32:
    case nir_op_i2f32:
    case nir_op_u2f32:
    case nir_op_f2i32:
    case nir_op_f2u32:
        return true;
    case nir_op_ilt:
    case nir_op_ige:
    case nir_op_ieq:
    case nir_op_ine:
    case nir_op_ult:
    case nir_op_uge:
    case nir_op_ball_iequal2:
    case nir_op_ball_iequal3:
    case nir_op_ball_iequal4:
    case nir_op_bany_inequal2:
    case nir_op_bany_inequal3:
    case nir_op_bany_inequal4:
        return true;
    case nir_op_iadd:
    case nir_op_isub:
    case nir_op_imul:
    case nir_op_idiv:
    case nir_op_iabs:
    case nir_op_ineg:
    case nir_op_imax:
    case nir_op_imin:
    case nir_op_umax:
    case nir_op_umin:
        return true;
    default:
        return false;
    }
}
static bool integer_type(nir_alu_type type)
{
    nir_alu_type base = nir_alu_type_get_base_type(type);
    return base == nir_type_int || base == nir_type_uint;
}
/* Every uniform read at a constant offset as one with the dword in its base, and a memory word's as
 * the word itself. Runs before nir_lower_int_to_float turns the offsets' integer constants into
 * floats (a byte offset of 16 would read as 0x41800000). */
static void uniform_words_in_base(struct work *w, nir_function_impl *impl)
{
    const struct sgx535_vertex_nir_program *p = w->p;
    nir_builder b = nir_builder_create(impl);
    nir_foreach_block(block, impl)
    {
        nir_foreach_instr_safe(instr, block)
        {
            nir_intrinsic_instr *x;
            uint32_t word;
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            x = nir_instr_as_intrinsic(instr);
            if ((x->intrinsic != nir_intrinsic_load_ubo &&
                 x->intrinsic != nir_intrinsic_load_uniform) ||
                !uniform_word(x, &word))
                continue;
            b.cursor = nir_before_instr(instr);
            if (word >= MEMORY_BASE && x->def.bit_size == 32 &&
                word - MEMORY_BASE + x->def.num_components <= p->memory_words) {
                nir_const_value value[NIR_MAX_VEC_COMPONENTS] = {0};
                for (unsigned c = 0; c < x->def.num_components; c++)
                    value[c].u32 = p->memory[word - MEMORY_BASE + c];
                nir_def_replace(&x->def, nir_build_imm(&b, x->def.num_components, 32, value));
                continue;
            }
            nir_def_replace(&x->def, nir_load_uniform(&b, x->def.num_components, x->def.bit_size,
                                                      nir_imm_int(&b, 0), .base = (int)word));
        }
    }
    nir_progress(true, impl, nir_metadata_control_flow);
}
/* X, an indexed read of UBO 0 whose offset is a float by now, as a read of integers in the uniform
 * space. */
static void indexed_integers(nir_builder *b, nir_intrinsic_instr *x)
{
    b->cursor = nir_before_instr(&x->instr);
    nir_def_replace(
        &x->def, nir_load_uniform(
                     b, x->def.num_components, 32, nir_fmul_imm(b, x->src[1].ssa, 0.25), .base = 0,
                     .range = (nir_intrinsic_range_base(x) + nir_intrinsic_range(x)) / 4u,
                     .dest_type = nir_type_int32));
}
/* Marks the uniform reads of integers with the destination type int32 (integer_load), then makes
 * the integer ops and constants float ones. A read both ways, or an integer op without a float
 * form, is refused; so is an indexed read of integers, which the copy holds as they are, but in the
 * last program, which converts them itself. */
static bool integers_as_floats(struct work *w, nir_shader *s)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    BITSET_WORD *float_types, *int_types;
    bool ok = true, sign_bits = false;
    uniform_words_in_base(w, impl);
    NIR_PASS(sign_bits, s, nir_shader_alu_pass, sgx535_nir_lower_sign_bits,
             nir_metadata_control_flow, NULL);
    if (sign_bits)
        NIR_PASS(_, s, nir_opt_dce);
    nir_foreach_block(block, impl)
    {
        nir_foreach_instr(instr, block)
        {
            if (instr->type != nir_instr_type_alu)
                continue;
            const nir_alu_instr *x = nir_instr_as_alu(instr);
            const nir_op_info *info = &nir_op_infos[x->op];
            bool integer = x->def.bit_size != 1 && integer_type(info->output_type);
            for (unsigned i = 0; i < info->num_inputs; i++)
                integer |= x->src[i].src.ssa->bit_size != 1 && integer_type(info->input_types[i]);
            if (integer && !lowered_integer_op(x->op))
                return refuse(w, info->name);
        }
    }
    nir_index_ssa_defs(impl);
    float_types = BITSET_CALLOC(impl->ssa_alloc);
    int_types = BITSET_CALLOC(impl->ssa_alloc);
    if (!float_types || !int_types) {
        free(float_types);
        free(int_types);
        return refuse(w, "memory");
    }
    nir_gather_types(impl, float_types, int_types);
    nir_foreach_block(block, impl)
    {
        nir_foreach_instr(instr, block)
        {
            if (!ok || instr->type != nir_instr_type_intrinsic)
                continue;
            nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
            const bool ubo = x->intrinsic == nir_intrinsic_load_ubo;
            instr->pass_flags = 0;
            if ((!ubo && x->intrinsic != nir_intrinsic_load_uniform) ||
                !BITSET_TEST(int_types, x->def.index))
                continue;
            if (ubo && (!w->last || x->def.bit_size != 32 || !nir_src_is_const(x->src[0]) ||
                        nir_src_as_uint(x->src[0]) || nir_intrinsic_align_mul(x) < 4 ||
                        (nir_intrinsic_align_offset(x) & 3u)))
                ok = refuse(w, "indirect integer uniform");
            else if (BITSET_TEST(float_types, x->def.index))
                ok = refuse(w, "uniform read as integer and float");
            else if (ubo)
                instr->pass_flags = 1;
            else
                nir_intrinsic_set_dest_type(x, nir_type_int32);
        }
    }
    free(float_types);
    free(int_types);
    if (ok) {
        NIR_PASS(_, s, nir_shader_alu_pass, sgx535_nir_lower_idiv, nir_metadata_control_flow, NULL);
        NIR_PASS(_, s, nir_lower_int_to_float);
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block)
        {
            if (instr->type == nir_instr_type_intrinsic && instr->pass_flags)
                indexed_integers(&b, nir_instr_as_intrinsic(instr));
        }
        nir_progress(true, impl, nir_metadata_control_flow);
    }
    return ok;
}

/* Component C of the vec4 QUAD, which a LOAD4 read, as a float: INTEGER converts it as the upload
 * converts an SA register's (past 2^24 cut off, not rounded to the nearest). */
static bool fetched_dword(struct work *w, struct sgx535_vertex_source quad, uint32_t c,
                          bool integer, struct sgx535_vertex_source *out)
{
    if (!unary(w, SGX535_VERTEX_LOAD_LANE, quad, out))
        return false;
    w->p->instruction[w->p->count - 1u].condition = (uint8_t)c;
    return !integer || unary(w, SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S32, 0u), *out, out);
}
static bool indirect_uniform(struct work *w, const nir_intrinsic_instr *x)
{
    bool ubo = x->intrinsic == nir_intrinsic_load_ubo;
    const nir_def *index = x->src[ubo ? 1 : 0].ssa;
    struct sgx535_vertex_source scale, base = sa(w->p->zero), offset, mask, value, slot;
    const bool memory = !ubo && (uint32_t)nir_intrinsic_base(x) >= MEMORY_BASE;
    if (!w->defined[index->index] || index->num_components != 1 || index->bit_size != 32 ||
        (ubo && (nir_intrinsic_align_mul(x) < 4 || (nir_intrinsic_align_offset(x) & 3u))))
        return refuse(w, "indirect uniform offset");
    slot = w->def[index->index][0];
    if (memory) {
        /* An index out of range reads the array's nearest element, as if-else trees do; the draw's
         * mask only bounds the address. */
        const uint32_t range = nir_intrinsic_range(x);
        float last = (float)(range - MIN2(range, x->def.num_components));
        struct sgx535_vertex_source high;
        uint32_t bits;
        memcpy(&bits, &last, sizeof(bits));
        if (!constant(w, SGX535_VERTEX_LITERAL, bits, &high) ||
            !binary(w, SGX535_VERTEX_MIN, slot, high, &slot) ||
            !binary(w, SGX535_VERTEX_MAX, slot, sa(w->p->zero), &slot))
            return false;
    }
    if (ubo && w->p->memory_words) {
        float first = (float)w->p->memory_words;
        uint32_t bits;
        memcpy(&bits, &first, sizeof(bits));
        if (!constant(w, SGX535_VERTEX_LITERAL, bits, &base))
            return false;
    } else if (!ubo) {
        /* the copy holds the memory words first, then CB0 */
        const uint32_t at = (uint32_t)nir_intrinsic_base(x);
        float first = (float)(at >= MEMORY_BASE ? at - MEMORY_BASE : at + w->p->memory_words);
        uint32_t bits;
        memcpy(&bits, &first, sizeof(bits));
        if (!constant(w, SGX535_VERTEX_LITERAL, bits, &base))
            return false;
    }
    /* The static offset is added before the pack, and a UBO's byte offset becomes dwords here. */
    if (!constant(w, SGX535_VERTEX_LITERAL, ubo ? 0x3e800000u : 0x3f800000u, &scale) ||
        !emit(w, SGX535_VERTEX_MAD, slot, scale, base, &offset) ||
        !constant(w, SGX535_VERTEX_CB0_MASK, 0, &mask) ||
        !binary(w, SGX535_VERTEX_LOAD4, offset, mask, &value))
        return false;
    /* A fetch keeps .skipinv in task-uniform code too, the only witnessed form: a program whose
     * branch condition reads its value is refused (memory_condition) or, the last one, branches for
     * each instance (each_instance). */
    w->p->instruction[w->p->count - 1u].uniform = 0;
    for (uint32_t c = 0; c < x->def.num_components; c++)
        if (!fetched_dword(w, value, c, integer_load(x), &w->def[x->def.index][c]))
            return false;
    w->defined[x->def.index] = true;
    return true;
}

/* CB0 dword WORD, or from MEMORY_BASE a memory word, from the draw's copy, by the block's latest
 * LOAD4 if it is of the same vec4. */
static bool fetch_word(struct work *w, uint32_t word, bool integer,
                       struct sgx535_vertex_source *out)
{
    struct sgx535_vertex_nir_program *p = w->p;
    const bool memory = word >= MEMORY_BASE;
    if (memory && word - MEMORY_BASE >= p->memory_words)
        return refuse(w, "memory index");
    for (uint32_t k = 0; k < w->fetched_count; k++)
        if (w->fetched[k].word == word && w->fetched[k].integer == integer) {
            *out = w->fetched[k].value;
            return true;
        }
    if (w->quad_group != word / 4u) {
        const uint32_t at = (word & ~3u) + (memory ? -MEMORY_BASE : p->memory_words);
        struct sgx535_vertex_source index, mask;
        if (at > UINT16_MAX)
            return refuse(w, "constant index");
        if (!emit(w, SGX535_VERTEX_INDEX, none, none, none, &index))
            return false;
        p->instruction[p->count - 1u].target = (uint16_t)at;
        p->instruction[p->count - 1u].uniform = 0;
        if (!constant(w, SGX535_VERTEX_CB0_MASK, 0, &mask) ||
            !binary(w, SGX535_VERTEX_LOAD4, index, mask, &w->quad))
            return false;
        p->instruction[p->count - 1u].uniform = 0; /* as indirect_uniform's fetch */
        w->quad_group = word / 4u;
    }
    if (!fetched_dword(w, w->quad, word & 3u, integer, out))
        return false;
    if (!memory && word + 1u > p->cb0_words)
        p->cb0_words = word + 1u;
    if (w->fetched_count < ARRAY_SIZE(w->fetched)) {
        w->fetched[w->fetched_count].word = word;
        w->fetched[w->fetched_count].integer = integer;
        w->fetched[w->fetched_count++].value = *out;
    }
    return true;
}
/* The N dwords from OFFSET: SA registers, or the copy's for the spilled ones and memory's. */
static bool direct_words(struct work *w, const nir_intrinsic_instr *x, uint32_t offset, uint32_t n)
{
    const bool integer = integer_load(x);
    for (uint32_t c = 0; c < n; c++) {
        struct sgx535_vertex_source *out = &w->def[x->def.index][c];
        const uint32_t word = offset + c;
        if (word >= MEMORY_BASE || spilled(w, word)
                ? !fetch_word(w, word, integer, out)
                : !constant(w, integer ? SGX535_VERTEX_INTEGER : SGX535_VERTEX_WORD, word, out))
            return false;
    }
    return true;
}

/* S as a value without modifiers, which a local access's operands must be. */
static bool plain_value(struct work *w, struct sgx535_vertex_source s,
                        struct sgx535_vertex_source *out)
{
    if (s.kind == SGX535_VERTEX_VALUE && !s.negate && !s.absolute) {
        *out = s;
        return true;
    }
    return s.negate || s.absolute ? binary(w, SGX535_VERTEX_MAX, s, s, out)
                                  : unary(w, SGX535_VERTEX_MOV, s, out);
}
/* Declared at the program's first access. */
static bool local_declare(struct work *w)
{
    struct sgx535_vertex_source area;
    if (w->local_open)
        return true;
    if (!constant(w, SGX535_VERTEX_LOCAL, w->local_stride, &area) ||
        !emit(w, SGX535_VERTEX_LOCAL_AREA, area, none, none, &area))
        return false;
    w->p->instruction[w->p->count - 1u].target = (uint16_t)w->local_stride;
    w->local_open = true;
    return true;
}
/* arrays_to_local has clamped the address; the mask here keeps it in the area. The byte offset is
 * stride << 16 | 4 c: the hardware adds the instance's multiple of the stride. */
static bool local_access(struct work *w, const nir_intrinsic_instr *x)
{
    const struct scratch_access s = scratch_access_of(x);
    struct sgx535_vertex_source index = w->local_zero;
    if (!w->local_stride || s.address->ssa->num_components != 1 ||
        !w->defined[s.address->ssa->index] || (s.store && !w->defined[s.value->index]) ||
        (s.direct && (s.at == UINT32_MAX || s.at + s.components > w->local_stride / 4u)))
        return refuse(w, "scratch access");
    if (!local_declare(w))
        return false;
    if (!s.direct || !w->local_zero_ready) {
        struct sgx535_vertex_source mask,
            from = s.direct ? sa(w->p->zero) : w->def[s.address->ssa->index][0];
        if (!plain_value(w, from, &from) ||
            !constant(w, SGX535_VERTEX_LITERAL, w->local_mask, &mask) ||
            !binary(w, SGX535_VERTEX_LOCAL_INDEX, from, mask, &index))
            return false;
        if (s.direct) {
            w->local_zero = index;
            w->local_zero_ready = true;
        }
    }
    for (unsigned c = 0; c < s.components; c++) {
        struct sgx535_vertex_source offset, value;
        if (!(s.wanted >> c & 1u)) {
            if (!s.store)
                w->def[x->def.index][c] = sa(w->p->zero);
            continue;
        }
        if (!constant(w, SGX535_VERTEX_LITERAL, w->local_stride << 16 | 4u * (s.at + c), &offset))
            return false;
        if (!s.store) {
            if (!binary(w, SGX535_VERTEX_LOCAL_LOAD, index, offset, &w->def[x->def.index][c]))
                return false;
            continue;
        }
        value = w->def[s.value->index][c];
        if ((value.negate || value.absolute) && !binary(w, SGX535_VERTEX_MAX, value, value, &value))
            return false;
        if (!place(w,
                   (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_LOCAL_STORE,
                                                      .source = {index, offset, value}},
                   NULL))
            return false;
    }
    if (!s.store)
        w->defined[x->def.index] = true;
    return true;
}

/* The outputs GL's vertex colour clamp covers. */
static bool vertex_color(unsigned location)
{
    return location == VARYING_SLOT_COL0 || location == VARYING_SLOT_COL1 ||
           location == VARYING_SLOT_BFC0 || location == VARYING_SLOT_BFC1;
}

/* Whether the value SRC stores is the same on every vertex of the draw. A register's load is judged
 * by its declaration, which nir_convert_from_ssa marks from its phi web; the load's own def keeps
 * NIR's divergent default. After a loop whose exit is divergent no register is invariant: a
 * header's phi is uniform in each round, but instances leave at different rounds. */
static bool vertex_invariant(const struct work *w, nir_src *src)
{
    const nir_intrinsic_instr *load = nir_load_reg_for_def(src->ssa);
    if (load)
        return !w->divergent_loop && !nir_intrinsic_divergent(nir_reg_get_decl(load->src[0].ssa));
    return !nir_src_is_divergent(src);
}

/* Whether IMPL has a loop whose break or continue differs between instances. */
static bool divergent_loop(nir_function_impl *impl)
{
    nir_foreach_block(block, impl)
    {
        for (nir_cf_node *node = block->cf_node.parent; node; node = node->parent)
            if (node->type == nir_cf_node_loop && nir_loop_is_divergent(nir_cf_node_as_loop(node)))
                return true;
    }
    return false;
}

static bool intrinsic(struct work *w, const nir_intrinsic_instr *x)
{
    struct sgx535_vertex_nir_program *p = w->p;
    uint32_t base, offset, component, n;
    switch (x->intrinsic) {
    case nir_intrinsic_load_input:
        base = (uint32_t)nir_intrinsic_base(x);
        component = (uint32_t)nir_intrinsic_component(x);
        n = x->def.num_components;
        if (x->def.bit_size != 32 || !constant_offset(&x->src[0], &offset) || offset ||
            base >= SGX535_VERTEX_INPUTS || component + n > 4)
            return refuse(w, "input");
        for (uint32_t c = 0; c < n; c++)
            w->def[x->def.index][c] = (struct sgx535_vertex_source){
                SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u * base + component + c)};
        p->input_components[base] |= ((1u << n) - 1u) << component;
        if (base + 1u > p->input_count)
            p->input_count = base + 1u;
        break;
    case nir_intrinsic_load_ubo:
    case nir_intrinsic_load_uniform:
        n = x->def.num_components;
        if (x->def.bit_size != 32 || n > 4u)
            return refuse(w, "uniform size");
        if (x->intrinsic == nir_intrinsic_load_ubo) {
            if (!constant_offset(&x->src[0], &base) || base)
                return refuse(w, "uniform buffer");
            if (!constant_offset(&x->src[1], &offset))
                return indirect_uniform(w, x);
            if (offset & 3u)
                return refuse(w, "uniform offset");
            offset /= 4u;
        } else {
            if (!constant_offset(&x->src[0], &offset))
                return indirect_uniform(w, x);
            offset += (uint32_t)nir_intrinsic_base(x);
        }
        if (!direct_words(w, x, offset, n))
            return false;
        break;
    case nir_intrinsic_decl_reg:
        n = nir_intrinsic_num_components(x);
        if (nir_intrinsic_num_array_elems(x) ||
            (nir_intrinsic_bit_size(x) != 32 && nir_intrinsic_bit_size(x) != 1))
            return refuse(w, "register");
        if (w->reused && w->reg[x->def.index])
            return true;
        if (w->registers + n > w->register_limit)
            return refuse(w, "registers");
        w->reg[x->def.index] = (uint8_t)(w->registers + 1u);
        w->registers += n;
        return true;
    case nir_intrinsic_load_reg: {
        const nir_def *decl = x->src[0].ssa;
        if (!w->reg[decl->index] || nir_intrinsic_base(x) || nir_intrinsic_legacy_fabs(x) ||
            nir_intrinsic_legacy_fneg(x))
            return refuse(w, "register");
        /* the value here: a later write changes the register */
        for (uint32_t c = 0; c < x->def.num_components; c++) {
            uint32_t reg = w->reg[decl->index] - 1u + c;
            struct sgx535_vertex_source *dst = &w->def[x->def.index][c];
            if (w->reused && w->cached[reg] && w->cache_uniform[reg] == w->uniform) {
                *dst = w->cache[reg];
                continue;
            }
            if (!emit(w, SGX535_VERTEX_MOV, register_source(reg), none, none, dst))
                return false;
            w->cache[reg] = *dst;
            w->cached[reg] = true;
            w->cache_uniform[reg] = w->uniform;
        }
        break;
    }
    case nir_intrinsic_store_reg: {
        const nir_def *v = x->src[0].ssa, *decl = x->src[1].ssa;
        uint32_t mask = nir_intrinsic_write_mask(x);
        if (!w->reg[decl->index] || nir_intrinsic_base(x) || nir_intrinsic_legacy_fsat(x) ||
            !w->defined[v->index])
            return refuse(w, "register");
        for (uint32_t c = 0; c < 4; c++)
            if (mask >> c & 1u &&
                !write_register(w, w->reg[decl->index] - 1u + c, w->def[v->index][c]))
                return false;
        return true;
    }
    case nir_intrinsic_store_output: {
        nir_io_semantics io = nir_intrinsic_io_semantics(x);
        uint32_t mask = nir_intrinsic_write_mask(x), written = 0, k = 0;
        struct sgx535_vertex_source *slot;
        const nir_def *v = x->src[0].ssa;
        component = (uint32_t)nir_intrinsic_component(x);
        if (!constant_offset(&x->src[1], &offset) || offset || v->bit_size != 32 ||
            !w->defined[v->index] || w->depth)
            return refuse(w, "output");
        if (io.location == VARYING_SLOT_POS)
            slot = p->position;
        else {
            /* its entry by location, made at the first store */
            while (k < p->output_count && p->output[k].location != io.location)
                k++;
            if (k == SGX535_VERTEX_NIR_OUTPUTS)
                return refuse(w, "more than 16 outputs");
            if (k == p->output_count)
                p->output[p->output_count++] = (struct sgx535_vertex_nir_output){
                    (uint16_t)io.location, 0, vertex_color(io.location), {{0}}};
            slot = p->output[k].source;
        }
        for (uint32_t c = 0; c < 4; c++)
            if (mask >> c & 1u) {
                if (component + c >= 4)
                    return refuse(w, "output component");
                slot[component + c] = w->def[v->index][c];
                written |= 1u << (component + c);
            }
        if (io.location == VARYING_SLOT_POS)
            w->position_written |= written;
        else {
            p->output[k].written |= (uint8_t)written;
            /* a store is outside control flow (w->depth), so only its value can differ by vertex */
            if (vertex_invariant(w, (nir_src *)&x->src[0]))
                p->output[k].invariant |= (uint8_t)written;
            else
                p->output[k].invariant &= (uint8_t)~written;
        }
        return true;
    }
    case nir_intrinsic_load_scratch:
    case nir_intrinsic_store_scratch:
        return local_access(w, x);
    default:
        return refuse(w, nir_intrinsic_infos[x->intrinsic].name);
    }
    w->defined[x->def.index] = true;
    return true;
}

/* A POW of an ARB vertex program: exp2(log2(x) * y), whose product is a NaN for x = y = 0. With a
 * finite logarithm of 0 the power is 1 there, and still 0 or infinity for an exponent of more than
 * 1e-28 either way. Mesa writes LIT and the fixed function's lighting so (lit-zero-power.patch). */
static bool zero_power(nir_builder *b, nir_alu_instr *power, void *data)
{
    nir_alu_instr *product = power->op == nir_op_fexp2 ? nir_src_as_alu(power->src[0].src) : NULL;
    (void)data;
    if (!product || product->op != nir_op_fmul)
        return false;
    for (unsigned k = 0; k < 2; k++) {
        nir_alu_instr *log = nir_src_as_alu(product->src[k].src);
        if (!log || log->op != nir_op_flog2 || nir_src_is_const(product->src[1 - k].src))
            continue;
        b->cursor = nir_before_instr(&product->instr);
        b->fp_math_ctrl = nir_fp_preserve_inf; /* or the maximum may be dropped */
        nir_src_rewrite(&product->src[k].src, nir_fmax_imm(b, &log->def, -0x1p100));
        return true;
    }
    return false;
}
static void optimize(nir_shader *s)
{
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_dce);
        NIR_PASS(progress, s, nir_opt_cse);
        NIR_PASS(progress, s, nir_opt_algebraic);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_opt_remove_phis);
        NIR_PASS(progress, s, nir_opt_undef);
        /* A loop with a constant bound is unrolled and every if whose sides are straight code
         * becomes selects; other loops stay branches. */
        NIR_PASS(progress, s, nir_opt_loop_unroll);
        NIR_PASS(progress, s, nir_opt_peephole_select,
                 &(nir_opt_peephole_select_options){
                     .limit = ~0u, .indirect_load_ok = true, .expensive_alu_ok = true});
        /* a flattened if's selects are as wide as its values */
        NIR_PASS(progress, s, nir_lower_alu_to_scalar, NULL, NULL);
    } while (progress);
}
/* The read of unit LO + OFFSET of TEX's units [LO, HI): an if-else tree of one read of each
 * unit. */
static nir_def *unit_tree(nir_builder *b, const nir_tex_instr *tex, nir_def *offset, unsigned lo,
                          unsigned hi)
{
    if (hi - lo == 1u) {
        unsigned count = 0;
        for (unsigned k = 0; k < tex->num_srcs; k++)
            count += tex->src[k].src_type != nir_tex_src_texture_offset &&
                     tex->src[k].src_type != nir_tex_src_sampler_offset;
        nir_tex_instr *one = nir_tex_instr_create(b->shader, count);
        one->op = tex->op;
        one->sampler_dim = tex->sampler_dim;
        one->dest_type = tex->dest_type;
        one->coord_components = tex->coord_components;
        one->texture_index = one->sampler_index = lo;
        one->is_array = tex->is_array;
        one->is_shadow = tex->is_shadow;
        one->is_new_style_shadow = tex->is_new_style_shadow;
        one->component = tex->component;
        count = 0;
        for (unsigned k = 0; k < tex->num_srcs; k++)
            if (tex->src[k].src_type != nir_tex_src_texture_offset &&
                tex->src[k].src_type != nir_tex_src_sampler_offset)
                one->src[count++] = nir_tex_src_for_ssa(tex->src[k].src_type, tex->src[k].src.ssa);
        nir_def_init(&one->instr, &one->def, tex->def.num_components, tex->def.bit_size);
        nir_builder_instr_insert(b, &one->instr);
        return &one->def;
    }
    const unsigned mid = lo + (hi - lo) / 2u;
    nir_push_if(b, nir_ult_imm(b, offset, mid - tex->sampler_index));
    nir_def *below = unit_tree(b, tex, offset, lo, mid);
    nir_push_else(b, NULL);
    nir_def *above = unit_tree(b, tex, offset, mid, hi);
    nir_pop_if(b, NULL);
    return nir_if_phi(b, below, above);
}
/* The end of the units of the sampler array that holds unit FIRST, within UNITS, which is also the
 * answer when no sampler array uniform holds it (a shader made without its uniforms). */
static unsigned array_end(const nir_shader *s, unsigned first, unsigned units)
{
    nir_foreach_variable_with_modes(var, s, nir_var_uniform)
    {
        const struct glsl_type *element = glsl_without_array(var->type);
        if (!glsl_type_is_array(var->type) ||
            (!glsl_type_is_sampler(element) && !glsl_type_is_texture(element)) ||
            var->data.binding > first)
            continue;
        const unsigned end = var->data.binding + glsl_get_aoa_size(var->type);
        if (first < end)
            return MIN2(end, units);
    }
    return units;
}
/* st/mesa passes a sampler array's run-time index as an offset from the array's first unit. A
 * constant one names the unit; another becomes a tree of reads. An offset past the array is
 * undefined in GL: its last unit. */
static bool unit_offset(nir_builder *b, nir_tex_instr *tex, unsigned units)
{
    int at = nir_tex_instr_src_index(tex, nir_tex_src_texture_offset);
    if (at < 0)
        at = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);
    if (at < 0 || tex->texture_index != tex->sampler_index || tex->sampler_index >= units)
        return false;
    const unsigned end = array_end(b->shader, tex->sampler_index, units);
    nir_def *offset = tex->src[at].src.ssa;
    if (nir_src_is_const(tex->src[at].src)) {
        const uint64_t k = nir_src_as_uint(tex->src[at].src);
        tex->texture_index = tex->sampler_index =
            (unsigned)MIN2(tex->sampler_index + k, (uint64_t)end - 1u);
        nir_steal_tex_src(tex, nir_tex_src_texture_offset);
        nir_steal_tex_src(tex, nir_tex_src_sampler_offset);
        return true;
    }
    b->cursor = nir_before_instr(&tex->instr);
    nir_def_replace(&tex->def, unit_tree(b, tex, offset, tex->sampler_index, end));
    return true;
}
/* The reads are found before any is rewritten, since a tree splits the block it is in. */
static bool unit_offsets(nir_shader *s, unsigned units)
{
    bool progress = false;
    nir_foreach_function_impl(impl, s)
    {
        nir_tex_instr *found[SGX535_VERTEX_USUAL_INSTRUCTIONS];
        unsigned count = 0;
        bool changed = false;
        nir_foreach_block(block, impl)
        {
            nir_foreach_instr(instr, block)
            {
                if (instr->type != nir_instr_type_tex)
                    continue;
                nir_tex_instr *tex = nir_instr_as_tex(instr);
                if ((nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
                     nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0) &&
                    count < ARRAY_SIZE(found))
                    found[count++] = tex;
            }
        }
        nir_builder b = nir_builder_create(impl);
        for (unsigned k = 0; k < count; k++)
            changed |= unit_offset(&b, found[k], units);
        progress |= nir_progress(changed, impl, nir_metadata_none);
    }
    return progress;
}
static unsigned type_size(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}

/* The branch AT leaves the innermost loop. */
static bool leave(struct work *w, uint32_t at)
{
    w->p->instruction[at].target = w->loop->exits;
    w->loop->exits = (uint16_t)(at + 1u);
    return true;
}
static bool jump(struct work *w, const nir_jump_instr *j)
{
    uint32_t at;
    struct sgx535_vertex_instruction br = {.opcode = SGX535_VERTEX_BR};
    if (w->loop && w->loop->capped)
        return true;
    if (!w->loop || (j->type != nir_jump_break && j->type != nir_jump_continue))
        return refuse(w, "jump");
    if (j->type == nir_jump_continue) {
        br.target = (uint16_t)w->loop->top;
        return place(w, br, NULL);
    }
    return place(w, br, &at) && leave(w, at);
}
/* The SA registers of SAMPLER's state words, appended together once (OUT: the first; sa0 in a
 * counting attempt). */
static bool texture_words(struct work *w, uint32_t sampler, uint32_t *out)
{
    const struct sgx535_vertex_nir_program *p = w->p;
    const uint32_t words = sgx_use_target[p->core].sampler_words;
    struct sgx535_vertex_source word;
    for (uint32_t k = 0; k < words; k++)
        if (!constant(w, SGX535_VERTEX_TEXTURE, sampler << 2 | k, &word))
            return false;
    *out = word.index >= words - 1u && p->constant[word.index].kind == SGX535_VERTEX_TEXTURE
               ? word.index - (words - 1u)
               : 0;
    return true;
}

/* The size of level 0, which the lowering of a rectangle read or of gradients asks for: words of the
 * draw. */
static bool texture_size(struct work *w, const nir_tex_instr *t)
{
    const int lod = nir_tex_instr_src_index(t, nir_tex_src_lod);
    if (t->num_srcs != 1u || lod < 0 || !nir_src_is_const(t->src[lod].src) ||
        nir_src_as_float(t->src[lod].src) != 0.0 || t->is_array || t->def.num_components > 3u ||
        t->texture_index >= SGX535_VERTEX_SAMPLERS)
        return refuse(w, "vertex texture query");
    for (unsigned c = 0; c < t->def.num_components; c++)
        if (!constant(w, SGX535_VERTEX_STATE,
                      SGX535_FS_CONSTANT_TEXSIZE << 16 | t->texture_index << 2 | c,
                      &w->def[t->def.index][c]))
            return false;
    w->defined[t->def.index] = true;
    return true;
}

/* A txl of a 2D, cube or 3D sampler, which nir_lower_tex made of the other reads: one SAMPLE,
 * SAMPLE_CUBE (a direction or a volume's coordinate) or SAMPLE_COMPARE (a 2D shadow read, whose
 * reference is third and which only an expanded read makes), and a CHANNEL for each component read.
 * An external sampler is a 2D one: st/mesa binds an RGB EGLImage as a PIPE_TEXTURE_2D view. */
static bool texture(struct work *w, const nir_tex_instr *t)
{
    const int coord = nir_tex_instr_src_index(t, nir_tex_src_coord),
              lod = nir_tex_instr_src_index(t, nir_tex_src_lod);
    const nir_component_mask_t read = nir_def_components_read(&t->def);
    const bool cube =
        t->sampler_dim == GLSL_SAMPLER_DIM_CUBE || t->sampler_dim == GLSL_SAMPLER_DIM_3D;
    struct sgx535_vertex_source u, v, r, l, texel;
    uint32_t first;
    switch (t->op) {
    case nir_texop_txl:
        break;
    case nir_texop_txf:
        return refuse(w, "vertex texture fetch");
    case nir_texop_txs:
        return texture_size(w, t);
    case nir_texop_query_levels:
    case nir_texop_texture_samples:
        return refuse(w, "vertex texture query");
    case nir_texop_tg4:
        return refuse(w, "vertex texture gather");
    default:
        return refuse(w, "vertex texture op");
    }
    const int ref = t->is_shadow ? nir_tex_instr_src_index(t, nir_tex_src_comparator) : -1;
    if (t->is_shadow && (cube || ref < 0))
        return refuse(w, "vertex texture shadow of a cube or a volume");
    if (t->is_array || (t->sampler_dim != GLSL_SAMPLER_DIM_2D &&
                        t->sampler_dim != GLSL_SAMPLER_DIM_EXTERNAL && !cube))
        return refuse(w, "vertex texture dimension");
    /* a deref source is refused below, since left unlowered it would read unit 0 */
    if (t->sampler_index >= SGX535_VERTEX_SAMPLERS || t->texture_index != t->sampler_index)
        return refuse(w, "vertex texture unit");
    if (t->def.bit_size != 32 || nir_alu_type_get_base_type(t->dest_type) != nir_type_float ||
        (cube && t->coord_components != 3u))
        return refuse(w, "vertex texture form");
    for (unsigned k = 0; k < t->num_srcs; k++)
        if (t->src[k].src_type != nir_tex_src_coord && t->src[k].src_type != nir_tex_src_lod &&
            (int)k != ref)
            return refuse(w, "vertex texture source");
    if (!w->defined[t->src[coord].src.ssa->index] || !w->defined[t->src[lod].src.ssa->index] ||
        (ref >= 0 && !w->defined[t->src[ref].src.ssa->index]))
        return refuse(w, "source");
    u = w->def[t->src[coord].src.ssa->index][0];
    v = w->def[t->src[coord].src.ssa->index][1];
    r = cube       ? w->def[t->src[coord].src.ssa->index][2]
        : ref >= 0 ? w->def[t->src[ref].src.ssa->index][0]
                   : none;
    l = w->def[t->src[lod].src.ssa->index][0];
    if (!texture_words(w, t->sampler_index, &first) ||
        !(cube || ref >= 0
              ? emit(w, cube ? SGX535_VERTEX_SAMPLE_CUBE : SGX535_VERTEX_SAMPLE_COMPARE, u, v, r,
                     &texel)
              : emit(w, SGX535_VERTEX_SAMPLE, u, v, l, &texel)))
        return false;
    w->p->instruction[texel.index].target = (uint16_t)first;
    if (cube || ref >= 0) /* the LOD is the fourth source */
        w->p->instruction[texel.index].source[3] = l;
    for (unsigned c = 0; c < t->def.num_components; c++) {
        if (!(read >> c & 1u)) {
            w->def[t->def.index][c] = sa(w->p->zero);
            continue;
        }
        if (!unary(w, SGX535_VERTEX_CHANNEL, texel, &w->def[t->def.index][c]))
            return false;
        w->p->instruction[w->def[t->def.index][c].index].condition = (uint8_t)c;
    }
    w->defined[t->def.index] = true;
    return true;
}

static bool read_block(struct work *w, nir_block *block)
{
    memset(w->cached, 0, sizeof(w->cached));
    w->fetched_count = 0;
    w->quad_group = UINT32_MAX;
    w->local_zero_ready = false;
    nir_foreach_instr(instr, block)
    {
        /* With branches, what every instance of a task computes alike runs on all of them, valid or
         * not. */
        w->uniform = false;
        switch (instr->type) {
        case nir_instr_type_alu: {
            nir_alu_instr *x = nir_instr_as_alu(instr);
            w->uniform = w->branching && !x->def.divergent;
            if (!alu(w, x))
                return false;
            break;
        }
        case nir_instr_type_intrinsic: {
            nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
            const nir_intrinsic_info *info = &nir_intrinsic_infos[x->intrinsic];
            w->uniform =
                w->branching && (info->has_dest ? !x->def.divergent
                                                : x->intrinsic == nir_intrinsic_store_reg &&
                                                      !x->src[0].ssa->divergent);
            if (!intrinsic(w, x))
                return false;
            break;
        }
        case nir_instr_type_jump:
            if (!jump(w, nir_instr_as_jump(instr)))
                return false;
            break;
        case nir_instr_type_tex:
            if (!texture(w, nir_instr_as_tex(instr)))
                return false;
            break;
        case nir_instr_type_load_const: {
            nir_load_const_instr *k = nir_instr_as_load_const(instr);
            if (k->def.bit_size != 32 && k->def.bit_size != 1)
                return refuse(w, "constant size");
            for (unsigned c = 0; c < k->def.num_components; c++)
                if (!constant(w, SGX535_VERTEX_LITERAL,
                              k->def.bit_size == 1 ? (k->value[c].b ? 0x3f800000u : 0)
                                                   : k->value[c].u32,
                              &w->def[k->def.index][c]))
                    return false;
            w->defined[k->def.index] = true;
            break;
        }
        case nir_instr_type_undef: {
            nir_undef_instr *u = nir_instr_as_undef(instr);
            for (unsigned c = 0; c < u->def.num_components; c++)
                w->def[u->def.index][c] = sa(w->p->zero);
            w->defined[u->def.index] = true;
            break;
        }
        default:
            return refuse(w, "instruction type");
        }
    }
    return true;
}
static bool read_list(struct work *w, struct exec_list *list);
/* A TEST and a branch, whose uniform flag keeps the condition's divergence for the task mode. */
static bool test_branch(struct work *w, struct sgx535_vertex_source left,
                        struct sgx535_vertex_source right, uint8_t condition, uint8_t predicate,
                        uint32_t *at)
{
    return place(w,
                 (struct sgx535_vertex_instruction){
                     .opcode = SGX535_VERTEX_TEST, .source = {left, right}, .condition = condition},
                 NULL) &&
           place(w,
                 (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                                    .condition = predicate},
                 at);
}

static bool read_if(struct work *w, nir_if *nif)
{
    const nir_def *c = nif->condition.ssa;
    uint32_t skip, past = 0;
    if (w->loop && w->loop->cap == nif)
        return true;
    bool otherwise = !nir_cf_list_is_empty_block(&nif->else_list);
    w->uniform = !c->divergent;
    struct sgx535_vertex_source left = w->def[c->index][0], right = sa(w->p->zero);
    uint8_t condition = SGX535_VERTEX_EQ, predicate = SGX535_VERTEX_IF_P0;
    bool thread = false;
    const nir_alu_instr *compare = nir_src_as_alu(nif->condition);
    if (direct_if_compare(w, compare)) {
        if (!source(w, compare, 0, 0, &left) || !source(w, compare, 1, 0, &right) || left.negate ||
            left.absolute || right.negate || right.absolute)
            return refuse(w, "integer control operand");
        if (w->loop && !otherwise && exec_list_is_singular(&nif->then_list)) {
            nir_block *then_block = nir_if_first_then_block(nif);
            nir_instr *last = nir_block_last_instr(then_block);
            thread = exec_list_is_singular(&then_block->instr_list) &&
                     last->type == nir_instr_type_jump &&
                     nir_instr_as_jump(last)->type == nir_jump_break;
        }
        condition = compare->op == nir_op_flt ? SGX535_VERTEX_LT : SGX535_VERTEX_GE;
        predicate = thread ? SGX535_VERTEX_IF_P0 : SGX535_VERTEX_UNLESS_P0;
    }
    w->uniform = !c->divergent;
    if (!test_branch(w, left, right, condition, predicate, &skip))
        return false;
    if (thread)
        return leave(w, skip);
    w->depth++;
    if (!read_list(w, &nif->then_list) ||
        (otherwise &&
         !place(w, (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR}, &past)))
        return false;
    land(w, skip);
    if (otherwise) {
        if (!read_list(w, &nif->else_list))
            return false;
        land(w, past);
    }
    w->depth--;
    return true;
}
/* The cap's way out of LOOP, a break behind the phis of its top: a phi behind the loop gets the
 * value of its first exit as the top finds it, or zero when no round hands that value on. The
 * condition only stands for the cap's test (read_loop). */
static void cap_break(nir_function_impl *impl, nir_loop *loop)
{
    nir_block *top = nir_loop_first_block(loop),
              *exit = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));
    nir_builder b = nir_builder_at(nir_after_phis(top));
    nir_if *cap = nir_push_if(&b, nir_undef(&b, 1, 1));
    nir_foreach_phi(phi, exit)
    {
        nir_def *v = NULL;
        nir_foreach_block_in_cf_node(block, &loop->cf_node) nir_foreach_phi_src(src, phi)
        {
            if (!v && src->pred == block)
                v = at_loop_top(src->src.ssa, loop);
        }
        if (!v)
            v = nir_imm_zero(&b, phi->def.num_components, phi->def.bit_size);
        nir_phi_src *src = nir_phi_instr_add_src(phi, nir_if_first_then_block(cap), v);
        list_addtail(&src->src.use_link, &v->uses); /* the phi is in the shader already */
    }
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, cap);
    nir_progress(true, impl, nir_metadata_none);
}
/* Code behind a loop reads what every round computes alike from ahead of the loop, and all else
 * from phis of one component each, as the phis of the loop's top are. Then inner loops first, whose
 * phis are values of the outer ones. */
static void cap_breaks(nir_shader *s, nir_function_impl *impl)
{
    if (exec_list_is_singular(&impl->body))
        return;
    NIR_PASS(_, s, nir_opt_licm, NULL);
    NIR_PASS(_, s, nir_convert_to_lcssa, false, false);
    NIR_PASS(_, s, nir_lower_phis_to_scalar, NULL, NULL);
    NIR_PASS(_, s, nir_opt_copy_prop);
    NIR_PASS(_, s, nir_opt_constant_folding);
    NIR_PASS(_, s, nir_opt_cse);
    NIR_PASS(_, s, nir_opt_dce);
    nir_foreach_block_reverse_safe(block, impl)
    {
        nir_cf_node *parent = block->cf_node.parent;
        if (parent->type != nir_cf_node_loop ||
            nir_loop_first_block(nir_cf_node_as_loop(parent)) != block)
            continue;
        cap_break(impl, nir_cf_node_as_loop(parent));
    }
}
/* Each round adds one to the program's round count, all instances alike, and the top past the
 * draw's cap leaves (SGX535_VERTEX_LOOP_CAP) by the block of cap_break(), which stands behind the
 * loop's code. The block is gone from NIR afterwards, whose loops' rounds are then looked for. */
static bool read_loop(struct work *w, nir_loop *loop)
{
    struct loop l = {.cap =
                         nir_cf_node_as_if(nir_cf_node_next(&nir_loop_first_block(loop)->cf_node)),
                     .outer = w->loop};
    const struct sgx535_vertex_source rounds = register_source(w->rounds);
    struct sgx535_vertex_source cap;
    uint32_t exit;
    bool ok;
    if (nir_loop_has_continue_construct(loop))
        return refuse(w, "loop continue construct");
    w->uniform = true;
    if (!constant(w, SGX535_VERTEX_LOOP_CAP, 0, &cap))
        return false;
    l.top = w->p->count;
    if (!place(w,
               (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                                  .source = {rounds, sa(w->p->one), sa(w->p->one)},
                                                  .reg = (uint8_t)(rounds.index + 1u)},
               NULL) ||
        !test_branch(w, rounds, cap, SGX535_VERTEX_GT, SGX535_VERTEX_IF_P0, &exit))
        return false;
    w->loop = &l;
    w->depth++;
    ok = read_list(w, &loop->body);
    w->uniform = true;
    ok = ok && place(w,
                     (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_BR,
                                                        .target = (uint16_t)l.top},
                     NULL);
    if (!l.outer)
        w->loop_instructions += w->p->count - l.top;
    w->depth--;
    if (ok)
        land(w, exit);
    l.capped = true;
    ok = ok && read_block(w, nir_if_first_then_block(l.cap));
    w->loop = l.outer;
    if (!ok)
        return false;
    nir_cf_node_remove(&l.cap->cf_node);
    while (l.exits) {
        const uint32_t at = l.exits - 1u;
        l.exits = w->p->instruction[at].target;
        land(w, at);
    }
    return true;
}
static bool read_list(struct work *w, struct exec_list *list)
{
    foreach_list_typed(nir_cf_node, node, node, list)
    {
        bool ok = node->type == nir_cf_node_block  ? read_block(w, nir_cf_node_as_block(node))
                  : node->type == nir_cf_node_if   ? read_if(w, nir_cf_node_as_if(node))
                  : node->type == nir_cf_node_loop ? read_loop(w, nir_cf_node_as_loop(node))
                                                   : refuse(w, "control flow");
        if (!ok)
            return false;
    }
    return true;
}

static bool read_vertex(struct work *w, nir_function_impl *impl)
{
    struct sgx535_vertex_nir_program *out = w->p;
    bool ok;
    w->position_written = 0;
    nir_index_ssa_defs(impl);
    w->def = calloc(impl->ssa_alloc + 1u, sizeof(*w->def));
    w->defined = calloc(impl->ssa_alloc + 1u, sizeof(*w->defined));
    w->reg = calloc(impl->ssa_alloc + 1u, sizeof(*w->reg));
    if (!out->constant_count) {
        out->constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_RESERVED, 0};
        out->constant_count = 1;
    }
    {
        struct sgx535_vertex_source scratch;
        ok = w->def && w->defined && w->reg && constant(w, SGX535_VERTEX_LITERAL, 0, &scratch) &&
             constant(w, SGX535_VERTEX_LITERAL, 0x3f800000u, &scratch) &&
             constant(w, SGX535_VERTEX_LITERAL, 0x3c010204u, &scratch) && /* 1 / 127 */
             constant(w, SGX535_VERTEX_LITERAL, 0x38000100u, &scratch);   /* 1 / 32767 */
    }
    out->zero = 1;
    out->one = 2;
    out->snorm8 = 3;
    out->snorm16 = 4;
    if (ok && w->reused && !reuse_registers(w, impl))
        ok = refuse(w, "registers");
    /* One register counts every loop's rounds, so a wrong condition cannot spin the USE past the 2
     * s job timeout and nested loops share the bound instead of multiplying it. */
    nir_foreach_block(block, impl)
    {
        if (!ok || block->cf_node.parent->type != nir_cf_node_loop)
            continue;
        if (w->registers >= w->register_limit) {
            ok = refuse(w, "registers");
            break;
        }
        w->rounds = w->registers++;
        w->uniform = true;
        ok = write_register(w, w->rounds, sa(w->p->zero));
        break;
    }
    ok = ok && read_list(w, &impl->body);
    nir_progress(true, impl, nir_metadata_none);
    if (ok)
        sgx535_nir_loop_trips(impl, limit_dword, w, &out->trips);
    /* the loop cap's cost per round: every cycle passes a loop's count, so between two counts an
     * instance runs each instruction inside loops at most once */
    for (uint32_t k = 0; ok && k < out->constant_count; k++)
        if (out->constant[k].kind == SGX535_VERTEX_LOOP_CAP)
            out->constant[k].value = w->loop_instructions;
    free(w->def);
    free(w->defined);
    free(w->reg);
    if (ok && w->position_written != 15u)
        ok = refuse(w, "position not written");
    out->has_position = w->position_written == 15u;
    return ok;
}

static bool run_passes(nir_shader *s, bool (*const *passes)(nir_shader *), unsigned n)
{
    bool progress = false;
    while (n--)
        NIR_PASS(progress, s, (*passes++));
    return progress;
}

/* Optimizes the if-else trees as st/mesa's own loop (gl_nir_opts) does: merged ifs and partial
 * selects. */
static void tree_optimize(nir_shader *s)
{
    static bool (*const vars[])(nir_shader *) = {nir_opt_find_array_copies,
                                                 nir_opt_copy_prop_vars,
                                                 nir_opt_dead_write_vars,
                                                 nir_opt_copy_prop,
                                                 nir_opt_remove_phis,
                                                 nir_opt_dce,
                                                 nir_opt_loop};
    static bool (*const values[])(nir_shader *) = {nir_opt_algebraic, nir_opt_constant_folding,
                                                   nir_opt_undef};
    const nir_opt_peephole_select_options small = {.limit = 8,
                                                   .indirect_load_ok = true,
                                                   .expensive_alu_ok = true},
                                          empty = {.discard_ok = true};
    bool progress;
    do {
        NIR_PASS(_, s, nir_lower_vars_to_ssa);
        progress = nir_remove_dead_variables(s, nir_var_function_temp, NULL);
        progress |= run_passes(s, vars, ARRAY_SIZE(vars));
        NIR_PASS(progress, s, nir_opt_if, 0);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_opt_cse);
        NIR_PASS(progress, s, nir_opt_peephole_select, &small);
        progress |= run_passes(s, values, ARRAY_SIZE(values));
        NIR_PASS(progress, s, nir_opt_peephole_select, &empty);
        NIR_PASS(progress, s, nir_opt_loop_unroll);
    } while (progress);
}

_Static_assert(SELECT_ELEMENTS <= SGX535_VERTEX_USUAL_INSTRUCTIONS / 2u,
               "an indexed uniform's selects take at most half the program's instructions");

/* The source X reads a 32-bit literal by whose place may be memory: any but 0.0 and 1.0, which SA
 * always holds. */
static bool memory_literal(const nir_alu_src *x, uint32_t *bits)
{
    if (!nir_src_is_const(x->src) || nir_src_bit_size(x->src) != 32)
        return false;
    *bits = nir_src_as_const_value(x->src)[0].u32;
    return *bits && *bits != 0x3f800000u;
}
/* The literals the last program may read from memory: up to COUNT, each once, in the order of their
 * first reads. */
struct literals {
    uint32_t bits[SGX535_VERTEX_MAX_MEMORY_WORDS], count;
};
static uint32_t literal_index(struct literals *l, uint32_t bits)
{
    uint32_t k = 0;
    while (k < l->count && l->bits[k] != bits)
        k++;
    return k;
}
/* The spilled of the literals L, a bit each in SPILL from FIRST, become memory words, each read by
 * a load before its instruction. */
static void literals_to_memory(struct work *w, nir_function_impl *impl, struct literals *l,
                               const BITSET_WORD *spill, uint32_t first)
{
    struct sgx535_vertex_nir_program *p = w->p;
    nir_builder b = nir_builder_create(impl);
    uint32_t *at = calloc(l->count + 1u, sizeof(*at));
    for (uint32_t k = 0; at && k < l->count; k++)
        if (BITSET_TEST(spill, first + k) && p->memory_words < SGX535_VERTEX_MAX_MEMORY_WORDS) {
            at[k] = MEMORY_BASE + p->memory_words;
            p->memory[p->memory_words++] = l->bits[k];
        }
    nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block)
    {
        if (!at || instr->type != nir_instr_type_alu)
            continue;
        nir_alu_instr *x = nir_instr_as_alu(instr);
        for (unsigned i = 0; i < nir_op_infos[x->op].num_inputs; i++) {
            uint32_t bits, k;
            if (!memory_literal(&x->src[i], &bits) || (k = literal_index(l, bits)) == l->count ||
                !at[k])
                continue;
            b.cursor = nir_before_instr(instr);
            nir_src_rewrite(&x->src[i].src,
                            nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = (int)at[k],
                                             .dest_type = nir_type_float32));
        }
    }
    free(at);
    nir_progress(true, impl, nir_metadata_control_flow);
}

/* The BUDGET ranking first stay SA registers (sgx535_spill_plan), the others are read from the
 * draw's copy. The candidates are the CB0 dwords read as floats and in the last program also those
 * read as integers and the literals that only ALU instructions read. A condition's rank first: a
 * loop's rounds are known by them (nir_loop_trips.h). */
static bool plan_spill(struct work *w, nir_shader *s)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    struct literals *literal = calloc(1, sizeof(*literal));
    BITSET_WORD *reach, *condition = NULL;
    uint32_t top = 0, *reads = NULL;
    bool ok = false;
    if (w->last) {
        NIR_PASS(_, s, nir_lower_load_const_to_scalar);
        NIR_PASS(_, s, nir_opt_copy_prop);
        NIR_PASS(_, s, nir_opt_dce);
        nir_index_ssa_defs(impl);
    }
    reach = sgx535_nir_condition_reach(impl);
    for (unsigned pass = 0; literal && reach && pass < 2u; pass++) {
        nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        {
            uint32_t word, k;
            if (w->last && instr->type == nir_instr_type_alu) {
                const nir_alu_instr *x = nir_instr_as_alu(instr);
                for (unsigned i = 0; i < nir_op_infos[x->op].num_inputs; i++) {
                    if (!memory_literal(&x->src[i], &word))
                        continue;
                    k = literal_index(literal, word);
                    if (pass && k < literal->count)
                        reads[top + k]++;
                    else if (!pass && k == literal->count && k < ARRAY_SIZE(literal->bits))
                        literal->bits[literal->count++] = word;
                }
                continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
            if (x->intrinsic != nir_intrinsic_load_uniform || !uniform_word(x, &word) ||
                word >= MEMORY_BASE)
                continue;
            for (uint32_t c = 0; c < x->def.num_components; c++) {
                if (!pass) {
                    top = MAX2(top, word + c + 1u);
                    continue;
                }
                reads[word + c] += w->last || !integer_load(x);
                if (BITSET_TEST(reach, x->def.index))
                    BITSET_SET(condition, word + c);
            }
        }
        if (!pass) {
            reads = calloc(top + literal->count + 1u, sizeof(*reads));
            condition = BITSET_CALLOC(top + literal->count + 1u);
            w->spill = BITSET_CALLOC(top + literal->count + 1u);
            if (!reads || !condition || !w->spill)
                goto done;
        }
    }
    if (!w->spill)
        goto done;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_load_const)
            continue;
        const nir_load_const_instr *x = nir_instr_as_load_const(instr);
        const uint32_t k =
            x->def.bit_size == 32 ? literal_index(literal, x->value[0].u32) : literal->count;
        if (k == literal->count)
            continue;
        if (BITSET_TEST(reach, x->def.index))
            BITSET_SET(condition, top + k);
        nir_foreach_use(use, &x->def) if (nir_src_use_instr(use)->type != nir_instr_type_alu)
            reads[top + k] = 0;
    }
    w->candidates = 0;
    for (uint32_t k = 0; k < top + literal->count; k++)
        w->candidates += reads[k] != 0;
    ok = sgx535_spill_plan(reads, condition, top + literal->count, w->budget, w->spill);
    w->spill_bits = top;
    if (ok && w->last) {
        literals_to_memory(w, impl, literal, w->spill, top);
        NIR_PASS(_, s, nir_opt_dce);
        nir_index_ssa_defs(impl);
    }
done:
    free(literal);
    free(reach);
    free(reads);
    free(condition);
    return ok;
}

/* Whether a load reads memory: a LOAD4 or a scratch load, both skipped for invalid instances. */
static bool memory_load(const struct work *w, const nir_intrinsic_instr *x)
{
    uint32_t word;
    if (x->intrinsic == nir_intrinsic_load_scratch)
        return true;
    if (x->intrinsic != nir_intrinsic_load_uniform && x->intrinsic != nir_intrinsic_load_ubo)
        return false;
    if (!uniform_word(x, &word) || word >= MEMORY_BASE)
        return true;
    for (uint32_t c = 0; c < x->def.num_components; c++)
        if (spilled(w, word + c))
            return true;
    return false;
}
/* Whether an if's condition reads memory: its fetch skips invalid instances, whose values a
 * task-uniform branch may take. The last program then branches for each instance (each_instance),
 * every other is refused. */
static const char memory_condition_refusal[] = "memory word in a branch condition";
static bool memory_seed(const void *w, const nir_intrinsic_instr *x)
{
    return memory_load(w, x);
}
static bool memory_condition(const struct work *w, nir_function_impl *impl)
{
    return sgx535_nir_condition_reads(impl, memory_seed, w);
}
/* The same for a texel. SAMPLE and its CHANNELs keep .skipinv, but NIR calls a read with uniform
 * coordinates and LOD uniform, so a task-uniform branch could decide from a register that an
 * invalid instance never wrote. Every read but txl is refused where it is read. */
static const char texel_condition_refusal[] = "a texel in a branch condition";
static bool texel_seed(const void *unused, const nir_tex_instr *t)
{
    (void)unused;
    return t->op == nir_texop_txl;
}
static bool texel_condition(nir_function_impl *impl)
{
    return sgx535_nir_condition_reads_from(impl, NULL, texel_seed, NULL);
}
/* Every value and branch as if it differed between the instances, whatever NIR's divergence
 * analysis says: the program then runs in per-instance mode, where none decides for another. */
static void each_instance(struct work *w, nir_function_impl *impl)
{
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        nir_def *def = nir_instr_def(instr);
        if (def)
            def->divergent = true;
    }
    w->divergent_loop = true;
}

/* the inputs each definition is computed from, by SSA index */
struct input_reads {
    uint32_t *read, mask;
};
static bool input_source(nir_src *src, void *data)
{
    struct input_reads *r = data;
    r->mask |= r->read[src->ssa->index];
    return true;
}

/* P's colour_inputs and other_inputs, walked through each instruction's sources until nothing
 * changes. A scratch read takes what every scratch store wrote, a branch condition's inputs reach
 * every output, and an intrinsic other than an input, uniform or scratch read counts as every
 * input. */
static void output_inputs(nir_function_impl *impl, struct sgx535_vertex_nir_program *p)
{
    struct input_reads r = {calloc(impl->ssa_alloc, sizeof(uint32_t)), 0};
    uint32_t scratch = 0, condition = 0, colour = 0, other = 0;
    if (!r.read) {
        p->colour_inputs = p->other_inputs = UINT32_MAX;
        return;
    }
    for (bool progress = true; progress;) {
        progress = false;
        nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        {
            nir_def *def = nir_instr_def(instr);
            r.mask = 0;
            nir_foreach_src(instr, input_source, &r);
            if (instr->type == nir_instr_type_intrinsic) {
                const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
                if (x->intrinsic == nir_intrinsic_load_input)
                    r.mask |= nir_intrinsic_base(x) < 32 ? 1u << nir_intrinsic_base(x) : UINT32_MAX;
                else if (x->intrinsic == nir_intrinsic_load_scratch)
                    r.mask |= scratch;
                else if (x->intrinsic == nir_intrinsic_store_scratch) {
                    progress |= (scratch | r.mask) != scratch;
                    scratch |= r.mask;
                } else if (def && x->intrinsic != nir_intrinsic_load_ubo &&
                           x->intrinsic != nir_intrinsic_load_uniform)
                    r.mask = UINT32_MAX;
                if (x->intrinsic == nir_intrinsic_store_output) {
                    const unsigned location = nir_intrinsic_io_semantics(x).location;
                    *(vertex_color(location) ? &colour : &other) |= r.mask;
                }
            }
            if (def && (r.read[def->index] | r.mask) != r.read[def->index]) {
                r.read[def->index] |= r.mask;
                progress = true;
            }
        }
    }
    nir_foreach_block(block, impl)
    {
        const nir_if *nif = nir_block_get_following_if(block);
        if (nif)
            condition |= r.read[nif->condition.ssa->index];
    }
    free(r.read);
    p->colour_inputs = colour | condition;
    p->other_inputs = other | condition;
}

/* How an attempt reads its indexed arrays. An integer uniform is always selects. */
enum array_reads {
    ARRAYS_FETCHED,    /* uniforms and constant tables from the draw's copy */
    ARRAYS_CONDITIONS, /* the uniforms a branch condition is computed from as selects */
    ARRAYS_TABLES,     /* the constant tables too */
    ARRAYS_SELECTS,    /* every array */
};
/* STRIDES: selects take a loop's stride. LOCAL: the arrays in the scratch area.
 * LAST: every other program was refused, so this one may fill a page. */
struct attempt {
    uint8_t core;
    enum array_reads arrays;
    bool strides, last;
    enum sgx535_vertex_scratch local;
};
/* An attempt's SA table: BUDGET in (work.budget); out, EXCESS constants it lacked room for, WORDS
 * of the spill's candidates it asked SA for (CB0 dwords, in the last program also literals), and
 * whether it asked for the copy's mask, which a fetch needs. */
struct sa_account {
    uint32_t budget, excess, words;
    bool mask;
};
static enum sgx535_vertex_status vertex_ir(const struct nir_shader *source,
                                           struct sgx535_vertex_nir_program *out,
                                           bool generic_registers, struct attempt attempt,
                                           struct sa_account *account)
{
    struct work w = {.p = out,
                     .reused = generic_registers,
                     .register_limit = generic_registers ? SGX535_VERTEX_REGISTERS : 16u,
                     .instruction_limit = attempt.last ? SGX535_VERTEX_MAX_INSTRUCTIONS
                                                       : SGX535_VERTEX_USUAL_INSTRUCTIONS,
                     .budget = account->budget,
                     .last = attempt.last};
    nir_function_impl *impl;
    nir_shader *s;
    bool ok;
    if (!source || !out || source->info.stage != MESA_SHADER_VERTEX)
        return SGX535_VERTEX_INVALID;
    memset(out, 0, offsetof(struct sgx535_vertex_nir_program, instruction));
    out->core = attempt.core;
    /* The MTE maps every position through the viewport, so a window-space one
     * (TGSI_PROPERTY_VS_WINDOW_SPACE_POSITION) goes to the draw module. */
    if (source->info.vs.window_space_position) {
        out->refusal = "window-space position";
        return SGX535_VERTEX_UNSUPPORTED;
    }
    s = nir_shader_clone(NULL, source);
    if (!s)
        return SGX535_VERTEX_INVALID;
    s->options = &adapter_options;
    /* The outputs are written once, at the end, so that no output store is inside a branch. */
    NIR_PASS(_, s, nir_lower_returns);
    NIR_PASS(_, s, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(s),
             nir_var_shader_out);
    NIR_PASS(_, s, nir_lower_global_vars_to_local);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    if (attempt.arrays < ARRAYS_TABLES)
        NIR_PASS(_, s, arrays_to_memory, out->memory, &out->memory_words,
                 SGX535_VERTEX_MAX_MEMORY_WORDS, 1, NULL, attempt.last);
    bool trees = false;
    /* The copy holds raw bits, so indexed uniforms read as integers become selects, but in the last
     * program, which converts them. */
    if (!attempt.last)
        NIR_PASS(trees, s, uniform_selects,
                 attempt.arrays == ARRAYS_SELECTS ? READS_ALL : READS_INTEGER, attempt.strides,
                 &out->unused_strides);
    /* A program with scratch is only for arrays that can go there, so no array to move is a
     * refusal. */
    if (attempt.local) {
        unsigned words = 0;
        NIR_PASS(_, s, arrays_to_local, &words, attempt.local == SGX535_VERTEX_SCRATCH_ALL);
        if (!words || !sgx535_use_local_stride_in_range(4u * words)) {
            out->refusal = words ? "scratch stride" : "no array for scratch";
            ralloc_free(s);
            return SGX535_VERTEX_UNSUPPORTED;
        }
        w.local_stride = 4u * words;
        w.local_mask = util_next_power_of_two(words) - 1u;
    }
    NIR_PASS(trees, s, nir_lower_indirect_derefs_to_if_else_trees, nir_var_function_temp,
             UINT32_MAX);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    if (trees)
        tree_optimize(s);
    NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out, type_size,
             (nir_lower_io_options)0);
    NIR_PASS(_, s, nir_shader_alu_pass, sgx535_nir_lower_sincos, nir_metadata_control_flow, NULL);
    /* The vertex stage has no derivatives: a read without a LOD is LOD 0. A projective, 1D or
     * rectangle read becomes a 2D one, and one with gradients a read at their LOD. */
    const nir_lower_tex_options tex = {.lower_txp = ~0u,
                                       .lower_rect = true,
                                       .lower_1d = true,
                                       .lower_txd = true,
                                       .lower_invalid_implicit_lod = true};
    uint32_t rectangles = sgx535_nir_rectangles(s);
    NIR_PASS(_, s, nir_shader_tex_pass, sgx535_nir_gradient_level, nir_metadata_control_flow,
             &rectangles);
    NIR_PASS(_, s, nir_lower_tex, &tex);
    NIR_PASS(_, s, nir_lower_flrp, 32, false);
    NIR_PASS(_, s, nir_lower_alu_to_scalar, NULL, NULL);
    optimize(s);
    if (s->info.use_legacy_math_rules) /* an ARB program */
        NIR_PASS(_, s, nir_shader_alu_pass, zero_power, nir_metadata_control_flow, NULL);
    /* A sampler array still indexed at run time after unrolling; before its integers become
     * floats. */
    {
        const unsigned units = MIN2(s->info.num_textures, SGX535_VERTEX_SAMPLERS);
        bool reads = false;
        NIR_PASS(reads, s, unit_offsets, units);
        if (reads) {
            NIR_PASS(_, s, nir_lower_alu_to_scalar, NULL, NULL);
            optimize(s);
        }
    }
    /* The conditions left are the program's branches: an if made of selects reads any word. */
    if (attempt.arrays == ARRAYS_CONDITIONS || attempt.arrays == ARRAYS_TABLES) {
        bool chosen = false;
        NIR_PASS(chosen, s, uniform_selects, READS_CONDITION, attempt.strides, NULL);
        if (chosen)
            optimize(s);
    }
    /* After unrolling: loop analysis reads integer counters. */
    if (!integers_as_floats(&w, s)) {
        ralloc_free(s);
        return SGX535_VERTEX_UNSUPPORTED;
    }
    optimize(s);
    impl = nir_shader_get_entrypoint(s);
    cap_breaks(s, impl);
    nir_index_ssa_defs(impl);
    output_inputs(impl, out);
    if (w.budget != UINT32_MAX && !plan_spill(&w, s)) {
        free(w.spill);
        out->refusal = "memory";
        ralloc_free(s);
        return SGX535_VERTEX_UNSUPPORTED;
    }
    const char *condition = memory_condition(&w, impl) ? memory_condition_refusal
                            : texel_condition(impl)    ? texel_condition_refusal
                                                       : NULL;
    if (condition && !attempt.last) {
        free(w.spill);
        out->refusal = condition;
        ralloc_free(s);
        return SGX535_VERTEX_UNSUPPORTED;
    }
    /* Divergence is analysed without branches too: the outputs' invariant masks read it. */
    w.branching = !exec_list_is_singular(&impl->body);
    nir_divergence_analysis(s);
    w.divergent_loop = divergent_loop(impl);
    if (condition)
        each_instance(&w, impl);
    NIR_PASS(_, s, nir_shader_alu_pass, mark_own_compare, nir_metadata_all, NULL);
    if (w.branching)
        NIR_PASS(_, s, nir_convert_from_ssa, true, true);
    ok = read_vertex(&w, impl);
    if (ok && w.excess)
        ok = refuse(&w, constant_refusal);
    if (ok && !sgx535_vertex_nir_attributes_fit(out))
        ok = refuse(&w, "attributes on this GPU");
    ralloc_free(s);
    free(w.spill);
    account->excess = w.excess;
    account->words = MIN2(w.candidates, w.budget);
    account->mask = false;
    for (uint32_t k = 0; k < out->constant_count; k++)
        account->mask |= out->constant[k].kind == SGX535_VERTEX_CB0_MASK;
    for (uint32_t k = 0; k < w.excess; k++)
        account->mask |= w.over[k].kind == SGX535_VERTEX_CB0_MASK;
    return ok ? SGX535_VERTEX_OK : SGX535_VERTEX_UNSUPPORTED;
}

static bool constants_refused(enum sgx535_vertex_status status,
                              const struct sgx535_vertex_nir_program *out)
{
    return status == SGX535_VERTEX_UNSUPPORTED && out->refusal &&
           !strcmp(out->refusal, constant_refusal);
}
/* When SA lacks room for the constants, further attempts read CB0 float dwords, in the last program
 * also integer dwords and literals, from the draw's copy: one counts the constants past the table,
 * then one keeps the candidates that fit. The count includes the mask a spill adds; a repeat
 * settles any difference. */
static enum sgx535_vertex_status vertex_spill(const struct nir_shader *source,
                                              struct sgx535_vertex_nir_program *out,
                                              bool generic_registers, struct attempt attempt)
{
    struct sa_account account = {.budget = UINT32_MAX};
    enum sgx535_vertex_status status = vertex_ir(source, out, generic_registers, attempt, &account);
    if (!constants_refused(status, out))
        return status;
    account.budget = COUNTING;
    for (unsigned k = 0; k < 4u; k++) {
        status = vertex_ir(source, out, generic_registers, attempt, &account);
        const uint32_t lacking =
            account.excess + (account.budget == COUNTING && !account.mask ? 1u : 0u);
        if (!constants_refused(status, out) || !account.excess || account.words < lacking)
            break;
        account.budget = MIN2(account.words - lacking, SGX535_VERTEX_CONSTANTS);
    }
    return status;
}

/* The attempt again when its STATUS is too many registers: allocated by liveness within the same
 * temporaries. */
static enum sgx535_vertex_status retry_registers(enum sgx535_vertex_status status,
                                                 const struct nir_shader *source,
                                                 struct sgx535_vertex_nir_program *out,
                                                 struct attempt attempt)
{
    if (status != SGX535_VERTEX_UNSUPPORTED || !out->refusal || strcmp(out->refusal, "registers"))
        return status;
    return vertex_spill(source, out, true, attempt);
}

static enum sgx535_vertex_status vertex_attempts(uint8_t core, const struct nir_shader *source,
                                                 struct sgx535_vertex_nir_program *out,
                                                 enum sgx535_vertex_scratch local)
{
    struct attempt attempt = {core, ARRAYS_FETCHED, false, false, local};
    enum sgx535_vertex_status status = vertex_spill(source, out, false, attempt);
    /* a branch reads a memory word: the arrays become selects */
    const bool all_selects =
        status == SGX535_VERTEX_UNSUPPORTED && out->refusal == memory_condition_refusal;
    if (all_selects) {
        attempt.arrays = ARRAYS_SELECTS;
        status = vertex_spill(source, out, false, attempt);
    }
    status = retry_registers(status, source, out, attempt);
    if (status != SGX535_VERTEX_INVALID)
        out->all_selects = all_selects;
    return status;
}

static bool scratch_adds(const struct glsl_type *type, enum sgx535_vertex_scratch scratch)
{
    return scratch == SGX535_VERTEX_SCRATCH_F32 ? indexable_f32(type)
                                                : indexable(type) && !indexable_f32(type);
}
/* Whether SCRATCH is for more than what the kind before it takes; arrays_to_local looks further. */
static bool has_array(const struct nir_shader *source, enum sgx535_vertex_scratch scratch)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(source);
    nir_foreach_function_temp_variable(var, impl) if (scratch_adds(var->type, scratch)) return true;
    nir_foreach_variable_with_modes(
        var, (nir_shader *)source,
        nir_var_shader_temp) if (scratch_adds(var->type, scratch)) return true;
    return false;
}
enum sgx535_vertex_status sgx535_nir_vertex_ir_scratch(uint8_t core,
                                                       const struct nir_shader *source,
                                                       enum sgx535_vertex_scratch arrays,
                                                       struct sgx535_vertex_nir_program *out)
{
    if (source && out && source->info.stage == MESA_SHADER_VERTEX && !has_array(source, arrays)) {
        memset(out, 0, offsetof(struct sgx535_vertex_nir_program, instruction));
        out->core = core;
        out->refusal = "no array for scratch";
        return SGX535_VERTEX_UNSUPPORTED;
    }
    return vertex_attempts(core, source, out, arrays);
}

enum sgx535_vertex_status sgx535_nir_vertex_ir(uint8_t core, const struct nir_shader *source,
                                               struct sgx535_vertex_nir_program *out)
{
    enum sgx535_vertex_status status =
        vertex_attempts(core, source, out, SGX535_VERTEX_SCRATCH_NONE);
    struct sgx535_vertex_nir_program *scratch;
    if (status != SGX535_VERTEX_UNSUPPORTED)
        return status;
    /* The trees were refused: the F32 arrays a non-constant index reaches in the instance's
     * scratch area. The trees' refusal stays unless this one is kept. */
    scratch = malloc(sizeof(*scratch));
    if (scratch && sgx535_nir_vertex_ir_scratch(core, source, SGX535_VERTEX_SCRATCH_F32, scratch) ==
                       SGX535_VERTEX_OK) {
        memcpy(out, scratch, sgx535_vertex_nir_bytes(scratch));
        status = SGX535_VERTEX_OK;
    }
    free(scratch);
    return status;
}

/* Whether P links by a step up to LAST with every output it writes, up to the coordinates a link
 * takes, for the elements that cost most: signed halves, unpacked and clamped. A
 * texture read is the unit's own. */
static bool links_all(const struct sgx535_vertex_nir_program *p, enum sgx535_vertex_step last)
{
    static const struct sgx535_vertex_sampler unit[SGX535_VERTEX_SAMPLERS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    uint32_t n = 0;
    struct sgx535_vertex_code *code = malloc(sizeof(*code));
    memset(components, 4u | SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED,
           sizeof(components));
    for (uint32_t o = 0; o < p->output_count && n < SGX535_VERTEX_TCS; o++)
        tc[n++] = (struct sgx535_vertex_tc){
            .location = p->output[o].location,
            .components = p->output[o].location == SGX535_VERTEX_POINT_SIZE ? 1u : 4u};
    bool fits = false;
    for (unsigned step = 0; code && !fits && step <= last; step++)
        fits =
            sgx535_vertex_nir_link_step(p, components, tc, n, 0, unit,
                                        (enum sgx535_vertex_step)step, code) != SGX535_VERTEX_RANGE;
    free(code);
    return fits;
}

enum sgx535_vertex_status
sgx535_nir_vertex_ir_shorter(const struct nir_shader *source,
                             const struct sgx535_vertex_nir_program *first, bool scratch,
                             enum sgx535_vertex_step step, struct sgx535_vertex_nir_program *out)
{
    struct attempt attempt = {first->core, first->all_selects ? ARRAYS_CONDITIONS : ARRAYS_FETCHED,
                              true, false,
                              scratch ? SGX535_VERTEX_SCRATCH_F32 : SGX535_VERTEX_SCRATCH_NONE};
    enum sgx535_vertex_status status;
    if (!first->all_selects && !first->unused_strides)
        return SGX535_VERTEX_UNSUPPORTED;
    status = retry_registers(vertex_spill(source, out, false, attempt), source, out, attempt);
    /* A condition may read a constant table, and one that is fetched may not fit. */
    const bool unlinked = first->all_selects && out->memory_words && status == SGX535_VERTEX_OK &&
                          !links_all(out, step);
    if (unlinked ||
        (first->all_selects && out->memory_words && status == SGX535_VERTEX_UNSUPPORTED)) {
        attempt.arrays = ARRAYS_TABLES;
        status = retry_registers(vertex_spill(source, out, false, attempt), source, out, attempt);
        out->tables_unlinked = unlinked;
    }
    return status;
}

enum sgx535_vertex_status sgx535_nir_vertex_ir_last(uint8_t core, const struct nir_shader *source,
                                                    enum sgx535_vertex_scratch scratch,
                                                    struct sgx535_vertex_nir_program *out)
{
    const struct attempt attempt = {core, ARRAYS_FETCHED, true, true, scratch};
    return retry_registers(vertex_spill(source, out, false, attempt), source, out, attempt);
}
