// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Fragment IR -> USSE words (docs/internals/compiler/fragment.md#emission). Live ranges come first,
 * then one pass emits. A value's temporary is free after its last use, but a use in a loop that
 * does not contain the definition keeps it to that loop's end, and a VAR keeps its own over every
 * loop that names it. */
#include "poulsback_selfcheck.h"
#include "sgx535_f32.h"
#include "sgx535_fs.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define NO_REG 0xffu     /* no register */
#define NO_VALUE 0xffffu /* no IR instruction */
#define NONE_AT UINT32_MAX
#define F32_ONE UINT32_C(0x3f800000)
#define F32_TWO UINT32_C(0x40000000)
#define F32_FOUR UINT32_C(0x40800000)
#define F32_EIGHT UINT32_C(0x41000000)
#define F32_QUARTER UINT32_C(0x3e800000)
#define F32_MINUS_ZERO UINT32_C(0x80000000)
#define F32_INF UINT32_C(0x7f800000)

/* A branch target. Its forward branches wait for it in a chain: HEAD is the last one's index + 1
 * (0: none), and until label_here patches it, a waiting BR's first word holds the next one's. */
struct label {
    uint32_t pc, head;
};
/* The rounds that a program's price counts for a loop without a bound: a guess, alike in the forms
 * that it compares. */
#define LOOP_ROUNDS 16u
struct scope {
    uint8_t op;
    uint32_t rounds;               /* LOOP: that the price counts */
    uint64_t entered;              /* LOOP: the price of what stands before it */
    struct label other, exit, top; /* IF: ELSE target, end; LOOP: exit, top */
};

struct emitter {
    const struct sgx535_fs_instruction *ir;
    uint32_t count;
    const struct sgx535_fs_key *key;
    struct sgx535_fs_key decoded_key; /* the caller's, a USE-decoded unit's read as its storage */
    uint16_t decoded;                 /* those units */
    struct sgx535_fs_program *out;
    uint32_t last[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t loop_end[SGX535_FS_MAX_INSTRUCTIONS];    /* at a LOOP */
    uint32_t loop_parent[SGX535_FS_MAX_INSTRUCTIONS]; /* at a LOOP */
    uint32_t inner_loop[SGX535_FS_MAX_INSTRUCTIONS], outer_loop[SGX535_FS_MAX_INSTRUCTIONS];
    uint8_t nest[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t var_first[SGX535_FS_MAX_VARS], var_last[SGX535_FS_MAX_VARS];
    uint8_t var_reg[SGX535_FS_MAX_VARS];
    struct sgx535_use_operand value[SGX535_FS_MAX_INSTRUCTIONS];
    uint16_t owned[SGX535_FS_TEMPS]; /* values that own a temporary */
    uint32_t owned_count;
    bool busy[SGX535_FS_TEMPS];
    uint8_t varying_pa[SGX535_FS_MAX_VARYINGS], pos_pa;
    uint8_t texture_pa[SGX535_FS_MAX_INSTRUCTIONS];
    /* the units' state words per plane; [1]: for reads at an explicit LOD (state_words) */
    uint8_t sampler_sa[2][SGX535_FS_MAX_SAMPLERS][4];
    uint8_t span[SGX535_FS_MAX_INSTRUCTIONS];  /* temporaries a value holds, 0: one */
    bool compared[SGX535_FS_MAX_INSTRUCTIONS]; /* a shadow read's 1.0 or 0.0 */
    /* a read's coordinate made beside the other one (pair_coordinates): that one + 1, whether this
     * is the upper one, and the temporary kept for it + 1 */
    uint16_t beside[SGX535_FS_MAX_INSTRUCTIONS];
    bool upper[SGX535_FS_MAX_INSTRUCTIONS];
    uint8_t kept[SGX535_FS_MAX_INSTRUCTIONS];
    uint8_t computed[SGX535_FS_MAX_INSTRUCTIONS];  /* enum computed */
    uint8_t step[SGX535_FS_MAX_INSTRUCTIONS];      /* the work's step that makes such a value */
    uint8_t condition[SGX535_FS_MAX_INSTRUCTIONS]; /* enum condition */
    bool predicated[SGX535_FS_MAX_INSTRUCTIONS]; /* a SEL made by predicated moves (plan_selects) */
    /* at a condition in a constant register, which movc does not test: the instruction behind which
     * (itself) or before which (a reader) it is copied to a temporary for all its readers, + 1 */
    uint16_t copied_at[SGX535_FS_MAX_INSTRUCTIONS];
    bool predicates; /* every SEL and KILL by predicated moves, which take the fewest temporaries */
    bool temps_short;     /* the instruction asked for more temporaries than are free */
    bool constants_short; /* or for more SA words */
    uint32_t pending_drc; /* the first TEX whose result is not waited for, + 1 */
    uint32_t in_flight;   /* the reads issued on drc0 since the last wdf */
    uint64_t late;        /* the temporaries they still read (late_sources) */
    uint32_t held;        /* the condition whose test p0 holds, + 1; 0: none */
    bool skipinv, gradients, output_top[5];
    bool witness; /* key witness in uniform flow: the body ends with witness() */
    struct scope scope[SGX535_FS_MAX_DEPTH];
    uint32_t depth;
    uint32_t branch_end; /* instruction after the last branch */
    uint8_t output_reg[5];
    uint32_t output_loop[5]; /* the outermost loop of an output's first write, or NONE_AT */
    uint32_t kill_compare;   /* the compare that is the discard itself, + 1 */
    uint8_t rounds;          /* the temporary counting every loop's rounds */
    /* the last ENDLOOP or STORE that reads it, which frees it (none with key witness); 0: none */
    uint32_t rounds_end;
    /* open loops, the outermost one's first instruction, and the instructions
     * inside loops (the loop cap's cost per round) */
    uint32_t loops, loop_top, loop_instructions, loop_local, loop_reads;
    /* the instructions that wait for memory, and the price of the rounds behind each first one */
    uint32_t waits;
    uint64_t repeated;
    bool cap_test; /* a LOOP whose test of the cap waits for the LOADs behind it */
    /* local memory (SGX535_FS_LOCAL_*): the stride of its accesses (0: none), the temporary that
     * holds the instance's area base, whether the program stores, the stores possibly not
     * fenced where the code is, and the loads in flight (waited for before anything else) */
    uint32_t local_stride;
    uint8_t local_base;
    bool local_store, pending_store;
    unsigned local_loads;
    /* the program as the key changes it, when ir is it (writable_ir) */
    struct sgx535_fs_instruction folded[SGX535_FS_MAX_INSTRUCTIONS];
};

/* What the draw does of a value (plan_work): nothing, an input or a step that only steps read, one
 * that the program reads, or the product of a MAD whose sum the program makes. */
enum computed { COMPUTED_NOT, COMPUTED_INSIDE, COMPUTED_READ, COMPUTED_PRODUCT };

/* What stands for a value that is read as a condition (plan_conditions): the number itself, which
 * holds where it is not zero; the number that a compare tests against zero; or nothing, as each
 * branch that reads the compare makes its test. */
enum condition { CONDITION_NUMBER, CONDITION_DIFFERENCE, CONDITION_BRANCH };

static enum sgx535_fs_status fail(struct emitter *e, uint32_t at, const char *reason,
                                  enum sgx535_fs_status status)
{
    e->out->failed_at = at;
    e->out->reason = reason;
    return status;
}

/* The caller's IR stays as it is: the emitter's own copy, which ir names from here on. */
static struct sgx535_fs_instruction *writable_ir(struct emitter *e)
{
    if (e->ir != e->folded)
        memcpy(e->folded, e->ir, e->count * sizeof(*e->folded));
    e->ir = e->folded;
    return e->folded;
}

static struct sgx535_use_operand reg(uint8_t bank, uint32_t number)
{
    return (struct sgx535_use_operand){bank, (uint8_t)number, 0};
}
static const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0};

/* An instruction ran out of temporaries or of SA words, which compile_spilling() and a caller help
 * with, or else of code. */
static enum sgx535_fs_status exhausted(struct emitter *e, uint32_t at)
{
    return fail(e, at,
                e->temps_short       ? "temporaries"
                : e->constants_short ? "constants"
                                     : "code size",
                SGX535_FS_ERR_LIMIT);
}
#define ZERO reg(SGX535_USE_C, SGX535_USE_C_ZERO)
#define ONE reg(SGX535_USE_C, SGX535_USE_C_ONE)
#define TEMP(n) reg(SGX535_USE_R, (uint32_t)(n))

static const struct sgx_use_target *target(const struct emitter *e)
{
    return &sgx_use_target[e->key->core];
}

static bool put_words(struct emitter *e, const uint32_t *w, unsigned pairs)
{
    if (e->out->instruction_count + pairs > SGX535_FS_MAX_WORDS / 2u)
        return false;
    memcpy(&e->out->words[2u * e->out->instruction_count], w, pairs * 8u);
    e->out->instruction_count += pairs;
    return true;
}

static bool wait(struct emitter *e);
/* A sequence of the encoder's, which may write what a read in flight still needs. */
static bool emit_words(struct emitter *e, const uint32_t *w, unsigned pairs)
{
    return (!e->late || wait(e)) && put_words(e, w, pairs);
}
_Static_assert(SGX535_FS_TEMPS <= 64u, "a set of temporaries in 64 bits");
static uint64_t temp_span(const struct sgx535_use_operand *o, unsigned n)
{
    return o->bank == SGX535_USE_R && o->number < 64u ? ((UINT64_C(1) << n) - 1u) << o->number : 0;
}
/* The temporaries that the read IN needs until its wdf. */
static uint64_t late_sources(const struct emitter *e, const struct sgx535_use_instruction *in)
{
    return temp_span(&in->src[1], target(e)->sampler_words) |
           (in->lodm == 3u               ? temp_span(&in->src[2], 4u)
            : in->lodm && in->cdim >= 2u ? temp_span(&in->src[2], 1u)
                                         : 0);
}

static int temp(struct emitter *e);
static void release(struct emitter *e, uint32_t r);
/* The FMIN or FMAX IN where the core needs a temporary for it. */
static bool emit_clamp(struct emitter *e, const struct sgx535_use_instruction *in)
{
    uint32_t w[6];
    const int t = temp(e);
    const unsigned count = t < 0 ? 0 : sgx535_use_clamp(in, (uint8_t)t, w);
    if (t >= 0)
        release(e, (uint32_t)t);
    return count && emit_words(e, w, count);
}
static void count_distances(uint16_t distance[16], const struct sgx535_use_instruction *in)
{
    for (unsigned r = 0; r < 3u; r++)
        for (unsigned c = 0; c < 3u && in->src[r].bank == SGX535_USE_R; c++)
            if (in->src[c].bank == SGX535_USE_SA)
                distance[(in->src[c].number - in->src[r].number) & 15]++;
}
static bool emit(struct emitter *e, struct sgx535_use_instruction in)
{
    enum sgx535_use_status status;
    uint32_t w[2];
    /* .skipinv where nothing needs the quad's invalid pixels; never on gradients, samples or
     * branches. */
    if (e->loops && in.opcode == SGX535_USE_SMP)
        e->loop_reads++;
    if (in.opcode == SGX535_USE_TEST && !in.pdst)
        e->held = 0;
    if (e->skipinv && in.opcode != SGX535_USE_SMP && in.opcode != SGX535_USE_FDSX &&
        in.opcode != SGX535_USE_FDSY && in.opcode <= SGX535_USE_UNPCKF16U8)
        in.skipinv = 1;
    in.core = e->key->core;
    status = sgx535_use_encode(&in, w);
    if (status == SGX535_USE_ERR_UNSUPPORTED &&
        (in.opcode == SGX535_USE_FMIN || in.opcode == SGX535_USE_FMAX))
        return emit_clamp(e, &in);
    if (status != SGX535_USE_OK)
        return false;
    /* four words at most: of a repeated instruction, or a read's one or two */
    if ((e->late & temp_span(&in.dst, 4u)) && !wait(e))
        return false;
    if (in.opcode == SGX535_USE_SMP && target(e)->late_sources)
        e->late |= late_sources(e, &in);
    if (in.opcode == SGX535_USE_FMAD)
        count_distances(e->out->distance, &in);
    return put_words(e, w, 1);
}

static int temps(struct emitter *e, unsigned n)
{
    const int first = sgx535_fs_temps(e->busy, SGX535_FS_TEMPS, &e->out->temps, n);
    e->temps_short |= first < 0;
    return first;
}
static int temp(struct emitter *e)
{
    return temps(e, 1);
}
static void release(struct emitter *e, uint32_t r)
{
    if (r < SGX535_FS_TEMPS)
        e->busy[r] = false;
}

/* Nothing when FIRST is negative. */
static void release_span(struct emitter *e, int first, unsigned n)
{
    for (unsigned r = 0; first >= 0 && r < n; r++)
        release(e, (uint32_t)first + r);
}

static int constant(struct emitter *e, uint32_t kind, uint32_t value)
{
    const int sa = sgx535_fs_constant(e->out->constant, &e->out->constant_count, kind, value);
    e->constants_short |= sa < 0;
    return sa;
}

/* A literal: a hardware constant (c48 0.0, c52 1.0,
 * c15 0.25), negated by a modifier; else an SA word. */
static bool hardware_constant(uint32_t bits)
{
    const uint32_t magnitude = bits & ~F32_MINUS_ZERO;
    return magnitude == 0 || magnitude == F32_ONE || magnitude == F32_QUARTER;
}
static bool literal(struct emitter *e, uint32_t bits, struct sgx535_use_operand *o)
{
    uint32_t magnitude = bits & ~F32_MINUS_ZERO;
    int sa;
    if (hardware_constant(bits)) {
        *o = magnitude == 0 ? ZERO : magnitude == F32_ONE ? ONE : reg(SGX535_USE_C, 15);
        o->mod = (uint8_t)(bits & F32_MINUS_ZERO ? SGX535_USE_NEG : 0);
        return true;
    }
    sa = constant(e, SGX535_FS_CONSTANT_LITERAL, bits);
    if (sa < 0)
        return false;
    *o = reg(SGX535_USE_SA, (uint32_t)sa);
    return true;
}

static struct sgx535_use_operand operand(const struct emitter *e, uint16_t v, uint8_t mod)
{
    struct sgx535_use_operand o = e->value[v];
    if (mod & SGX535_USE_ABS)
        o.mod = SGX535_USE_ABS;
    if (mod & SGX535_USE_NEG)
        o.mod ^= SGX535_USE_NEG;
    return o;
}

static bool r_or_pa(const struct sgx535_use_operand *o)
{
    return o->bank == SGX535_USE_R || o->bank == SGX535_USE_PA;
}

/* With modifiers it is fmax(x, x), which carries them. */
static bool copy(struct emitter *e, uint8_t pred, struct sgx535_use_operand dst,
                 struct sgx535_use_operand src)
{
    if (!src.mod)
        return emit(
            e, (struct sgx535_use_instruction){
                   .opcode = SGX535_USE_MOV, .pred = pred, .dst = dst, .src = {none, src, none}});
    return emit(e,
                (struct sgx535_use_instruction){
                    .opcode = SGX535_USE_FMAX, .pred = pred, .dst = dst, .src = {none, src, src}});
}

/* fmad's src0 must be a temporary or PA; TEST and SMP take no modifiers. */
static bool materialize(struct emitter *e, struct sgx535_use_operand *o, int *scratch, bool needed)
{
    int t;
    if (!needed)
        return true;
    t = temp(e);
    if (t < 0 || !copy(e, 0, TEMP(t), *o))
        return false;
    *scratch = t;
    *o = TEMP(t);
    return true;
}
static bool to_r_or_pa(struct emitter *e, struct sgx535_use_operand *o, int *scratch)
{
    return materialize(e, o, scratch, !r_or_pa(o));
}
static bool plain(struct emitter *e, struct sgx535_use_operand *o, int *scratch)
{
    return materialize(e, o, scratch, o->mod != 0);
}

static bool wait(struct emitter *e)
{
    if (!e->pending_drc)
        return true;
    e->pending_drc = 0, e->in_flight = 0, e->late = 0;
    return emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_WDF});
}
/* Whether the pixels come to I, a read whose level or filter USE makes, each by a way of its own, so
 * that a gradient taken there has no quad: in the flow of a program with per-pixel flow, uniform ifs
 * and loops of its included. In any other program every pixel of the draw runs an if or a loop
 * alike, the invalid ones too, as nothing carries .skipinv where a gradient is taken. The read
 * leaves nothing behind for another arm or round: its words and temporaries are its own, a branch
 * waits for its samples and ends p0. */
static bool pixels_part(const struct emitter *e, uint32_t i)
{
    if (!e->nest[i])
        return false;
    e->out->level_in_flow = 1;
    return e->out->per_instance;
}
/* One wdf waits for every read issued on drc0 since the last. */
static void issued(struct emitter *e, uint32_t i)
{
    if (!e->pending_drc)
        e->pending_drc = i + 1u;
    e->in_flight++;
}
/* Before TEX I's read: a wait unless the read may join those in flight. Outside flow (a loop
 * would add a round's reads to the last round's) up to seven reads share one DRC, and the
 * wait goes before the first use of a result. */
static bool wait_to_issue(struct emitter *e, uint32_t i)
{
    return (!e->nest[i] && e->in_flight < 7u) || wait(e);
}

static bool op3(struct emitter *e, uint8_t opcode, struct sgx535_use_operand dst,
                struct sgx535_use_operand a, struct sgx535_use_operand b,
                struct sgx535_use_operand c)
{
    return emit(e, (struct sgx535_use_instruction){.opcode = opcode, .dst = dst, .src = {a, b, c}});
}

static bool compare_into(struct emitter *e, uint8_t test, uint8_t pdst, struct sgx535_use_operand a,
                         struct sgx535_use_operand b)
{
    struct sgx535_use_instruction t = {
        .opcode = SGX535_USE_TEST, .alu = SGX535_USE_ALU_FSUB, .test = test, .pdst = pdst};
    int sa = -1, sb = -1;
    bool ok = plain(e, &a, &sa) && plain(e, &b, &sb);
    t.src[1] = a, t.src[2] = b;
    ok = ok && emit(e, t);
    if (sa >= 0)
        release(e, (uint32_t)sa);
    if (sb >= 0)
        release(e, (uint32_t)sb);
    return ok;
}
static bool compare(struct emitter *e, uint8_t test, struct sgx535_use_operand a,
                    struct sgx535_use_operand b)
{
    return compare_into(e, test, 0, a, b);
}

static bool local_access(unsigned op)
{
    return op == SGX535_FS_LOCAL_LOAD || op == SGX535_FS_LOCAL_STORE;
}

/* Whether an instruction does more than make a value. */
static bool has_effect(uint8_t op)
{
    return (op >= SGX535_FS_KILL && op <= SGX535_FS_ENDLOOP && op != SGX535_FS_LOAD) ||
           op == SGX535_FS_LOCAL_STORE;
}

static enum sgx535_fs_status analyse(struct emitter *e)
{
    uint32_t stack[SGX535_FS_MAX_DEPTH], depth = 0, loop = NONE_AT, outer = NONE_AT;
    bool has_else[SGX535_FS_MAX_DEPTH] = {false};
    uint32_t outputs[5] = {0};
    for (uint32_t k = 0; k < SGX535_FS_MAX_VARS; k++)
        e->var_first[k] = NONE_AT, e->var_last[k] = 0;
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        unsigned n = sgx535_fs_sources(in);
        if (POULSBACK_SELFCHECK && in->op > SGX535_FS_LOCAL_STORE)
            return fail(e, i, "opcode", SGX535_FS_ERR_ARGUMENT);
        if (POULSBACK_SELFCHECK &&
            (in->op == SGX535_FS_TEXSIZE && (in->index >= SGX535_FS_MAX_SAMPLERS || in->comp > 2)))
            return fail(e, i, "texture size", SGX535_FS_ERR_ARGUMENT);
        if (in->op == SGX535_FS_TEX && (!in->dim || in->dim > 3 || in->comp > SGX535_FS_TEX_LOD ||
                                        in->index >= SGX535_FS_MAX_SAMPLERS || in->imm > 1))
            return fail(e, i, "texture form", SGX535_FS_ERR_UNSUPPORTED);
        /* three coordinates, a LOD and a comparator are more than an instruction holds */
        if (n > sizeof(in->src) / sizeof(in->src[0]))
            return fail(e, i, "texture form", SGX535_FS_ERR_UNSUPPORTED);
        e->last[i] = i;
        e->inner_loop[i] = loop, e->outer_loop[i] = outer;
        e->nest[i] = (uint8_t)depth;
        for (unsigned s = 0; s < n; s++) {
            uint16_t v = in->src[s];
            uint8_t def;
            if (POULSBACK_SELFCHECK && v >= i)
                return fail(e, i, "source not defined before its use", SGX535_FS_ERR_ARGUMENT);
            def = e->ir[v].op;
            if (POULSBACK_SELFCHECK &&
                ((def >= SGX535_FS_KILL && def != SGX535_FS_LOAD && def < SGX535_FS_TEXSIZE) ||
                 def == SGX535_FS_LOCAL_STORE ||
                 (def == SGX535_FS_TEX) != (in->op == SGX535_FS_TEXC && !s) ||
                 (def == SGX535_FS_FETCH) != (in->op == SGX535_FS_FETCHC && !s) ||
                 (def == SGX535_FS_LOCAL_INDEX) != (local_access(in->op) && !s) || in->mod[s] > 3 ||
                 (local_access(in->op) && !s && in->mod[s])))
                return fail(e, i, "source is not a value of that kind", SGX535_FS_ERR_ARGUMENT);
        }
        switch (in->op) {
        case SGX535_FS_STORE:
        case SGX535_FS_LOAD:
            if (in->index >= SGX535_FS_MAX_VARS)
                return fail(e, i, "VAR index", SGX535_FS_ERR_LIMIT);
            if (e->var_first[in->index] == NONE_AT)
                e->var_first[in->index] = i;
            e->var_last[in->index] = i;
            break;
        case SGX535_FS_IF:
        case SGX535_FS_LOOP:
            if (depth == SGX535_FS_MAX_DEPTH)
                return fail(e, i, "nesting", SGX535_FS_ERR_LIMIT);
            has_else[depth] = false;
            stack[depth++] = i;
            if (in->op == SGX535_FS_LOOP) {
                if (POULSBACK_SELFCHECK && in->imm > 1)
                    return fail(e, i, "loop mode", SGX535_FS_ERR_ARGUMENT);
                e->loop_parent[i] = loop;
                loop = i;
                if (outer == NONE_AT)
                    outer = i;
                e->inner_loop[i] = loop, e->outer_loop[i] = outer;
            }
            break;
        case SGX535_FS_ELSE:
            if (POULSBACK_SELFCHECK &&
                (!depth || e->ir[stack[depth - 1]].op != SGX535_FS_IF || has_else[depth - 1]))
                return fail(e, i, "ELSE", SGX535_FS_ERR_ARGUMENT);
            has_else[depth - 1] = true;
            break;
        case SGX535_FS_ENDIF:
        case SGX535_FS_ENDLOOP:
            if (POULSBACK_SELFCHECK &&
                (!depth || e->ir[stack[depth - 1]].op !=
                               (in->op == SGX535_FS_ENDIF ? SGX535_FS_IF : SGX535_FS_LOOP)))
                return fail(e, i, "unbalanced control flow", SGX535_FS_ERR_ARGUMENT);
            depth--;
            if (in->op == SGX535_FS_ENDLOOP) {
                e->loop_end[loop] = i;
                if (outer == loop)
                    outer = NONE_AT;
                loop = e->loop_parent[loop];
            }
            break;
        case SGX535_FS_BREAK:
        case SGX535_FS_CONTINUE:
            if (POULSBACK_SELFCHECK && loop == NONE_AT)
                return fail(e, i, "BREAK outside a loop", SGX535_FS_ERR_ARGUMENT);
            break;
        case SGX535_FS_INPUT:
            if (POULSBACK_SELFCHECK && (in->index >= SGX535_FS_MAX_VARYINGS ||
                                        in->comp >= e->key->varying[in->index].components))
                return fail(e, i, "varying not in the key", SGX535_FS_ERR_ARGUMENT);
            break;
        case SGX535_FS_OUTPUT:
            if (POULSBACK_SELFCHECK && in->index > SGX535_FS_DEPTH)
                return fail(e, i, "output", SGX535_FS_ERR_ARGUMENT);
            outputs[in->index]++;
            break;
        case SGX535_FS_TEXC:
            if (POULSBACK_SELFCHECK && in->comp > 3)
                return fail(e, i, "texture component", SGX535_FS_ERR_ARGUMENT);
            break;
        case SGX535_FS_SYSTEM:
            if (POULSBACK_SELFCHECK && in->index > SGX535_FS_FRONT_FACING)
                return fail(e, i, "system value", SGX535_FS_ERR_ARGUMENT);
            break;
        case SGX535_FS_UNIFORM:
            if (in->index >= SGX535_FS_UNIFORM_DWORDS)
                return fail(e, i, "uniform dword", SGX535_FS_ERR_LIMIT);
            break;
        case SGX535_FS_LOCAL_LOAD:
        case SGX535_FS_LOCAL_STORE:
            if (!sgx535_use_local_stride_in_range(in->imm >> 16))
                return fail(e, i, "local stride", SGX535_FS_ERR_LIMIT);
            if (POULSBACK_SELFCHECK &&
                (!(in->imm >> 16) || (in->imm & 3u) || (in->imm >> 16 & 3u) ||
                 (e->local_stride && e->local_stride != in->imm >> 16)))
                return fail(e, i, "local access", SGX535_FS_ERR_ARGUMENT);
            e->local_stride = in->imm >> 16;
            break;
        }
    }
    if (POULSBACK_SELFCHECK && depth)
        return fail(e, e->count, "unbalanced control flow", SGX535_FS_ERR_ARGUMENT);
    /* The last reader of each value. A value without one is dead, and so is one that only dead
     * values read: it becomes a constant, which costs nothing. Every other value has a later
     * reader from here on. */
    for (uint32_t i = e->count; i--;) {
        if (e->last[i] == i && !has_effect(e->ir[i].op)) {
            if (e->ir[i].op != SGX535_FS_CONST)
                writable_ir(e)[i] = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST};
            continue;
        }
        for (unsigned s = 0; s < sgx535_fs_sources(&e->ir[i]); s++)
            if (e->last[e->ir[i].src[s]] == e->ir[i].src[s])
                e->last[e->ir[i].src[s]] = i;
    }
    /* A use inside loops that do not contain the definition: to the end of the outermost of
     * them. */
    for (uint32_t i = 0; i < e->count; i++) {
        unsigned n = sgx535_fs_sources(&e->ir[i]);
        for (unsigned s = 0; s < n; s++) {
            uint16_t v = e->ir[i].src[s];
            uint32_t l = e->inner_loop[i], widest = NONE_AT;
            while (l != NONE_AT && !(l < v && v < e->loop_end[l])) {
                widest = l;
                l = e->loop_parent[l];
            }
            if (widest != NONE_AT && e->loop_end[widest] > e->last[v])
                e->last[v] = e->loop_end[widest];
        }
    }
    for (uint32_t k = 0; k < SGX535_FS_MAX_VARS; k++) {
        uint32_t f = e->var_first[k], l = e->var_last[k];
        if (f == NONE_AT)
            continue;
        if (e->outer_loop[f] != NONE_AT)
            f = e->outer_loop[f];
        if (e->outer_loop[l] != NONE_AT)
            l = e->loop_end[e->outer_loop[l]];
        e->var_first[k] = f, e->var_last[k] = l;
    }
    /* A sole KILL outside control flow of a compare used nowhere else is
     * that compare: it tests the passing condition into p1, which
     * predicates the epilogue's atst8. */
    {
        uint32_t kills = 0, at = 0, uses = 0;
        for (uint32_t i = 0; i < e->count; i++)
            if (e->ir[i].op == SGX535_FS_KILL)
                kills++, at = i;
        if (kills == 1 && !e->nest[at] && !e->ir[at].mod[0]) {
            uint16_t v = e->ir[at].src[0];
            for (uint32_t i = 0; i < e->count; i++)
                for (unsigned s = 0; s < sgx535_fs_sources(&e->ir[i]); s++)
                    uses += e->ir[i].src[s] == v;
            if (uses == 1 && !e->nest[v] && e->ir[v].op >= SGX535_FS_SLT &&
                e->ir[v].op <= SGX535_FS_SNE)
                e->kill_compare = v + 1u;
        }
    }
    for (uint32_t k = 0; k < 5; k++)
        e->output_loop[k] = NONE_AT;
    for (uint32_t i = e->count; i--;)
        if (e->ir[i].op == SGX535_FS_OUTPUT)
            e->output_loop[e->ir[i].index] = e->outer_loop[i];
    /* An output written once outside control flow keeps its operand to the end; others go through a
     * temporary. */
    for (uint32_t i = 0; i < e->count; i++)
        if (e->ir[i].op == SGX535_FS_OUTPUT && outputs[e->ir[i].index] == 1 && !e->nest[i]) {
            e->output_top[e->ir[i].index] = true;
            e->last[e->ir[i].src[0]] = e->count;
        }
    return SGX535_FS_OK;
}

/* ---- work on uniforms alone (docs/internals/compiler/fragment.md#work-on-uniforms) ----------- */

/* The kind of the SA word that holds the uniform IN. */
static uint32_t uniform_kind(const struct sgx535_fs_instruction *in)
{
    return in->comp == 2   ? SGX535_FS_CONSTANT_UNIFORM_BOOL
           : in->comp == 1 ? SGX535_FS_CONSTANT_UNIFORM_INT
                           : SGX535_FS_CONSTANT_UNIFORM;
}
/* The place of an input among the work's values, or -1 when it is full. */
static int work_input(struct sgx535_fs_work *w, uint32_t kind, uint32_t value)
{
    unsigned k = 0;
    while (k < w->inputs && (w->input[k].kind != kind || w->input[k].value != value))
        k++;
    if (k == SGX535_FS_MAX_INPUTS)
        return -1;
    if (k == w->inputs)
        w->input[w->inputs++] = (struct sgx535_fs_constant){kind, value};
    return (int)k;
}
/* The place of value V, which the draw knows. */
static int work_value(struct emitter *e, uint16_t v)
{
    const struct sgx535_fs_instruction *in = &e->ir[v];
    switch (in->op) {
    case SGX535_FS_CONST:
        return work_input(&e->out->work, SGX535_FS_CONSTANT_LITERAL, in->imm);
    case SGX535_FS_UNIFORM:
        return work_input(&e->out->work, uniform_kind(in), in->index);
    case SGX535_FS_TEXSIZE:
        return work_input(&e->out->work, SGX535_FS_CONSTANT_TEXSIZE,
                          (uint32_t)in->index << 2 | in->comp);
    default:
        return (int)(SGX535_FS_MAX_INPUTS + e->step[v]);
    }
}
/* The ops whose result the draw knows to the bit. Not RCP, RSQ, LOG2, EXP2 and FRACT: how the USSE
 * rounds them is not known. */
static bool exact_op(uint8_t op)
{
    return (op >= SGX535_FS_MOV && op <= SGX535_FS_MAX) ||
           (op >= SGX535_FS_SLT && op <= SGX535_FS_SEL);
}
/* Fills the program's work with every value made of uniforms and constants alone, wherever it
 * stands: it has no effect but its result. A MAD of two such factors and another source leaves only
 * its sum to the program, as FMAD rounds the product by itself; -0.0 is the addend that changes no
 * product. */
static void plan_work(struct emitter *e)
{
    struct sgx535_fs_work *w = &e->out->work;
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        const unsigned n = sgx535_fs_sources(in);
        unsigned known = 0;
        if (in->op == SGX535_FS_CONST || in->op == SGX535_FS_UNIFORM ||
            in->op == SGX535_FS_TEXSIZE) {
            e->computed[i] = COMPUTED_INSIDE;
            continue;
        }
        while (known < n && (e->computed[in->src[known]] == COMPUTED_INSIDE ||
                             e->computed[in->src[known]] == COMPUTED_READ))
            known++;
        const bool product = in->op == SGX535_FS_MAD && known == 2;
        bool made = n && exact_op(in->op) && (known == n || product) && i + 1u != e->kill_compare &&
                    w->steps < SGX535_FS_MAX_STEPS;
        if (made) {
            struct sgx535_fs_step s = {.op = in->op};
            int at = product ? work_input(w, SGX535_FS_CONSTANT_LITERAL, F32_MINUS_ZERO) : 0;
            s.src[2] = (uint8_t)at;
            for (unsigned k = 0; k < known && at >= 0; k++) {
                at = work_value(e, in->src[k]);
                s.src[k] = (uint8_t)at, s.mod[k] = in->mod[k];
            }
            made = at >= 0;
            if (made) {
                e->computed[i] = product ? COMPUTED_PRODUCT : COMPUTED_INSIDE;
                e->step[i] = w->steps;
                w->step[w->steps++] = s;
            }
        }
        /* what the program itself reads */
        for (unsigned k = made ? known : 0; k < n; k++)
            if (e->computed[in->src[k]] == COMPUTED_INSIDE)
                e->computed[in->src[k]] = COMPUTED_READ;
    }
}
/* The SA word for value I's step. */
static bool computed_word(struct emitter *e, uint32_t i, struct sgx535_use_operand *o)
{
    const uint32_t step = e->step[i];
    const int sa = constant(e, SGX535_FS_CONSTANT_COMPUTED, step);
    if (sa < 0)
        return false;
    e->out->work.step[step].sa = (uint8_t)sa;
    *o = reg(SGX535_USE_SA, (uint32_t)sa);
    return true;
}
bool sgx535_fs_compute(const struct sgx535_fs_work *w,
                       uint32_t value[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS])
{
    for (unsigned k = 0; k < w->steps; k++) {
        const struct sgx535_fs_step *s = &w->step[k];
        const uint8_t op = s->op;
        uint32_t x[3], r;
        for (unsigned j = 0; j < 3; j++) {
            x[j] = value[s->src[j]] & ~(s->mod[j] & SGX535_USE_ABS ? SGX535_F32_SIGN : 0u);
            x[j] ^= s->mod[j] & SGX535_USE_NEG ? SGX535_F32_SIGN : 0u;
        }
        if (op == SGX535_FS_MOV || op == SGX535_FS_SEL) {
            const unsigned from = op == SGX535_FS_MOV ? 0 : x[0] << 1 ? 1 : 2;
            /* a copy keeps any bits, a modifier's MAX does not */
            if ((op == SGX535_FS_SEL && !sgx535_f32_plain(x[0])) ||
                (s->mod[from] && !sgx535_f32_plain(x[from])))
                return false;
            value[SGX535_FS_MAX_INPUTS + k] = x[from];
            continue;
        }
        if (!sgx535_f32_plain(x[0]) || !sgx535_f32_plain(x[1]))
            return false;
        if (op == SGX535_FS_MUL || op == SGX535_FS_MAD) {
            const uint32_t product = sgx535_f32_product(x[0], x[1]),
                           addend = op == SGX535_FS_MAD ? x[2] : 0;
            if (!sgx535_f32_plain(product) || !sgx535_f32_plain(addend))
                return false;
            r = sgx535_f32_sum(product, addend);
        } else
            r = sgx535_f32_sum(x[0], op == SGX535_FS_ADD ? x[1] : x[1] ^ SGX535_F32_SIGN);
        if (!sgx535_f32_plain(r))
            return false;
        const bool equal = !(r << 1), less = !equal && r >> 31;
        switch (op) {
        case SGX535_FS_MIN:
        case SGX535_FS_MAX:
            if (equal) /* of two zeros -0 is the lesser */
                r = op == SGX535_FS_MIN ? x[0] | x[1] : x[0] & x[1];
            else
                r = less == (op == SGX535_FS_MIN) ? x[0] : x[1];
            break;
        case SGX535_FS_SLT:
            r = less ? F32_ONE : 0;
            break;
        case SGX535_FS_SGE:
            r = less ? 0 : F32_ONE;
            break;
        case SGX535_FS_SEQ:
            r = equal ? F32_ONE : 0;
            break;
        case SGX535_FS_SNE:
            r = equal ? 0 : F32_ONE;
            break;
        }
        value[SGX535_FS_MAX_INPUTS + k] = r;
    }
    return true;
}

/* Whether S's LOD clamp in USE serves the reads by gradients too, not only those at a LOD. */
static bool clamps_gradients(const struct sgx535_fs_sampler *s)
{
    return s->fractional_lod_clamp == 1 || s->fractional_lod_clamp == 2;
}

/* Zeroed before the first instruction, since a KILL may sit in a branch or loop that does not run
 * first. */
static enum sgx535_fs_status kill_flag(struct emitter *e)
{
    int t;
    bool any = false;
    for (uint32_t i = 0; i < e->count; i++)
        any |= e->ir[i].op == SGX535_FS_KILL && e->kill_compare != e->ir[i].src[0] + 1u;
    if (!any)
        return SGX535_FS_OK;
    t = temp(e);
    if (t < 0)
        return fail(e, 0, "temporaries", SGX535_FS_ERR_LIMIT);
    e->out->kill = (uint8_t)t;
    return copy(e, 0, TEMP(t), ZERO) ? SGX535_FS_OK : fail(e, 0, "code size", SGX535_FS_ERR_LIMIT);
}

static bool capped_store(const struct sgx535_fs_instruction *in)
{
    return in->op == SGX535_FS_STORE && in->imm;
}

/* One count of rounds for the whole program: nested loops share one bound instead of multiplying
 * theirs, which keeps the job within its 2 s timeout. */
static enum sgx535_fs_status loop_rounds(struct emitter *e)
{
    int t;
    bool any = false;
    for (uint32_t i = 0; i < e->count; i++)
        if (e->ir[i].op == SGX535_FS_ENDLOOP || capped_store(&e->ir[i]))
            any = true, e->rounds_end = i;
    if (!any)
        return SGX535_FS_OK;
    t = temp(e);
    if (t < 0)
        return fail(e, 0, "temporaries", SGX535_FS_ERR_LIMIT);
    e->rounds = (uint8_t)t;
    return copy(e, 0, TEMP(t), ZERO) ? SGX535_FS_OK : fail(e, 0, "code size", SGX535_FS_ERR_LIMIT);
}

/* Whether a TEX is the PDS's read of its unit (DOUTT): one plane, no wrap in USE, no apron map, no
 * NPOT LINEAR correction (docs/internals/mesa/resources.md#linear-coordinate-bias), not one of the
 * units in DECODED, not left to the USE (assign_reads). */
static bool sgx535_fs_direct(const struct sgx535_fs_instruction *ir,
                             const struct sgx535_fs_key *key, uint16_t decoded,
                             const struct sgx535_fs_instruction *in)
{
    const struct sgx535_fs_instruction *u, *v;
    if (in->op != SGX535_FS_TEX || ((uint32_t)decoded >> in->index & 1u) || in->dim != 2 ||
        in->comp != SGX535_FS_TEX_IMPLICIT || in->mod[0] || in->mod[1] || in->use)
        return false;
    u = &ir[in->src[0]], v = &ir[in->src[1]];
    return u->op == SGX535_FS_INPUT && v->op == SGX535_FS_INPUT && u->index == v->index &&
           u->comp == 0 && v->comp == 1 && key->varying[u->index].interp == SGX535_FS_SMOOTH &&
           !key->varying[u->index].packed && !in->imm &&
           sgx535_fs_planes(&key->sampler[in->index]) == 1 && !key->sampler[in->index].wrap[0] &&
           !key->sampler[in->index].wrap[1] && !key->sampler[in->index].linear &&
           !key->sampler[in->index].lod_select && !clamps_gradients(&key->sampler[in->index]) &&
           !key->sampler[in->index].stride_levels && !key->sampler[in->index].depth_levels &&
           !key->sampler[in->index].apron;
}

/* OUT: KEY with each sRGB unit whose form asks for USE reading as its storage. Returns those
 * units. */
static uint16_t sgx535_fs_decoded_units(const struct sgx535_fs_instruction *ir, uint32_t count,
                                        const struct sgx535_fs_key *key, struct sgx535_fs_key *out)
{
    uint16_t units = 0;
    for (uint32_t i = 0; i < count; i++) {
        /* another instruction's index is not a unit */
        const struct sgx535_fs_sampler *s =
            ir[i].op == SGX535_FS_TEX ? &key->sampler[ir[i].index] : NULL;
        if (s && s->result == SGX535_FS_RESULT_U16X4 &&
            (s->decode == SGX535_FS_DECODE_ALWAYS ||
             (s->decode == SGX535_FS_DECODE_DEPENDENT && !sgx535_fs_direct(ir, key, 0, &ir[i]))))
            units = (uint16_t)(units | 1u << ir[i].index);
    }
    *out = *key;
    for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        if ((uint32_t)units >> u & 1u) {
            out->sampler[u].result = key->sampler[u].storage;
            out->sampler[u].linear = key->sampler[u].decode_linear;
        }
    return units;
}

/* DST = the F32 sRGB channel in temporary SRC as linear. False: out of constants or code. */
static bool srgb_decode(struct emitter *e, struct sgx535_use_operand dst,
                        struct sgx535_use_operand src)
{
    /* IEC 61966-2-1: c < 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055)^2.4 */
    static const uint32_t bits[5] = {0x3f72a76eu /* 1 / 1.055 */, 0x3d558919u /* 0.055 / 1.055 */,
                                     0x4019999au /* 2.4 */, 0x3d9e8391u /* 1 / 12.92 */,
                                     0x3d25aee6u /* 0.04045 */};
    struct sgx535_use_operand k[5];
    for (unsigned c = 0; c < 5; c++)
        if (!literal(e, bits[c], &k[c]))
            return false;
    return op3(e, SGX535_USE_FMAD, dst, src, k[0], k[1]) &&
           op3(e, SGX535_USE_FLOG, dst, none, dst, none) &&
           op3(e, SGX535_USE_FMAD, dst, dst, k[2], ZERO) &&
           op3(e, SGX535_USE_FEXP, dst, none, dst, none) &&
           compare(e, SGX535_USE_TEST_LT, src, k[4]) &&
           emit(e, (struct sgx535_use_instruction){
                       .opcode = SGX535_USE_FMAD, .pred = 1, .dst = dst, .src = {src, k[3], ZERO}});
}

static unsigned sample_words(const struct sgx535_fs_sampler *s)
{
    return s->result == SGX535_FS_RESULT_U16X4 ? 2u : sgx535_fs_planes(s);
}

/* Marks in READ the varyings that the USE reads. Returns whether it reads the position. */
static bool use_inputs(const struct emitter *e, bool read[SGX535_FS_MAX_VARYINGS])
{
    bool position = false;
    memset(read, 0, SGX535_FS_MAX_VARYINGS * sizeof(*read));
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        const unsigned n = sgx535_fs_sources(in);
        const bool direct = sgx535_fs_direct(e->ir, e->key, e->decoded, in);
        for (unsigned s = 0; s < n; s++)
            if (e->ir[in->src[s]].op == SGX535_FS_INPUT && !(direct && s < 2))
                read[e->ir[in->src[s]].index] = true;
        position |= in->op == SGX535_FS_SYSTEM && in->index <= SGX535_FS_FRAG_W;
    }
    return position;
}

/* Which reads the pixel PDS issues and which units the USE decodes: every direct read, as far as
 * the iterations and outputs go beside the USE's inputs and a visibility test's ZABS. The rest are
 * the USE's, the cheapest first: one of a unit that is no gamma read (the USE decodes it, or has no
 * form for it), on a varying the USE reads already (an issue saved) or else on the one with the most
 * reads (its next ones then save an issue each). It ends: ten varyings, the position and ZABS fit. */
static void assign_reads(struct emitter *e)
{
    const struct sgx535_fs_key *key = e->key;
    bool kill = false, depth = false;
    for (uint32_t i = 0; i < e->count; i++) {
        kill |= e->ir[i].op == SGX535_FS_KILL;
        depth |= e->ir[i].op == SGX535_FS_OUTPUT && e->ir[i].index == SGX535_FS_DEPTH;
    }
    for (;;) {
        bool read[SGX535_FS_MAX_VARYINGS];
        uint32_t direct[SGX535_FS_MAX_VARYINGS] = {0}, reads = 0, best = 0, at = 0;
        e->decoded = sgx535_fs_decoded_units(e->ir, e->count, key, &e->decoded_key);
        /* Gradients inside control flow do not serve the clamp: a sampler with a nested read that
         * needs them keeps the unit's own LOD everywhere, without the clamps' fractions, as one with
         * any nested read does in per-pixel flow. A clamp of the reads at a LOD alone stays beside
         * the others. */
        for (uint32_t i = 0; i < e->count; i++) {
            if (e->ir[i].op != SGX535_FS_TEX || !e->nest[i])
                continue;
            struct sgx535_fs_sampler *s = &e->decoded_key.sampler[e->ir[i].index];
            if (e->ir[i].comp == SGX535_FS_TEX_LOD ? e->out->per_instance : clamps_gradients(s))
                s->fractional_lod_clamp = 0;
        }
        e->key = &e->decoded_key;
        uint32_t issues =
            (use_inputs(e, read) ? 1u : 0u) + (key->zabs || (kill && !depth) ? 1u : 0u);
        for (uint32_t v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
            issues += read[v];
        for (uint32_t i = 0; i < e->count; i++)
            if (sgx535_fs_direct(e->ir, e->key, e->decoded, &e->ir[i]))
                reads++, direct[e->ir[e->ir[i].src[0]].index]++;
        if (sgx535_fs_issues_fit(issues + reads, reads))
            return;
        for (uint32_t i = 0; i < e->count; i++) {
            if (!sgx535_fs_direct(e->ir, e->key, e->decoded, &e->ir[i]))
                continue;
            const struct sgx535_fs_instruction *in = &e->ir[i];
            const uint32_t v = e->ir[in->src[0]].index,
                           rank = (read[v] ? SGX535_FS_MAX_INSTRUCTIONS : direct[v]) +
                                  (key->sampler[in->index].result == SGX535_FS_RESULT_U16X4
                                       ? 0u
                                       : 2u * SGX535_FS_MAX_INSTRUCTIONS);
            if (rank > best)
                best = rank, at = i;
        }
        writable_ir(e)[at].use = 1;
    }
}

/* The pixel PDS issues and the PA layout: varyings for the USE, position,
 * then the direct texture reads. Every issue follows the one before it
 * directly, odd or even: the texture
 * results a dword each and a gamma read's two, and the ZABS the epilogue adds:
 * `pcoeff pa0, pa2` after a one-dword texel in pa0 (ZABS at pa1). Rounding
 * the varyings up to an even start would leave a gap the hardware does not,
 * and a texel read behind it would be read one register past its own. */
static enum sgx535_fs_status iterations(struct emitter *e)
{
    struct sgx535_fs_program *p = e->out;
    bool read[SGX535_FS_MAX_VARYINGS];
    const bool position = use_inputs(e, read);
    uint32_t pa = 0;
    for (uint32_t v = 0; v < SGX535_FS_MAX_VARYINGS; v++) {
        const struct sgx535_fs_varying *var = &e->key->varying[v];
        if (!read[v])
            continue;
        if (var->interp > SGX535_FS_FLAT)
            return fail(e, 0, "varying", SGX535_FS_ERR_UNSUPPORTED);
        /* a packed colour is one dword (docs/internals/compiler/fragment.md#fragment-backend) */
        const uint8_t dwords = var->packed ? 1u : var->components;
        e->varying_pa[v] = (uint8_t)pa;
        p->iteration[p->iteration_count++] = (struct sgx535_fs_iteration){
            .source = (uint8_t)(var->packed ? SGX535_FS_FROM_PACKED_V0 +
                                                  (var->packed - (uint32_t)SGX535_FS_PACKED_V0)
                                            : SGX535_FS_FROM_TC + sgx535_fs_tc(e->key, v)),
            .varying = (uint8_t)v,
            .components = var->components,
            .interp = var->interp,
            .pa = (uint8_t)pa,
            .dwords = dwords};
        pa += dwords;
    }
    if (position) {
        e->pos_pa = (uint8_t)pa;
        p->iteration[p->iteration_count++] = sgx535_fs_iterate(SGX535_FS_FROM_POSITION, pa);
        pa += 4u;
    }
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        if (!sgx535_fs_direct(e->ir, e->key, e->decoded, in))
            continue;
        /* a gamma read brings two dwords, into pa and pa + 1 */
        const unsigned v = e->ir[in->src[0]].index;
        const uint8_t dwords = (uint8_t)sample_words(&e->key->sampler[in->index]);
        e->texture_pa[i] = (uint8_t)pa;
        p->iteration[p->iteration_count++] = (struct sgx535_fs_iteration){
            .source = (uint8_t)(SGX535_FS_FROM_TC + sgx535_fs_tc(e->key, v)),
            .varying = (uint8_t)v,
            .texture = 1,
            .sampler = (uint8_t)in->index,
            .pa = (uint8_t)pa,
            .dwords = dwords};
        pa += dwords;
    }
    /* 127: the DMS info word's PIXELSIZE field, bits 6:0 */
    if (pa > 127 || pa > target(e)->attributes[0])
        return fail(e, 0, "primary attributes", SGX535_FS_ERR_LIMIT);
    p->primary = pa;
    return SGX535_FS_OK;
}

static bool label_here(struct emitter *e, struct label *l)
{
    /* other paths join here, a back edge included: their stores may be unfenced, and p0 theirs */
    e->pending_store = e->local_store;
    e->held = 0;
    l->pc = e->out->instruction_count;
    while (l->head) {
        const uint32_t at = l->head - 1u;
        uint32_t offset;
        l->head = e->out->words[2u * at];
        if (!sgx535_use_branch_displacement(target(e)->pc_mask, at, l->pc, &offset))
            return false;
        e->out->words[2u * at] = offset;
    }
    return true;
}
static bool branch(struct emitter *e, struct label *l, uint8_t pred, bool backward)
{
    uint32_t at = e->out->instruction_count;
    uint32_t offset = 0;
    /* Hypothesis: two branches may not share an instruction pair, whatever their predicates or flow
     * mode, so a branch right after one at an even index is padded. The link keeps the body's
     * parity (fs_epilogue.c, visibility()). */
    if ((at & 1u) && e->branch_end == at &&
        !emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_NOP}))
        return false;
    at = e->out->instruction_count;
    e->branch_end = at + 1u;
    if (backward && !sgx535_use_branch_displacement(target(e)->pc_mask, at, l->pc, &offset))
        return false;
    if (!emit(e, (struct sgx535_use_instruction){
                     .opcode = SGX535_USE_BR, .pred = pred, .immediate = offset}))
        return false;
    e->held = 0; /* no predicate lives across a branch (fs_flow.c) */
    if (!backward) {
        e->out->words[2u * at] = l->head;
        l->head = at + 1u;
    }
    return true;
}

static void retire(struct emitter *e, uint32_t i)
{
    for (uint32_t k = 0; k < e->owned_count;) {
        uint16_t v = e->owned[k];
        if (e->last[v] <= i) {
            for (unsigned r = 0; r < (e->span[v] ? e->span[v] : 1u); r++)
                release(e, e->value[v].number + r);
            e->owned[k] = e->owned[--e->owned_count];
        } else
            k++;
    }
    for (uint32_t k = 0; k < SGX535_FS_MAX_VARS; k++)
        if (e->var_reg[k] != NO_REG && e->var_last[k] <= i) {
            release(e, e->var_reg[k]);
            e->var_reg[k] = NO_REG;
        }
}

/* A temporary for value I: beside the other coordinate of its read, for which the first of the two
 * keeps one. It is given out once: by the time fog_body() makes a coordinate again, another value
 * may have it. */
static int value_temp(struct emitter *e, uint32_t i)
{
    if (!e->beside[i])
        return temp(e);
    if (e->kept[i]) {
        const int kept = e->kept[i] - 1;
        e->kept[i] = 0;
        return kept;
    }
    const int first = temps(e, 2);
    if (first < 0)
        return first;
    e->kept[e->beside[i] - 1u] = (uint8_t)(first + (e->upper[i] ? 1 : 2));
    return first + e->upper[i];
}

static bool define(struct emitter *e, uint32_t i, struct sgx535_use_operand *dst)
{
    const int t = value_temp(e, i);
    if (t < 0)
        return false;
    *dst = TEMP(t);
    e->value[i] = *dst;
    e->owned[e->owned_count++] = (uint16_t)i;
    return true;
}

static bool own_register(struct emitter *e, uint8_t *reg)
{
    int t;
    if (*reg != NO_REG)
        return true;
    t = temp(e);
    if (t < 0)
        return false;
    *reg = (uint8_t)t;
    return true;
}
static bool var_register(struct emitter *e, uint32_t k)
{
    return own_register(e, &e->var_reg[k]);
}

/* At an outermost LOOP: takes the temporaries of the VARs and outputs first touched inside it.
 * Taken at that touch instead, one that an earlier instruction of the body released would be
 * written again by that instruction in the next round. */
static bool loop_registers(struct emitter *e, uint32_t i)
{
    if (e->ir[i].op != SGX535_FS_LOOP || e->outer_loop[i] != i)
        return true;
    for (uint32_t k = 0; k < SGX535_FS_MAX_VARS; k++)
        if (e->var_first[k] == i && !var_register(e, k))
            return false;
    for (uint32_t k = 0; k < 5; k++)
        if (e->output_loop[k] == i && !e->output_top[k] && !own_register(e, &e->output_reg[k]))
            return false;
    return true;
}

/* DST = |A B + C| D + F. */
static bool fold(struct emitter *e, struct sgx535_use_operand dst, struct sgx535_use_operand a,
                 struct sgx535_use_operand b, struct sgx535_use_operand c,
                 struct sgx535_use_operand d, struct sgx535_use_operand f)
{
    return op3(e, SGX535_USE_FMAD, dst, a, b, c) &&
           copy(e, 0, dst, (struct sgx535_use_operand){dst.bank, dst.number, SGX535_USE_ABS}) &&
           op3(e, SGX535_USE_FMAD, dst, dst, d, f);
}

/* DST = fract(C), or 1 - |2 fract(C / 2) - 1| (docs/hardware/3d.md#texture-memory). */
static bool wrap(struct emitter *e, struct sgx535_use_operand dst, struct sgx535_use_operand c,
                 uint8_t mode)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    struct sgx535_use_operand half, two;
    if (mode == SGX535_FS_WRAP_REPEAT)
        return op3(e, SGX535_USE_FFRC, dst, none, c, c);
    if (!r_or_pa(&c)) { /* fmad's src0 */
        if (!copy(e, 0, dst, c))
            return false;
        c = dst;
    }
    if (!literal(e, UINT32_C(0x3f000000), &half) || !literal(e, UINT32_C(0x40000000), &two))
        return false;
    return op3(e, SGX535_USE_FMAD, dst, c, half, ZERO) &&
           op3(e, SGX535_USE_FFRC, dst, none, dst, dst) &&
           fold(e, dst, dst, two, minus_one, minus_one, ONE);
}

/* DST = (b2 65536 + b1 256 + b0) / (2^24 - 1): each byte unpacks to b / 255, so its weight is 255
 * times its place value over 2^24 - 1. V's lane 2 is read last, so DST may be V. */
static bool depth24(struct emitter *e, struct sgx535_use_operand dst, struct sgx535_use_operand v)
{
    static const uint32_t weight[3] = {UINT32_C(0x377f0001), UINT32_C(0x3b7f0001),
                                       UINT32_C(0x3f7f0001)};
    struct sgx535_use_operand w[3];
    const int a = temp(e), b = a < 0 ? -1 : temp(e);
    bool ok = b >= 0;
    for (unsigned k = 0; ok && k < 3; k++)
        ok = literal(e, weight[k], &w[k]);
    for (unsigned k = 0; ok && k < 3; k++)
        ok = emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_UNPCKF32U8,
                                                     .scale = 1,
                                                     .mask = (uint8_t)k,
                                                     .dst = TEMP(b),
                                                     .src = {none, v, none}}) &&
             emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                     .dst = k == 2 ? dst : TEMP(a),
                                                     .src = {TEMP(b), w[k], k ? TEMP(a) : ZERO}});
    if (a >= 0)
        release(e, (uint32_t)a);
    if (b >= 0)
        release(e, (uint32_t)b);
    return ok;
}

/* Channel CH (0-3; 4 zero, 5 one) of read V into DST. A channel the format lacks is 0 (G, B) or 1
 * (A). */
static bool channel(struct emitter *e, struct sgx535_use_operand dst, struct sgx535_use_operand v,
                    uint8_t result, bool compared, unsigned ch)
{
    static const uint8_t bgra[4] = {2, 1, 0, 3}, count[] = {4, 1, 2, 1, 1, 4, 4, 1, 4};
    uint8_t format = 0, lane = 0;
    if (ch >= (compared ? 1u : count[result]))
        return copy(e, 0, dst, ch == 3 || ch == 5 ? ONE : ZERO);
    if (result == SGX535_FS_RESULT_D24S8 && !compared)
        return depth24(e, dst, v);
    if (compared || result == SGX535_FS_RESULT_F32)
        return copy(e, 0, dst, v);
    if (result == SGX535_FS_RESULT_F32X4)
        return copy(e, 0, dst, TEMP(v.number + ch));
    if (result == SGX535_FS_RESULT_U8X4)
        lane = bgra[ch];
    else if (result == SGX535_FS_RESULT_U8 || result == SGX535_FS_RESULT_U88)
        lane = (uint8_t)ch;
    else if (result == SGX535_FS_RESULT_U16)
        format = 3;
    else if (result == SGX535_FS_RESULT_U16X4) /* R in dword 1's low half, G dword 0's high */
        format = 3, v.number = (uint8_t)(v.number + (ch == 0 || ch == 3)),
        lane = (uint8_t)(ch % 2u ? 2u : 0u);
    else
        format = 5, v.number = (uint8_t)(v.number + ch / 2u), lane = (uint8_t)(2u * (ch % 2u));
    return emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_UNPCKF32U8,
                                                   .scale = format != 5,
                                                   .format = format,
                                                   .mask = lane,
                                                   .dst = dst,
                                                   .src = {none, v, none}});
}

/* channel() of a read whose unit is DECODED: sRGB's colour as linear, not its alpha. */
static bool decoded_channel(struct emitter *e, struct sgx535_use_operand dst,
                            struct sgx535_use_operand v, uint8_t result, bool decoded, unsigned ch)
{
    if (!decoded || ch >= (result == SGX535_FS_RESULT_U8X4 ? 3u : 1u))
        return channel(e, dst, v, result, false, ch);
    const int t = temp(e);
    const bool ok =
        t >= 0 && channel(e, TEMP(t), v, result, false, ch) && srgb_decode(e, dst, TEMP(t));
    release_span(e, t, 1);
    return ok;
}

static bool clamp_range(struct emitter *e, struct sgx535_use_operand dst,
                        struct sgx535_use_operand value, struct sgx535_use_operand min,
                        struct sgx535_use_operand max)
{
    return op3(e, SGX535_USE_FMAX, dst, none, value, min) &&
           op3(e, SGX535_USE_FMIN, dst, none, dst, max);
}

static bool clamp01(struct emitter *e, struct sgx535_use_operand dst,
                    struct sgx535_use_operand value)
{
    return clamp_range(e, dst, value, ZERO, ONE);
}

/* Whether IN compares: a read of a shadow sampler, whose state has a function. A plain sampler's
 * read under such a state has no reference and returns the depth. */
static bool compares(const struct sgx535_fs_instruction *in, const struct sgx535_fs_sampler *s)
{
    return in->imm && s->compare;
}

/* GL's functions (compare - 1) as USE tests of ref - depth */
static const uint8_t shadow_tests[8] = {0,
                                        SGX535_USE_TEST_LT,
                                        SGX535_USE_TEST_EQ,
                                        SGX535_USE_TEST_LE,
                                        SGX535_USE_TEST_GT,
                                        SGX535_USE_TEST_NE,
                                        SGX535_USE_TEST_GE};

/* The reference clamped to [0, 1] in a new temporary; -1 for NEVER and ALWAYS, which read none. */
static bool shadow_reference(struct emitter *e, uint32_t i, int *reference)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const unsigned r = in->dim + (in->comp != SGX535_FS_TEX_IMPLICIT ? 1u : 0u),
                   func = e->key->sampler[in->index].compare - 1u;
    *reference = func == 0 || func == 7 ? -1 : temp(e);
    return func == 0 || func == 7 ||
           (*reference >= 0 &&
            clamp01(e, TEMP((uint32_t)*reference), operand(e, in->src[r], in->mod[r])));
}

static bool shadow_pass(struct emitter *e, unsigned func, int reference,
                        struct sgx535_use_operand depth, struct sgx535_use_operand dst)
{
    if (reference < 0)
        return copy(e, 0, dst, func ? ONE : ZERO);
    return compare(e, shadow_tests[func], TEMP((uint32_t)reference), depth) &&
           copy(e, 0, dst, ZERO) && copy(e, 1, dst, ONE);
}

/* The border depth of IN's sampler: the border colour's component that the swizzle reads channel 0
 * from. Its SA; -1 where none is left. */
static int border_depth(struct emitter *e, const struct sgx535_fs_instruction *in)
{
    const uint8_t *swizzle = e->key->sampler[in->index].swizzle;
    unsigned k = 0;
    while (k < 3 && swizzle[k] != SGX535_FS_SWIZZLE_R &&
           (k || swizzle[k] != SGX535_FS_SWIZZLE_SAME))
        k++;
    return constant(e, SGX535_FS_CONSTANT_BORDER, (uint32_t)in->index << 2 | k);
}

/* The pass of the texel in V, in V. Where the outside flag O is 1.0 the border depth is compared (O
 * is NULL without a border). */
static bool shadow(struct emitter *e, uint32_t i, struct sgx535_use_operand v,
                   const struct sgx535_use_operand *o)
{
    const struct sgx535_fs_sampler *s = &e->key->sampler[e->ir[i].index];
    const unsigned func = s->compare - 1u;
    int reference = -1;
    bool ok = true;
    e->compared[i] = true;
    if (func != 0 && func != 7) {
        const int border = o ? border_depth(e, &e->ir[i]) : 0;
        ok = border >= 0 &&
             (s->result == SGX535_FS_RESULT_F32 || channel(e, v, v, s->result, false, 0)) &&
             (!o || (compare(e, SGX535_USE_TEST_GT, *o, ZERO) &&
                     copy(e, 1, v, reg(SGX535_USE_SA, (uint32_t)border))));
    }
    ok = ok && shadow_reference(e, i, &reference) && shadow_pass(e, func, reference, v, v);
    if (reference >= 0)
        release(e, (uint32_t)reference);
    return ok;
}

/* Whether axis K takes the border colour outside [0, 1]. GL_CLAMP does only under a bilinear read:
 * under a nearest one it is the hardware's clamp to the edge. */
static bool border_axis(const struct sgx535_fs_sampler *s, unsigned k)
{
    return s->wrap[k] == SGX535_FS_WRAP_BORDER || (s->linear && s->wrap[k] == SGX535_FS_WRAP_CLAMP);
}

static bool bordered(const struct sgx535_fs_sampler *s)
{
    return border_axis(s, 0) || border_axis(s, 1) || border_axis(s, 2);
}

static bool use_wrap(uint8_t mode)
{
    return mode == SGX535_FS_WRAP_REPEAT || mode == SGX535_FS_WRAP_MIRRORED;
}

/* A border texel is where floor(c N) is outside [0, N). Comparing c itself keeps tiny negative
 * coordinates and the upper end. */
static bool nearest_border_flag(struct emitter *e, const struct sgx535_fs_sampler *s, unsigned axes,
                                uint32_t base, struct sgx535_use_operand o)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    bool ok = copy(e, 0, o, ZERO);
    for (unsigned k = 0; ok && k < axes; ++k) {
        if (!border_axis(s, k))
            continue;
        ok = compare(e, SGX535_USE_TEST_LT, TEMP(base + k), ZERO) && copy(e, 1, o, ONE) &&
             compare(e, SGX535_USE_TEST_GE, TEMP(base + k), ONE) && copy(e, 1, o, ONE);
    }
    return ok && emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                         .dst = TEMP(o.number + 1u),
                                                         .src = {o, minus_one, ONE}});
}

/* O = 1.0 when a bordered axis' coordinate is outside [0, 1] (|c - 1/2| > 1/2), else 0.0, and 1 - O
 * in the next temporary, both exact. */
static bool border_flag(struct emitter *e, const struct sgx535_fs_sampler *s, unsigned from,
                        unsigned axes, uint32_t base, struct sgx535_use_operand o)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    const struct sgx535_use_operand flag = TEMP(o.number + 1u);
    struct sgx535_use_operand half;
    bool ok = literal(e, UINT32_C(0xbf000000), &half), first = true;
    for (unsigned k = from; ok && k < axes; k++) {
        const struct sgx535_use_operand d = first ? o : flag;
        if (!border_axis(s, k))
            continue;
        ok = fold(e, d, TEMP(base + k), ONE, half, ONE, half) &&
             (first || emit(e, (struct sgx535_use_instruction){
                                   .opcode = SGX535_USE_FMAX, .dst = o, .src = {none, o, d}}));
        first = false;
    }
    return ok && compare(e, SGX535_USE_TEST_GT, o, ZERO) && copy(e, 0, o, ZERO) &&
           copy(e, 1, o, ONE) &&
           emit(e, (struct sgx535_use_instruction){
                       .opcode = SGX535_USE_FMAD, .dst = flag, .src = {o, minus_one, ONE}});
}

/* An smp's coordinates that are consecutive components of one varying (any first one: the
 * linker packs two vec2 coordinates into one slot), without modifiers, a wrap or an apron map
 * in USE: read where the pixel PDS put them, so an implicit or biased
 * LOD's gradient sees the whole quad's values with no copy into temporaries (the unit's LOD
 * from copied coordinates is GL's as well, container_unit_texture). */
static bool iterated_coordinates(const struct emitter *e, const struct sgx535_fs_instruction *in)
{
    const struct sgx535_fs_sampler *s = &e->key->sampler[in->index];
    const struct sgx535_fs_instruction *first = &e->ir[in->src[0]];
    if (s->padded_volume || s->apron)
        return false;
    for (unsigned c = 0; c < in->dim; c++) {
        const struct sgx535_fs_instruction *u = &e->ir[in->src[c]];
        if (u->op != SGX535_FS_INPUT || u->index != first->index || u->comp != first->comp + c ||
            in->mod[c] || s->wrap[c] || e->key->varying[u->index].packed)
            return false;
    }
    return true;
}
static struct sgx535_use_operand iterated_pa(const struct emitter *e,
                                             const struct sgx535_fs_instruction *in)
{
    const struct sgx535_fs_instruction *first = &e->ir[in->src[0]];
    return reg(SGX535_USE_PA, (uint32_t)e->varying_pa[first->index] + first->comp);
}

/* The PA registers of a smooth F32 varying that no later instruction or output reads. Texture
 * results and the position occupy other ranges. */
static int dead_varying_primary(const struct emitter *e, uint32_t at)
{
    if (e->nest[at])
        return -1;
    for (unsigned k = 0; k < e->out->iteration_count; k++) {
        const struct sgx535_fs_iteration *it = &e->out->iteration[k];
        const unsigned v = it->varying;
        if (it->texture || v == SGX535_FS_NO_VARYING)
            continue;
        const struct sgx535_fs_varying *var = &e->key->varying[v];
        bool live = false;
        if (var->interp != SGX535_FS_SMOOTH || var->packed || var->components < 2)
            continue;
        for (uint32_t j = 0; j < e->count; j++)
            if (e->ir[j].op == SGX535_FS_INPUT && e->ir[j].index == v)
                live |= j >= at || e->last[j] >= at;
        if (!live)
            return it->pa;
    }
    return -1;
}

static void own_value(struct emitter *e, uint32_t i, uint32_t value, unsigned span)
{
    e->value[i] = TEMP(value);
    e->span[i] = (uint8_t)span;
    e->owned[e->owned_count++] = (uint16_t)i;
}

/* ---- reads filtered in USE ---- */
/* Contiguous constants of KIND at values W, W | 1 and so on: a texture's words. */
static int texture_words(struct emitter *e, uint32_t kind, uint32_t w)
{
    const int sa = constant(e, kind, w);
    for (unsigned k = 1; k < target(e)->sampler_words; k++)
        if (sa < 0 || constant(e, kind, w | k) != sa + (int)k)
            return -1;
    return sa;
}

/* The SA of the state words that the read IN takes from its unit, per plane. */
static uint8_t *state_words(struct emitter *e, const struct sgx535_fs_instruction *in)
{
    return e->sampler_sa[in->comp == SGX535_FS_TEX_LOD][in->index];
}

/* One nearest read per plane into contiguous words from DST, with CDIM + 1 coordinates and LODM's
 * mode at LOD 0. The caller waits before the first use of a result. */
static bool sample_planes(struct emitter *e, uint32_t i, struct sgx535_use_operand dst,
                          struct sgx535_use_operand coordinates, const uint8_t *sa, unsigned planes,
                          unsigned cdim, unsigned lodm, uint8_t bank)
{
    bool ok = true;
    for (unsigned p = 0; p < planes; p++) {
        struct sgx535_use_operand word = dst;
        word.number = (uint8_t)(word.number + p);
        ok = ok && wait_to_issue(e, i) &&
             emit(e, (struct sgx535_use_instruction){
                         .opcode = SGX535_USE_SMP,
                         .cdim = (uint8_t)cdim,
                         .lodm = (uint8_t)lodm,
                         .dst = word,
                         .src = {coordinates, reg(bank, sa[p]), lodm ? ZERO : none}});
        issued(e, i);
    }
    return ok;
}

/* INSIDE = the weight of the texel of a bilinear tap at CH, before any clamp; R_IN is the slice's R
 * flag, or -1 where R takes no border. */
static bool tap_inside(struct emitter *e, const struct sgx535_fs_sampler *s, uint32_t ch,
                       uint32_t flag, int r_in, uint32_t inside)
{
    if (!border_axis(s, 0) && !border_axis(s, 1))
        return copy(e, 0, TEMP(inside), TEMP((uint32_t)r_in));
    return border_flag(e, s, 0, 2, ch, TEMP(flag)) &&
           (r_in < 0 ? copy(e, 0, TEMP(inside), TEMP(flag + 1u))
                     : op3(e, SGX535_USE_FMAD, TEMP(inside), TEMP(flag + 1u), TEMP((uint32_t)r_in),
                           ZERO));
}

/* Maps a normalized coordinate to the centres of the stored volume's logical texels: by the level's
 * scale, lowest and highest centre at MAP (three per axis), or by the VOLUME_SCALE constants. */
static bool padded_volume_coordinate(struct emitter *e, uint32_t sampler, unsigned axis,
                                     struct sgx535_use_operand x,
                                     const struct sgx535_use_operand *map)
{
    struct sgx535_use_operand k[3];
    for (unsigned part = 0; part < 3; part++) {
        const int sa =
            map ? 0 : constant(e, SGX535_FS_CONSTANT_VOLUME_SCALE, sampler << 4 | axis << 2 | part);
        if (sa < 0)
            return false;
        k[part] = map ? map[3u * axis + part] : reg(SGX535_USE_SA, (uint32_t)sa);
    }
    return op3(e, SGX535_USE_FMAD, x, x, k[0], ZERO) && op3(e, SGX535_USE_FMAX, x, none, x, k[1]) &&
           op3(e, SGX535_USE_FMIN, x, none, x, k[2]);
}

static bool apron_coordinate(struct emitter *e, uint32_t sampler, unsigned axis,
                             struct sgx535_use_operand x)
{
    struct sgx535_use_operand k[2];
    for (unsigned part = 0; part < 2; part++) {
        const int sa = constant(e, SGX535_FS_CONSTANT_APRON, sampler << 2 | axis << 1 | part);
        if (sa < 0)
            return false;
        k[part] = reg(SGX535_USE_SA, (uint32_t)sa);
    }
    return op3(e, SGX535_USE_FMAD, x, x, k[0], k[1]);
}

static uint32_t depth_float_bits(float value)
{
    uint32_t word;
    memcpy(&word, &value, sizeof(word));
    return word;
}

/* EDGE = where the read IN passes to level K >= 1 under GL's nearest rule, lambda > K - 1/2: in rho
 * squared, 2 * 4^(K - 1), or for a read at a LOD of its own in that LOD. */
static bool level_edge(struct emitter *e, const struct sgx535_fs_instruction *in, unsigned k,
                       struct sgx535_use_operand *edge)
{
    return literal(e,
                   in->comp == SGX535_FS_TEX_LOD ? depth_float_bits((float)k - 0.5f)
                                                 : UINT32_C(0x40000000) + ((k - 1u) << 24),
                   edge);
}

/* A bilinear read in USE: the four texel centres around (u w - 1/2, v h - 1/2) are read nearest at
 * level 0 through the words at TAP_SA, decoded and weighted
 * (docs/internals/compiler/fragment.md#filtering-in-use). The value is four temporaries; a bordered
 * read adds the taps' outside weight and their inside one, for the border colour's share at its TEXC.
 * A shadow read compares each tap and blends the passes, and takes the border depth's share itself,
 * so its TEXC adds none. Where NEAREST is 1.0 a depth level's read is its nearest texel's, the
 * first tap at a weight of 1. A volume of one plane is that read on two slices, blended. MAP and
 * SIZES are a padded volume level's; without MAP the VOLUME_SCALE constants serve. */
static enum sgx535_fs_status linear_texture(struct emitter *e, uint32_t i, const uint8_t *tap_sa,
                                            int minified, int rho, uint8_t bank,
                                            const struct sgx535_use_operand *sizes, int *result,
                                            const struct sgx535_use_operand *nearest,
                                            const struct sgx535_use_operand *map)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const struct sgx535_fs_sampler *s = &e->key->sampler[in->index];
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    const unsigned dim = in->dim, planes = sgx535_fs_planes(s);
    const bool volume = dim == 3, border = bordered(s), r_border = volume && border_axis(s, 2),
               compared = compares(in, s);
    const unsigned span = border ? 6u : 4u, func = s->compare - 1u;
    if (dim != 2 && (!volume || planes != 1))
        return fail(e, i, "a bilinear read other than 2D", SGX535_FS_ERR_UNSUPPORTED);
    /* x, y (z), their fractions and the sizes' reciprocals; the taps' planes; a channel of each
     * tap, a volume's R centre in the third; the value; the inside flags and one tap's flag; a
     * volume's second slice and a bordered R's flag */
    const int at = temps(e, 3u * dim), tap = at < 0 ? -1 : temps(e, 4u * planes),
              ch = tap < 0 ? -1 : temps(e, 4), value = ch < 0 ? -1 : temps(e, span),
              inside = !border || value < 0 ? -1 : temps(e, 4),
              flag = inside < 0 ? -1 : temps(e, 2),
              slice = !volume || value < 0 || (border && flag < 0) ? -1 : temps(e, span),
              r_in = !r_border || slice < 0 ? -1 : temp(e);
    const uint32_t fraction = (uint32_t)at + dim, reciprocal = (uint32_t)at + 2u * dim;
    int reference = -1;
    const bool referenced = value >= 0 && (!compared || shadow_reference(e, i, &reference));
    struct sgx535_use_operand half = ZERO, three_halves = ZERO, minus_half = ZERO;
    bool ok = referenced && (!border || flag >= 0) && (!volume || slice >= 0) &&
              (!r_border || r_in >= 0) && literal(e, UINT32_C(0x3f000000), &half) &&
              literal(e, UINT32_C(0x3fc00000), &three_halves) &&
              literal(e, UINT32_C(0xbf000000), &minus_half);
    for (unsigned k = 0; ok && k < dim; k++) {
        const int sa =
            sizes ? 0 : constant(e, SGX535_FS_CONSTANT_TEXSIZE, (uint32_t)in->index << 2 | k);
        const struct sgx535_use_operand x = TEMP((uint32_t)at + k), f = TEMP(fraction + k);
        const struct sgx535_use_operand size = sizes ? sizes[k] : reg(SGX535_USE_SA, (uint32_t)sa);
        /* x = u w - 1/2, its fraction, x - fraction, 1 / w */
        ok =
            sa >= 0 && copy(e, 0, x, operand(e, in->src[k], in->mod[k])) &&
            (s->wrap[k] != SGX535_FS_WRAP_CLAMP || (op3(e, SGX535_USE_FMAX, x, none, x, ZERO) &&
                                                    op3(e, SGX535_USE_FMIN, x, none, x, ONE))) &&
            op3(e, SGX535_USE_FMAD, x, x, size, minus_half) &&
            (!nearest || op3(e, SGX535_USE_FMAD, x, *nearest, half, x)) &&
            /* a nearest GL_CLAMP takes the last texel at 1, where a linear one's x ends */
            (!nearest || s->depth_min_linear == s->depth_mag_linear ||
             s->wrap[k] != SGX535_FS_WRAP_CLAMP ||
             ((sizes || copy(e, 0, TEMP(reciprocal + k), size)) &&
              op3(e, SGX535_USE_FMAD, TEMP(reciprocal + k), sizes ? size : TEMP(reciprocal + k),
                  ONE, minus_half) &&
              op3(e, SGX535_USE_FMIN, x, none, x, TEMP(reciprocal + k)))) &&
            op3(e, SGX535_USE_FFRC, f, none, x, x) && op3(e, SGX535_USE_FMAD, x, f, minus_one, x) &&
            (!nearest || (compare(e, SGX535_USE_TEST_GT, *nearest, ZERO) && copy(e, 1, f, ZERO))) &&
            op3(e, SGX535_USE_FRCP, TEMP(reciprocal + k), none, size, none);
    }
    for (unsigned j = 0; ok && j < (volume ? 2u : 1u); j++) {
        const uint32_t slice_result = (uint32_t)(j ? slice : value);
        if (volume) {
            const struct sgx535_use_operand r = TEMP((uint32_t)ch + 2u);
            /* slice z0 + j at the centre (z0 + j + 1/2) / d; the border flag before the clamp */
            ok =
                op3(e, SGX535_USE_FMAD, r, TEMP((uint32_t)at + 2u), ONE, j ? three_halves : half) &&
                op3(e, SGX535_USE_FMAD, r, r, TEMP(reciprocal + 2u), ZERO) &&
                (!r_border || (border_flag(e, s, 2, 3, (uint32_t)ch, TEMP((uint32_t)flag)) &&
                               copy(e, 0, TEMP((uint32_t)r_in), TEMP((uint32_t)flag + 1u)) &&
                               clamp01(e, r, r))) &&
                (!s->padded_volume || ((!use_wrap(s->wrap[2]) || wrap(e, r, r, s->wrap[2])) &&
                                       padded_volume_coordinate(e, in->index, 2, r, map)));
        }
        /* tap q at (x + q % 2 + 1/2, y + q / 2 + 1/2) over the sizes */
        for (unsigned q = 0; ok && q < 4; q++) {
            for (unsigned k = 0; ok && k < 2; k++) {
                const struct sgx535_use_operand c = TEMP((uint32_t)ch + k);
                ok = op3(e, SGX535_USE_FMAD, c, TEMP((uint32_t)at + k), ONE,
                         (k ? q / 2u : q % 2u) ? three_halves : half) &&
                     op3(e, SGX535_USE_FMAD, c, c, TEMP(reciprocal + k), ZERO) &&
                     (!use_wrap(s->wrap[k]) || wrap(e, c, c, s->wrap[k]));
            }
            /* the inside flag comes from the unclamped coordinates: before a volume tap clamps
             * them */
            if (volume) {
                ok = ok && (!border || tap_inside(e, s, (uint32_t)ch, (uint32_t)flag, r_in,
                                                  (uint32_t)inside + q));
                for (unsigned k = 0; ok && k < 2; k++) {
                    const struct sgx535_use_operand c = TEMP((uint32_t)ch + k);
                    ok = (!border_axis(s, k) || clamp01(e, c, c)) &&
                         (!s->padded_volume || padded_volume_coordinate(e, in->index, k, c, map));
                }
            }
            ok = ok && sample_planes(e, i, TEMP((uint32_t)tap + q * planes), TEMP((uint32_t)ch),
                                     tap_sa, planes, volume ? 2 : 1, volume ? 0 : 2, bank);
            ok = ok && (volume || !border ||
                        tap_inside(e, s, (uint32_t)ch, (uint32_t)flag, -1, (uint32_t)inside + q));
        }
        ok = ok && wait(e);
        /* across x in both rows, then across y; the inside flags' own weight last */
        for (unsigned c = 0; ok && c < (border ? 5u : 4u); c++) {
            if (compared && c && c < 4)
                continue;
            const struct sgx535_use_operand row =
                c == 4 ? TEMP((uint32_t)inside) : TEMP((uint32_t)ch);
            for (unsigned q = 0; ok && c < 4 && q < 4; q++)
                ok = decoded_channel(e, TEMP((uint32_t)ch + q), TEMP((uint32_t)tap + q * planes),
                                     s->result, (uint32_t)e->decoded >> in->index & 1u, c) &&
                     (!compared || shadow_pass(e, func, reference, TEMP((uint32_t)ch + q),
                                               TEMP((uint32_t)ch + q))) &&
                     (!border || op3(e, SGX535_USE_FMAD, TEMP((uint32_t)ch + q),
                                     TEMP((uint32_t)ch + q), TEMP((uint32_t)inside + q), ZERO));
            for (unsigned r = 0; ok && r < 3; r++) {
                const struct sgx535_use_operand a = TEMP(row.number + (r < 2 ? 2u * r : 0u)),
                                                b = TEMP(row.number + (r < 2 ? 2u * r + 1u : 2u)),
                                                d = r < 2 ? a
                                                          : TEMP(slice_result + (c < 4 ? c : 5u));
                ok = op3(e, SGX535_USE_FMAD, b, a, minus_one, b) &&
                     op3(e, SGX535_USE_FMAD, d, b, TEMP(fraction + (r < 2 ? 0u : 1u)), a);
            }
        }
    }
    /* the first slice toward the second by the fraction of r d - 1/2 */
    for (unsigned c = 0; ok && volume && c < (border ? 5u : 4u); c++) {
        const struct sgx535_use_operand a = TEMP((uint32_t)value + (c < 4 ? c : 5u)),
                                        b = TEMP((uint32_t)slice + (c < 4 ? c : 5u));
        ok = op3(e, SGX535_USE_FMAD, b, a, minus_one, b) &&
             op3(e, SGX535_USE_FMAD, a, b, TEMP(fraction + 2u), a);
    }
    ok = ok && (!border || op3(e, SGX535_USE_FMAD, TEMP((uint32_t)value + 4u),
                               TEMP((uint32_t)value + 5u), minus_one, ONE));
    /* plus the outside weight times the border depth's pass */
    if (ok && compared && border) {
        const int depth = border_depth(e, in);
        ok = depth >= 0 &&
             shadow_pass(e, func, reference, reg(SGX535_USE_SA, (uint32_t)depth),
                         TEMP((uint32_t)value + 5u)) &&
             op3(e, SGX535_USE_FMAD, TEMP((uint32_t)value), TEMP((uint32_t)value + 4u),
                 TEMP((uint32_t)value + 5u), TEMP((uint32_t)value));
    }
    e->compared[i] = compared;
    release_span(e, at, 3u * dim), release_span(e, tap, 4u * planes), release_span(e, ch, 4);
    release_span(e, inside, 4), release_span(e, flag, 2), release_span(e, slice, span);
    release_span(e, r_in, 1), release_span(e, reference, 1);
    if (!ok)
        return exhausted(e, i);
    if (minified >= 0) {
        /* GL's c = 0.5 for mag LINEAR under a NEAREST_MIPMAP_* min: lambda <= c, level 1's edge.
         * NaN tests false and stays minified. */
        struct sgx535_use_operand edge;
        ok = level_edge(e, in, 1, &edge) && compare(e, SGX535_USE_TEST_LE, TEMP(rho), edge);
        for (unsigned c = 0; ok && c < 4; c++)
            ok = copy(e, 1, TEMP((uint32_t)minified + c), TEMP((uint32_t)value + c));
        release(e, (uint32_t)rho);
        release_span(e, value, span);
        if (!ok)
            return exhausted(e, i);
        own_value(e, i, (uint32_t)minified, span);
        return SGX535_FS_OK;
    }
    if (result)
        *result = value;
    else
        own_value(e, i, (uint32_t)value, span);
    return SGX535_FS_OK;
}

/* The square of RATE, the Kth coordinate's along AXIS (0 x, 1 y), into the sum at RHO + AXIS. */
static bool add_rate(struct emitter *e, uint32_t rho, unsigned axis, unsigned k,
                     struct sgx535_use_operand rate)
{
    const struct sgx535_use_operand sum = TEMP(rho + axis);
    return op3(e, SGX535_USE_FMAD, sum, rate, rate, k ? sum : ZERO);
}

/* RHO = rho squared at level 0's size from the AXES coordinates at C: the larger of (dudx w)^2 +
 * (dvdx h)^2 (+ (dwdx d)^2) and the same in y. rho + 1 and SCRATCH are spent. */
static bool lod_rho(struct emitter *e, const struct sgx535_fs_instruction *in,
                    struct sgx535_use_operand c, unsigned axes, uint32_t rho, uint32_t scratch)
{
    const struct sgx535_use_operand g = TEMP(scratch);
    bool ok = true;
    for (unsigned axis = 0; ok && axis < 2; axis++)
        for (unsigned k = 0; ok && k < axes; k++) {
            const int size = constant(e, SGX535_FS_CONSTANT_TEXSIZE, (uint32_t)in->index << 2 | k);
            const struct sgx535_use_operand a = reg(c.bank, (uint32_t)c.number + k);
            ok = size >= 0 && op3(e, axis ? SGX535_USE_FDSY : SGX535_USE_FDSX, g, none, a, a) &&
                 op3(e, SGX535_USE_FMAD, g, g, reg(SGX535_USE_SA, (uint32_t)size), ZERO) &&
                 add_rate(e, rho, axis, k, g);
        }
    return ok && op3(e, SGX535_USE_FMAX, TEMP(rho), none, TEMP(rho), TEMP(rho + 1u));
}

/* rho holds rho squared, or the LOD of a read with its own, then a spare */
struct lod_read {
    bool iterated;
    int base, rho, scratch;
    struct sgx535_use_operand coordinates;
};
static bool lod_read_temps(struct emitter *e, const struct sgx535_fs_instruction *in,
                           struct lod_read *r)
{
    r->iterated = iterated_coordinates(e, in);
    r->base = r->iterated ? -1 : temps(e, 2);
    r->rho = temps(e, 2);
    r->scratch = temp(e);
    r->coordinates = r->iterated ? iterated_pa(e, in) : TEMP(r->base);
    return (r->iterated || r->base >= 0) && r->rho >= 0 && r->scratch >= 0;
}
/* Copies the coordinates with IN, before the gradients; without it wraps the copies, before the
 * read. */
static bool lod_coordinates(struct emitter *e, const struct sgx535_fs_instruction *in,
                            const struct sgx535_fs_sampler *s, const struct lod_read *r)
{
    bool ok = true;
    for (unsigned c = 0; ok && !r->iterated && c < 2; c++) {
        const struct sgx535_use_operand dst = TEMP((uint32_t)r->base + c);
        ok = in ? copy(e, 0, dst, operand(e, in->src[c], in->mod[c]))
                : !use_wrap(s->wrap[c]) || wrap(e, dst, dst, s->wrap[c]);
    }
    return ok;
}
static bool lod_read_rho(struct emitter *e, const struct sgx535_fs_instruction *in,
                         const struct lod_read *r)
{
    return lod_coordinates(e, in, NULL, r) &&
           (in->comp == SGX535_FS_TEX_LOD
                ? copy(e, 0, TEMP((uint32_t)r->rho), operand(e, in->src[2], in->mod[2]))
                : lod_rho(e, in, r->coordinates, 2, (uint32_t)r->rho, (uint32_t)r->scratch));
}

static bool lod_read_sample(struct emitter *e, uint32_t i, const struct lod_read *r,
                            struct sgx535_use_operand dst, uint32_t sa)
{
    const bool own = e->ir[i].comp == SGX535_FS_TEX_LOD;
    bool ok =
        wait(e) &&
        emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_SMP,
                                                .cdim = 1,
                                                .lodm = own ? 2 : 0,
                                                .dst = dst,
                                                .src = {r->coordinates, reg(SGX535_USE_SA, sa),
                                                        own ? TEMP((uint32_t)r->rho) : none}});
    issued(e, i);
    return ok && wait(e);
}

/* The unit's read decoded into four temporaries, then the bilinear read of level 0 through its
 * own words; linear_texture() selects by rho squared, or by a LOD of the read's own. */
static enum sgx535_fs_status lod_select_texture(struct emitter *e, uint32_t i,
                                                const struct sgx535_fs_instruction *in,
                                                const struct sgx535_fs_sampler *s)
{
    const int level0 =
        texture_words(e, SGX535_FS_CONSTANT_TEXTURE_LEVEL0, (uint32_t)in->index << 4);
    struct lod_read r;
    if (level0 < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    const bool held = lod_read_temps(e, in, &r);
    const int minified = temps(e, 4);
    if (!held || minified < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    bool ok = lod_read_rho(e, in, &r) &&
              lod_read_sample(e, i, &r, TEMP(r.scratch), state_words(e, in)[0]);
    for (unsigned c = 0; ok && c < 4; c++)
        ok = decoded_channel(e, TEMP((uint32_t)minified + c), TEMP(r.scratch), s->result, true, c);
    if (!ok)
        return exhausted(e, i);
    release(e, (uint32_t)r.rho + 1u), release(e, (uint32_t)r.scratch);
    if (!r.iterated)
        release_span(e, r.base, 2);
    const uint8_t level0_sa = (uint8_t)level0;
    return linear_texture(e, i, &level0_sa, minified, r.rho, SGX535_USE_SA, NULL, NULL, NULL, NULL);
}

/* RHO = rho squared of a padded volume read at its logical size, from its coordinates copied to C,
 * or the LOD of a read with its own. */
static bool volume_rho(struct emitter *e, const struct sgx535_fs_instruction *in, uint32_t c,
                       uint32_t rho, uint32_t scratch)
{
    bool ok = true;
    if (in->comp == SGX535_FS_TEX_LOD)
        return copy(e, 0, TEMP(rho), operand(e, in->src[3], in->mod[3]));
    for (unsigned k = 0; ok && k < 3; k++)
        ok = copy(e, 0, TEMP(c + k), operand(e, in->src[k], in->mod[k]));
    return ok && lod_rho(e, in, TEMP(c), 3, rho, scratch);
}

/* NEAR = 1 where GL's filter is NEAREST. p0 is left true where VALUE <= EDGE, which magnifies. */
static bool filter_flag(struct emitter *e, struct sgx535_use_operand near,
                        struct sgx535_use_operand value, struct sgx535_use_operand edge,
                        bool min_linear, bool mag_linear)
{
    return copy(e, 0, near, min_linear ? ZERO : ONE) &&
           compare(e, SGX535_USE_TEST_LE, value, edge) &&
           (min_linear == mag_linear || copy(e, 1, near, mag_linear ? ZERO : ONE));
}

/* One level's bilinear read in USE that takes the nearest texel alone where NEAR, a temporary this
 * read releases, is 1. */
static enum sgx535_fs_status filtered_texture(struct emitter *e, uint32_t i,
                                              const struct sgx535_fs_instruction *in, bool ok,
                                              struct sgx535_use_operand near)
{
    if (!ok)
        return exhausted(e, i);
    const enum sgx535_fs_status status =
        linear_texture(e, i, state_words(e, in), -1, -1, SGX535_USE_SA, NULL, NULL, &near, NULL);
    release(e, near.number);
    return status;
}

/* A padded volume whose min and mag filters differ. rho squared <= 1, or a LOD <= 0, magnifies;
 * NaN tests false and stays minified. */
static enum sgx535_fs_status mixed_volume_texture(struct emitter *e, uint32_t i,
                                                  const struct sgx535_fs_instruction *in,
                                                  const struct sgx535_fs_sampler *s)
{
    const bool min_linear = s->padded_volume == SGX535_FS_VOLUME_MIN_LINEAR;
    const int near = temp(e), c = near < 0 ? -1 : temps(e, 3), rho = c < 0 ? -1 : temps(e, 2),
              scratch = rho < 0 ? -1 : temp(e);
    if (scratch < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand nearest = TEMP((uint32_t)near);
    const bool ok =
        volume_rho(e, in, (uint32_t)c, (uint32_t)rho, (uint32_t)scratch) &&
        filter_flag(e, nearest, TEMP((uint32_t)rho), in->comp == SGX535_FS_TEX_LOD ? ZERO : ONE,
                    min_linear, !min_linear);
    release_span(e, c, 3), release_span(e, rho, 2), release(e, (uint32_t)scratch);
    return filtered_texture(e, i, in, ok, nearest);
}

/* LAMBDA, holding rho squared, becomes log2(rho). TINY keeps the logarithm off zero. */
static bool lod_lambda(struct emitter *e, struct sgx535_use_operand lambda,
                       struct sgx535_use_operand tiny, struct sgx535_use_operand half)
{
    return op3(e, SGX535_USE_FMAX, lambda, none, lambda, tiny) &&
           op3(e, SGX535_USE_FLOG, lambda, none, lambda, none) &&
           op3(e, SGX535_USE_FMAD, lambda, lambda, half, ZERO);
}
static bool lod_implicit(struct emitter *e, const struct sgx535_fs_instruction *in,
                         const struct lod_read *r, struct sgx535_use_operand tiny,
                         struct sgx535_use_operand half)
{
    return lod_read_rho(e, in, r) &&
           (in->comp == SGX535_FS_TEX_LOD || lod_lambda(e, TEMP(r->rho), tiny, half));
}

/* Defines I's value, every word the unit returns (two of a gamma read), and reads its 2D unit with
 * LODM (1 bias, 2 replace, 3 gradients) once the operands are set up (OK). The caller releases its
 * temporaries either way. */
static enum sgx535_fs_status smp_2d(struct emitter *e, uint32_t i, bool ok, uint8_t lodm,
                                    struct sgx535_use_operand coordinates,
                                    struct sgx535_use_operand state, struct sgx535_use_operand lod)
{
    const unsigned words = sample_words(&e->key->sampler[e->ir[i].index]);
    const int value = ok ? temps(e, words) : -1;
    if (value < 0)
        return exhausted(e, i);
    own_value(e, i, (uint32_t)value, words);
    ok = wait(e) && emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_SMP,
                                                            .cdim = 1,
                                                            .lodm = lodm,
                                                            .dst = TEMP(value),
                                                            .src = {coordinates, state, lod}});
    issued(e, i);
    return ok ? SGX535_FS_OK : exhausted(e, i);
}

static bool container_axis(struct emitter *e, const struct sgx535_fs_instruction *in,
                           const struct sgx535_fs_sampler *s, unsigned c,
                           struct sgx535_use_operand x)
{
    return (!use_wrap(s->wrap[c]) || wrap(e, x, x, s->wrap[c])) &&
           apron_coordinate(e, in->index, c, x);
}

/* Coordinate C of a container read into X, its value read in place where an FMAD's src0 takes it.
 * WRAPPED: X is the wrapped coordinate already. */
static bool container_scale(struct emitter *e, const struct sgx535_fs_instruction *in, unsigned c,
                            struct sgx535_use_operand x, bool wrapped, bool biased)
{
    struct sgx535_use_operand from = wrapped ? x : operand(e, in->src[c], in->mod[c]);
    const int scale = constant(e, SGX535_FS_CONSTANT_APRON, (uint32_t)in->index << 2 | c << 1),
              bias = !biased ? 0
                             : constant(e, SGX535_FS_CONSTANT_APRON,
                                        (uint32_t)in->index << 2 | c << 1 | 1u);
    if (scale < 0 || bias < 0)
        return false;
    if (from.mod || !r_or_pa(&from)) {
        if (!copy(e, 0, x, from))
            return false;
        from = x;
    }
    return op3(e, SGX535_USE_FMAD, x, from, reg(SGX535_USE_SA, (uint32_t)scale),
               biased ? reg(SGX535_USE_SA, (uint32_t)bias) : ZERO);
}

/* A read's GL_TEXTURE_LOD_BIAS, MIN_LOD, MAX_LOD and the greatest bias, as lod_bias_limits() takes
 * them. */
static bool lod_constants(struct emitter *e, const struct sgx535_fs_instruction *in, int lod_sa[4])
{
    bool held = true;
    for (unsigned k = 0; k < 4; k++)
        held &=
            (lod_sa[k] = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2 | k)) >= 0;
    return held;
}

/* GL combines the shader and sampler bias before the LOD clamp. */
static bool lod_bias_limits(struct emitter *e, const struct sgx535_fs_instruction *in,
                            struct sgx535_use_operand lambda, struct sgx535_use_operand bias,
                            const int lod_sa[4])
{
    const struct sgx535_use_operand max_bias = reg(SGX535_USE_SA, (uint32_t)lod_sa[3]),
                                    min_bias = {SGX535_USE_SA, (uint8_t)lod_sa[3], SGX535_USE_NEG};
    return copy(e, 0, bias,
                in->comp == SGX535_FS_TEX_BIAS ? operand(e, in->src[in->dim], in->mod[in->dim])
                                               : ZERO) &&
           op3(e, SGX535_USE_FMAD, bias, bias, ONE, reg(SGX535_USE_SA, (uint32_t)lod_sa[0])) &&
           op3(e, SGX535_USE_FMAX, bias, none, bias, min_bias) &&
           op3(e, SGX535_USE_FMIN, bias, none, bias, max_bias) &&
           op3(e, SGX535_USE_FMAD, lambda, lambda, ONE, bias) &&
           clamp_range(e, lambda, lambda, reg(SGX535_USE_SA, (uint32_t)lod_sa[1]),
                       reg(SGX535_USE_SA, (uint32_t)lod_sa[2]));
}

/* A container read on axes the unit wraps, whose LOD clamps leave the view whole: the unit's own
 * LOD, with GL's combined bias, which the words cannot carry; without one the implicit read. The
 * unit's rho from u N/P at size P is GL's at N, and its lambda GL's to 1/64, from copied
 * coordinates too (measured on the GPU). */
static enum sgx535_fs_status container_unit_texture(struct emitter *e, uint32_t i,
                                                    const struct sgx535_fs_instruction *in,
                                                    const struct sgx535_fs_sampler *s)
{
    const bool biased = in->comp == SGX535_FS_TEX_BIAS || !(s->container_unit_lod & 2u);
    int limit_sa = 0, bias_sa = 0;
    if (biased) {
        limit_sa = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2 | 3u);
        bias_sa = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2);
    }
    if (bias_sa < 0 || limit_sa < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    const int base = temps(e, 2), scratch = !biased || base < 0 ? -1 : temp(e);
    if (base < 0 || (biased && scratch < 0))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    bool ok = true;
    for (unsigned c = 0; ok && c < 2; c++)
        ok = container_scale(e, in, c, TEMP((uint32_t)base + c), false, true);
    const struct sgx535_use_operand bias = biased ? TEMP((uint32_t)scratch) : none;
    if (biased) {
        const struct sgx535_use_operand sampler_bias = reg(SGX535_USE_SA, (uint32_t)bias_sa),
                                        max_bias = reg(SGX535_USE_SA, (uint32_t)limit_sa),
                                        min_bias = {SGX535_USE_SA, (uint8_t)limit_sa,
                                                    SGX535_USE_NEG};
        if (in->comp == SGX535_FS_TEX_BIAS)
            ok = ok && copy(e, 0, bias, operand(e, in->src[in->dim], in->mod[in->dim])) &&
                 op3(e, SGX535_USE_FMAD, bias, bias, ONE, sampler_bias);
        else
            ok = ok && copy(e, 0, bias, sampler_bias);
        ok = ok && op3(e, SGX535_USE_FMAX, bias, none, bias, min_bias) &&
             op3(e, SGX535_USE_FMIN, bias, none, bias, max_bias);
    }
    const enum sgx535_fs_status status = smp_2d(e, i, ok, biased ? 1 : 0, TEMP((uint32_t)base),
                                                reg(SGX535_USE_SA, state_words(e, in)[0]), bias);
    if (biased)
        release(e, (uint32_t)scratch);
    release_span(e, base, 2);
    return status;
}

/* An implicit container read with an axis wrapped in USE and no sampler bias: the unit's gradient
 * read (smp2dgrad: dU/dx, dU/dy, dV/dx, dV/dy in four F32 registers) takes the unwrapped
 * coordinates' gradients scaled by N/P, whose rho at P is GL's at N. An axis the unit wraps takes
 * them from the coordinate it reads. */
static enum sgx535_fs_status container_grad_texture(struct emitter *e, uint32_t i,
                                                    const struct sgx535_fs_instruction *in,
                                                    const struct sgx535_fs_sampler *s)
{
    const int base = temps(e, 2), grad = temps(e, 4), scratch = temp(e);
    if (base < 0 || grad < 0 || scratch < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    bool ok = true;
    for (unsigned c = 0; ok && c < 2; c++) {
        const bool wrapped = use_wrap(s->wrap[c]);
        const struct sgx535_use_operand x = TEMP((uint32_t)base + c),
                                        g = wrapped ? TEMP((uint32_t)scratch) : x,
                                        u = operand(e, in->src[c], in->mod[c]);
        ok = container_scale(e, in, c, g, false, !wrapped) &&
             op3(e, SGX535_USE_FDSX, TEMP((uint32_t)grad + 2u * c), none, g, g) &&
             op3(e, SGX535_USE_FDSY, TEMP((uint32_t)grad + 2u * c + 1u), none, g, g);
        if (!wrapped)
            continue;
        ok = ok && wrap(e, x, u, s->wrap[c]) && container_scale(e, in, c, x, true, true);
    }
    const enum sgx535_fs_status status =
        smp_2d(e, i, ok, 3, TEMP((uint32_t)base), reg(SGX535_USE_SA, state_words(e, in)[0]),
               TEMP((uint32_t)grad));
    release(e, (uint32_t)scratch), release_span(e, grad, 4), release_span(e, base, 2);
    return status;
}

/* A container read that needs lambda in USE: a LOD clamp cuts the view, or an axis wraps in USE,
 * where the unit's LOD would see the wrap's jump, and a bias applies. The container's words can
 * carry neither (SGX535_FS_APRON_CONTAINER). A read at a LOD of its own takes that for lambda, as it
 * is where the draw has no bias and no clamp that cuts the view. */
static enum sgx535_fs_status container_texture(struct emitter *e, uint32_t i,
                                               const struct sgx535_fs_instruction *in,
                                               const struct sgx535_fs_sampler *s)
{
    struct lod_read r;
    int lod_sa[4] = {0};
    struct sgx535_use_operand tiny, half;
    if (in->dim != 2 || in->imm || s->compare || bordered(s) || sgx535_fs_planes(s) != 1 ||
        in->comp > SGX535_FS_TEX_LOD)
        return fail(e, i, "a container read other than a plain 2D one", SGX535_FS_ERR_UNSUPPORTED);
    const bool own = in->comp == SGX535_FS_TEX_LOD;
    if (!own && s->container_unit_lod && !use_wrap(s->wrap[0]) && !use_wrap(s->wrap[1]))
        return container_unit_texture(e, i, in, s);
    if (s->container_unit_lod == 3u && in->comp == SGX535_FS_TEX_IMPLICIT)
        return container_grad_texture(e, i, in, s);
    const bool limits = !own || s->container_unit_lod != 3u;
    if (limits && !lod_constants(e, in, lod_sa))
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    if (!lod_read_temps(e, in, &r) || r.iterated)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand lambda = TEMP(r.rho), bias = TEMP(r.scratch);
    bool ok = literal(e, UINT32_C(0x30800000), &tiny) && literal(e, UINT32_C(0x3f000000), &half) &&
              lod_implicit(e, in, &r, tiny, half) &&
              (!limits || lod_bias_limits(e, in, lambda, bias, lod_sa));
    for (unsigned c = 0; ok && c < 2; c++) {
        const struct sgx535_use_operand x = TEMP((uint32_t)r.base + c);
        ok = container_axis(e, in, s, c, x);
    }
    const enum sgx535_fs_status status =
        smp_2d(e, i, ok, 2, r.coordinates, reg(SGX535_USE_SA, state_words(e, in)[0]), lambda);
    release_span(e, r.rho, 2), release(e, (uint32_t)r.scratch), release_span(e, r.base, 2);
    return status;
}

/* A fractional LOD clamp of a colour read: the full view at an explicit LOD, biased and clamped in
 * USE, which leaves the image and mip filters to the unit. */
static enum sgx535_fs_status color_lod_texture(struct emitter *e, uint32_t i,
                                               const struct sgx535_fs_instruction *in,
                                               const struct sgx535_fs_sampler *s)
{
    const bool biased = in->comp == SGX535_FS_TEX_BIAS || !(s->fractional_lod_clamp & 1u);
    const int state = texture_words(e, SGX535_FS_CONSTANT_TEXTURE_LOD, (uint32_t)in->index << 4);
    int lod_sa[4] = {0};
    bool held = state >= 0;
    for (unsigned k = biased ? 0 : 1; held && k < (biased ? 4u : 3u); k++)
        held = (lod_sa[k] = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2 | k)) >= 0;
    if (!held)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    struct lod_read r;
    if (!lod_read_temps(e, in, &r))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand lambda = TEMP(r.rho);
    bool ok = true;
    if (in->comp == SGX535_FS_TEX_LOD) {
        ok = lod_coordinates(e, in, NULL, &r);
        ok = ok && copy(e, 0, lambda, operand(e, in->src[2], in->mod[2]));
    } else {
        struct sgx535_use_operand tiny, half;
        ok = literal(e, UINT32_C(0x30800000), &tiny) && literal(e, UINT32_C(0x3f000000), &half) &&
             lod_implicit(e, in, &r, tiny, half);
    }
    ok = ok && (biased ? lod_bias_limits(e, in, lambda, TEMP(r.scratch), lod_sa)
                       : clamp_range(e, lambda, lambda, reg(SGX535_USE_SA, (uint32_t)lod_sa[1]),
                                     reg(SGX535_USE_SA, (uint32_t)lod_sa[2])));
    const enum sgx535_fs_status status =
        smp_2d(e, i, ok, 2, r.coordinates, reg(SGX535_USE_SA, (uint32_t)state), lambda);
    release_span(e, r.rho, 2), release(e, (uint32_t)r.scratch);
    if (!r.iterated)
        release_span(e, r.base, 2);
    return status;
}

/* N values at A toward those at B by FRACTION; B is spent. */
static bool blend_values(struct emitter *e, uint32_t a, uint32_t b,
                         struct sgx535_use_operand fraction, unsigned n)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    bool ok = true;
    for (unsigned c = 0; ok && c < n; c++)
        ok = op3(e, SGX535_USE_FMAD, TEMP(b + c), TEMP(a + c), minus_one, TEMP(b + c)) &&
             op3(e, SGX535_USE_FMAD, TEMP(a + c), TEMP(b + c), fraction, TEMP(a + c));
    return ok;
}

/* Whether S is read as a chain in USE (chain_levels_texture()). */
static bool chain_levels(const struct sgx535_fs_sampler *s)
{
    return s->depth_levels > 1 || s->stride_mip_linear;
}

/* Whether a read of sampler S copies the texture words of the level it chooses to temporaries
 * (lod_level_state()). */
static bool words_in_temporaries(const struct sgx535_fs_sampler *s)
{
    return chain_levels(s) || s->padded_volume == SGX535_FS_VOLUME_MIP;
}

/* Selects a level's words, and with SIZES its dimensions, into temporaries. SCALE (two temporaries,
 * or -1) ends as 2^-d and 2^d of the selected level d. */
static bool lod_level_state(struct emitter *e, const int *words, int sizes[][2], unsigned levels,
                            unsigned pass, bool nearest, struct sgx535_use_operand lambda,
                            int selected, int scale)
{
    const unsigned state = target(e)->sampler_words;
    struct sgx535_use_operand threshold, half = none, two = none;
    bool ok =
        scale < 0 ||
        (literal(e, UINT32_C(0x3f000000), &half) && literal(e, UINT32_C(0x40000000), &two) &&
         copy(e, 0, TEMP((uint32_t)scale), ONE) && copy(e, 0, TEMP((uint32_t)scale + 1u), ONE));
    for (unsigned k = 0; ok && k < levels; k++) {
        if (k) {
            const float edge = (float)k - (nearest ? 0.5f : (float)pass);
            ok = literal(e, depth_float_bits(edge), &threshold) &&
                 compare(e, nearest ? SGX535_USE_TEST_GT : SGX535_USE_TEST_GE, lambda, threshold);
        }
        for (unsigned w = 0; ok && w < state + (sizes ? 2u : 0u); w++)
            ok = copy(e, k ? 1 : 0, TEMP((uint32_t)selected + w),
                      reg(SGX535_USE_SA,
                          (uint32_t)(w < state ? words[k] + (int)w : sizes[k][w - state])));
        for (unsigned j = 0; ok && k && scale >= 0 && j < 2; j++)
            ok = emit(e, (struct sgx535_use_instruction){
                             .opcode = SGX535_USE_FMAD,
                             .pred = 1,
                             .dst = TEMP((uint32_t)scale + j),
                             .src = {TEMP((uint32_t)scale + j), j ? two : half, ZERO}});
    }
    return ok;
}

/* NEAR = 1 where GL reads S at LAMBDA nearest; p0 is left true where it magnifies. */
static bool lod_filter(struct emitter *e, const struct sgx535_fs_sampler *s,
                       struct sgx535_use_operand near, struct sgx535_use_operand lambda)
{
    struct sgx535_use_operand half;
    return literal(e, UINT32_C(0x3f000000), &half) &&
           filter_flag(e, near, lambda,
                       s->depth_mag_linear && !s->depth_min_linear && s->depth_mip ? half : ZERO,
                       s->depth_min_linear, s->depth_mag_linear);
}

/* A 2D read of one level whose min and mag filters differ (depth_levels 1), of any result class:
 * the bilinear read in USE, which at a LOD that takes the nearest filter reads that texel alone. */
static enum sgx535_fs_status mixed_filter_texture(struct emitter *e, uint32_t i,
                                                  const struct sgx535_fs_instruction *in,
                                                  const struct sgx535_fs_sampler *s)
{
    const bool replaced = in->comp == SGX535_FS_TEX_LOD;
    struct sgx535_use_operand half, tiny;
    struct lod_read r;
    int lod_sa[4];
    if (in->dim != 2 || (in->imm && !s->compare) || !s->linear || (!replaced && pixels_part(e, i)))
        return fail(e, i, "a read under two filters other than 2D, or in per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    if (!lod_read_temps(e, in, &r))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    if (!lod_constants(e, in, lod_sa))
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand lambda = TEMP((uint32_t)r.rho),
                                    near = TEMP((uint32_t)r.rho + 1u);
    const bool ok = literal(e, UINT32_C(0x3f000000), &half) &&
                    literal(e, UINT32_C(0x30800000), &tiny) &&
                    (replaced ? copy(e, 0, lambda, operand(e, in->src[2], in->mod[2]))
                              : lod_implicit(e, in, &r, tiny, half)) &&
                    lod_bias_limits(e, in, lambda, TEMP((uint32_t)r.scratch), lod_sa) &&
                    lod_filter(e, s, near, lambda);
    if (!r.iterated)
        release_span(e, r.base, 2);
    release(e, (uint32_t)r.scratch), release(e, (uint32_t)r.rho);
    return filtered_texture(e, i, in, ok, near);
}

/* The level of a colour chain that the LOD clamps hold a read inside control flow at, through its
 * own words. */
static enum sgx535_fs_status held_level_texture(struct emitter *e, uint32_t i,
                                                const struct sgx535_fs_instruction *in,
                                                const struct sgx535_fs_sampler *s)
{
    const uint32_t level = s->stride_held - 1u;
    const int words = texture_words(e, SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL,
                                    (uint32_t)in->index << 8 | level << 4);
    struct sgx535_use_operand sizes[2];
    for (unsigned axis = 0; axis < 2; axis++) {
        const int size = constant(e, SGX535_FS_CONSTANT_LEVEL_SIZE,
                                  (uint32_t)in->index << 8 | level << 1 | axis);
        if (words < 0 || size < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        sizes[axis] = reg(SGX535_USE_SA, (uint32_t)size);
    }
    const uint8_t state = (uint8_t)words;
    const int flag = s->stride_spatial_linear ? -1 : temp(e);
    const struct sgx535_use_operand nearest = TEMP((uint32_t)flag);
    if (!s->stride_spatial_linear && (flag < 0 || !copy(e, 0, nearest, ONE)))
        return exhausted(e, i);
    const enum sgx535_fs_status status = linear_texture(e, i, &state, -1, -1, SGX535_USE_SA, sizes,
                                                        NULL, flag < 0 ? NULL : &nearest, NULL);
    release_span(e, flag, 1);
    return status;
}

/* A chain read that chooses one or two levels by LOD in USE. A depth chain's compare passes per tap
 * inside each level's read, and the levels blend the passes. */
static enum sgx535_fs_status chain_levels_texture(struct emitter *e, uint32_t i,
                                                  const struct sgx535_fs_instruction *in,
                                                  const struct sgx535_fs_sampler *s)
{
    const bool color = s->stride_mip_linear, spatial = color && s->stride_spatial_linear,
               border = color && bordered(s), direct_border = border && !spatial,
               compared = compares(in, s);
    const unsigned levels = color ? s->stride_levels : s->depth_levels,
                   wide = bordered(s) ? 6u : 4u, second = color && !spatial ? 4u : wide;
    if (e->nest[i] && color && s->stride_held && in->dim == 2 && !in->imm && !s->compare)
        return held_level_texture(e, i, in, s);
    if (in->dim != 2 || (in->imm && !s->compare) || (s->compare && color) || !s->linear ||
        (in->comp == SGX535_FS_TEX_LOD ? e->nest[i] && e->out->per_instance : pixels_part(e, i)) ||
        levels < 2u || levels > SGX535_FS_MAX_STRIDE_LEVELS ||
        (color ? s->result != SGX535_FS_RESULT_U8X4
               : s->result != SGX535_FS_RESULT_D24S8 || s->depth_mip > 2 ||
                     s->depth_min_linear > 1 || s->depth_mag_linear > 1))
        return fail(e, i, "a stride chain read form", SGX535_FS_ERR_UNSUPPORTED);
    struct lod_read r;
    const bool held = lod_read_temps(e, in, &r);
    const unsigned dwords = target(e)->sampler_words,
                   selection = dwords + (color && !spatial ? 0u : 2u);
    const int selected = temps(e, selection), filter = color ? -1 : temp(e);
    const int flag = direct_border ? temps(e, 2) : -1;
    int values[2] = {-1, -1};
    int words[SGX535_FS_MAX_STRIDE_LEVELS], sizes[SGX535_FS_MAX_STRIDE_LEVELS][2], lod_sa[4];
    if (!held || selected < 0 || (!color && filter < 0) || (direct_border && flag < 0))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    for (unsigned k = 0; k < levels; k++) {
        words[k] = texture_words(e, SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL,
                                 (uint32_t)in->index << 8 | k << 4);
        if (words[k] < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        if (!color || spatial)
            for (unsigned axis = 0; axis < 2; axis++) {
                sizes[k][axis] = constant(e, SGX535_FS_CONSTANT_LEVEL_SIZE,
                                          (uint32_t)in->index << 8 | k << 1 | axis);
                if (sizes[k][axis] < 0)
                    return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
            }
    }
    if (!lod_constants(e, in, lod_sa))
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand lambda = TEMP(r.rho), fraction = TEMP((uint32_t)r.rho + 1u),
                                    bias = TEMP(r.scratch);
    struct sgx535_use_operand half, tiny, last;
    bool ok = literal(e, UINT32_C(0x3f000000), &half) && literal(e, UINT32_C(0x30800000), &tiny) &&
              literal(e, depth_float_bits((float)(levels - 1u)), &last);
    if (in->comp == SGX535_FS_TEX_LOD) {
        ok = ok && (!color || lod_coordinates(e, in, NULL, &r));
        ok = ok && copy(e, 0, lambda, operand(e, in->src[2], in->mod[2]));
    } else {
        ok = ok && lod_implicit(e, in, &r, tiny, half);
    }
    ok = ok && lod_bias_limits(e, in, lambda, bias, lod_sa);
    if (!color) {
        ok = ok && lod_filter(e, s, TEMP((uint32_t)filter), lambda) && copy(e, 1, lambda, ZERO);
    }
    ok = ok && op3(e, SGX535_USE_FMAX, lambda, none, lambda, ZERO) &&
         op3(e, SGX535_USE_FMIN, lambda, none, lambda, last);
    if (!color && !s->depth_mip)
        ok = ok && copy(e, 0, lambda, ZERO);
    const unsigned reads = color || s->depth_mip == 2 ? 2u : 1u;
    if (reads == 2)
        ok = ok && op3(e, SGX535_USE_FFRC, fraction, none, lambda, lambda);
    if (direct_border)
        ok = ok && !r.iterated &&
             nearest_border_flag(e, s, 2, (uint32_t)r.base, TEMP((uint32_t)flag));
    ok = ok && (!color || spatial || lod_coordinates(e, NULL, s, &r));
    const uint8_t state = (uint8_t)selected;
    const struct sgx535_use_operand dimensions[2] = {TEMP((uint32_t)selected + dwords),
                                                     TEMP((uint32_t)selected + dwords + 1u)};
    for (unsigned pass = 0; ok && pass < reads; pass++) {
        ok = lod_level_state(e, words, color && !spatial ? NULL : sizes, levels, pass,
                             !color && s->depth_mip == 1, lambda, selected, -1);
        if ((!color || spatial) && ok) {
            const struct sgx535_use_operand near = TEMP(filter);
            const enum sgx535_fs_status status =
                linear_texture(e, i, &state, -1, -1, SGX535_USE_R, dimensions, &values[pass],
                               spatial ? NULL : &near, NULL);
            if (status != SGX535_FS_OK)
                return status;
        } else if (ok) {
            values[pass] = temps(e, border && !pass ? 6 : 4);
            if (values[pass] < 0)
                return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
            ok = wait(e) && emit(e, (struct sgx535_use_instruction){
                                        .opcode = SGX535_USE_SMP,
                                        .cdim = 1,
                                        .dst = TEMP((uint32_t)r.scratch),
                                        .src = {r.coordinates, TEMP((uint32_t)selected), none}});
            issued(e, i);
            ok = ok && wait(e);
            for (unsigned c = 0; ok && c < 4; c++)
                ok = channel(e, TEMP((uint32_t)values[pass] + c), TEMP((uint32_t)r.scratch),
                             SGX535_FS_RESULT_U8X4, false, c);
        }
    }
    ok = ok && (reads == 1 || blend_values(e, (uint32_t)values[0], (uint32_t)values[1], fraction,
                                           compared ? 1u : second));
    if (direct_border)
        ok = ok && copy(e, 0, TEMP((uint32_t)values[0] + 4u), TEMP((uint32_t)flag)) &&
             copy(e, 0, TEMP((uint32_t)values[0] + 5u), TEMP((uint32_t)flag + 1u));
    release_span(e, selected, selection), release_span(e, filter, 1), release_span(e, flag, 2);
    release_span(e, r.rho, 2), release(e, (uint32_t)r.scratch);
    if (!r.iterated)
        release_span(e, r.base, 2);
    if (reads == 2)
        release_span(e, values[1], second);
    if (!ok)
        return exhausted(e, i);
    own_value(e, i, (uint32_t)values[0], wide);
    return SGX535_FS_OK;
}

/* A padded volume level's map per axis from 2^-d and 2^d, as {opcode, dst, a, b, c}: N_d =
 * max(floor(N 2^-d), 1) (HI holds the fraction), LO = 1 / P_d = min(2^d / P, 1), then AT = N_d /
 * P_d, LO = 0.5 / P_d and HI = (N_d - 0.5) / P_d = AT - LO. */
enum {
    VL_N,
    VL_AT,
    VL_LO,
    VL_HI,
    VL_DOWN,
    VL_UP,
    VL_SIZE,
    VL_INVERSE,
    VL_MINUS_ONE,
    VL_ONE,
    VL_HALF,
    VL_ZERO,
    VL_NONE
};
static const uint8_t volume_level[][5] = {
    {SGX535_USE_FMAD, VL_N, VL_DOWN, VL_SIZE, VL_ZERO},
    {SGX535_USE_FFRC, VL_HI, VL_NONE, VL_N, VL_N},
    {SGX535_USE_FMAD, VL_N, VL_HI, VL_MINUS_ONE, VL_N},
    {SGX535_USE_FMAX, VL_N, VL_NONE, VL_N, VL_ONE},
    {SGX535_USE_FMAD, VL_LO, VL_UP, VL_INVERSE, VL_ZERO},
    {SGX535_USE_FMIN, VL_LO, VL_NONE, VL_LO, VL_ONE},
    {SGX535_USE_FMAD, VL_AT, VL_N, VL_LO, VL_ZERO},
    {SGX535_USE_FMAD, VL_LO, VL_LO, VL_HALF, VL_ZERO},
    {SGX535_USE_FMAD, VL_HI, VL_LO, VL_MINUS_ONE, VL_AT},
};

/* A padded volume under a mip filter (docs/internals/compiler/fragment.md#volume-reads): lambda at
 * the logical size of the view's first level, or the read's own LOD, then for each level read (two
 * under a LINEAR mip filter) the map of volume_level and the bilinear read through that level's
 * words. GL's wraps act on N_d. */
static enum sgx535_fs_status mip_volume_texture(struct emitter *e, uint32_t i,
                                                const struct sgx535_fs_instruction *in,
                                                const struct sgx535_fs_sampler *s)
{
    const unsigned levels = s->volume_levels;
    const bool min_linear = s->volume_filter & SGX535_FS_VOLUME_FILTER_MIN_LINEAR,
               mag_linear = s->volume_filter & SGX535_FS_VOLUME_FILTER_MAG_LINEAR,
               mip_linear = s->volume_filter & SGX535_FS_VOLUME_FILTER_MIP_LINEAR;
    const bool own = in->comp == SGX535_FS_TEX_LOD;
    if (in->dim != 3 || in->comp > SGX535_FS_TEX_LOD || !s->linear || bordered(s) ||
        sgx535_fs_planes(s) != 1 || (!own && pixels_part(e, i)) || !levels ||
        levels > SGX535_FS_MAX_VOLUME_LEVELS)
        return fail(e, i,
                    "a padded volume's mip read other than unbordered, or its gradients in "
                    "per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    int words[SGX535_FS_MAX_VOLUME_LEVELS], lod_sa[4], size[3], inverse[3];
    bool held = true;
    for (unsigned k = 0; k < levels; k++)
        held &= (words[k] = texture_words(e, SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL,
                                          (uint32_t)in->index << 8 | k << 4)) >= 0;
    held &= lod_constants(e, in, lod_sa);
    /* per axis N and 1 / P */
    for (unsigned k = 0; k < 3; k++) {
        size[k] = constant(e, SGX535_FS_CONSTANT_TEXSIZE, (uint32_t)in->index << 2 | k);
        inverse[k] =
            constant(e, SGX535_FS_CONSTANT_VOLUME_SCALE, (uint32_t)in->index << 4 | k << 2 | 3u);
        held &= size[k] >= 0 && inverse[k] >= 0;
    }
    struct sgx535_use_operand half, tiny, last;
    if (!held || !literal(e, UINT32_C(0x3f000000), &half) ||
        !literal(e, UINT32_C(0x30800000), &tiny) ||
        !literal(e, depth_float_bits((float)(levels - 1u)), &last))
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    /* lambda and the fraction, the bias, the nearest flag; the coordinates */
    const int rho = temps(e, 2), bias = rho < 0 ? -1 : temp(e), near = bias < 0 ? -1 : temp(e),
              c = near < 0 ? -1 : temps(e, 3);
    if (c < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG},
                                    lambda = TEMP((uint32_t)rho),
                                    fraction = TEMP((uint32_t)rho + 1u),
                                    nearest = TEMP((uint32_t)near);
    bool ok = volume_rho(e, in, (uint32_t)c, (uint32_t)rho, (uint32_t)bias) &&
              (own || lod_lambda(e, lambda, tiny, half)) &&
              lod_bias_limits(e, in, lambda, TEMP((uint32_t)bias), lod_sa) &&
              filter_flag(e, nearest, lambda, mag_linear && !min_linear ? half : ZERO, min_linear,
                          mag_linear) &&
              copy(e, 1, lambda, ZERO) && clamp_range(e, lambda, lambda, ZERO, last);
    const unsigned reads = mip_linear && levels > 1 ? 2u : 1u;
    ok = ok && (reads == 1 || op3(e, SGX535_USE_FFRC, fraction, none, lambda, lambda));
    release_span(e, c, 3), release(e, (uint32_t)bias);
    /* the level's words, 2^-d and 2^d, N_d per axis, then the map's three per axis */
    const unsigned dwords = target(e)->sampler_words, span = dwords + 14u;
    const int level = ok ? temps(e, span) : -1;
    int values[2] = {-1, -1};
    if (ok && level < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    const uint32_t scale = (uint32_t)level + dwords, sizes = scale + 2u, maps = sizes + 3u;
    const uint8_t state = (uint8_t)level;
    struct sgx535_use_operand dimension[3], map[9];
    for (unsigned k = 0; k < 9; k++)
        map[k] = TEMP(maps + k), dimension[k % 3] = TEMP(sizes + k % 3);
    for (unsigned pass = 0; ok && pass < reads; pass++) {
        ok = lod_level_state(e, words, NULL, levels, pass, !mip_linear, lambda, level, (int)scale);
        for (unsigned k = 0; ok && k < 3; k++) {
            const struct sgx535_use_operand o[] = {
                [VL_N] = dimension[k],
                [VL_AT] = map[3u * k],
                [VL_LO] = map[3u * k + 1u],
                [VL_HI] = map[3u * k + 2u],
                [VL_DOWN] = TEMP(scale),
                [VL_UP] = TEMP(scale + 1u),
                [VL_SIZE] = reg(SGX535_USE_SA, (uint32_t)size[k]),
                [VL_INVERSE] = reg(SGX535_USE_SA, (uint32_t)inverse[k]),
                [VL_MINUS_ONE] = minus_one,
                [VL_ONE] = ONE,
                [VL_HALF] = half,
                [VL_ZERO] = ZERO,
                [VL_NONE] = none};
            for (unsigned j = 0; ok && j < sizeof(volume_level) / sizeof(volume_level[0]); j++)
                ok = op3(e, volume_level[j][0], o[volume_level[j][1]], o[volume_level[j][2]],
                         o[volume_level[j][3]], o[volume_level[j][4]]);
        }
        if (!ok)
            break;
        const enum sgx535_fs_status status = linear_texture(
            e, i, &state, -1, -1, SGX535_USE_R, dimension, &values[pass], &nearest, map);
        if (status != SGX535_FS_OK)
            return status;
    }
    ok = ok &&
         (reads == 1 || blend_values(e, (uint32_t)values[0], (uint32_t)values[1], fraction, 4));
    release_span(e, level, span), release_span(e, rho, 2), release(e, (uint32_t)near);
    release_span(e, values[1], 4);
    if (!ok)
        return exhausted(e, i);
    own_value(e, i, (uint32_t)values[0], 4);
    return SGX535_FS_OK;
}

static enum sgx535_fs_status stride_levels_texture(struct emitter *e, uint32_t i,
                                                   const struct sgx535_fs_instruction *in,
                                                   const struct sgx535_fs_sampler *s)
{
    struct sgx535_use_operand dst;
    if (in->dim != 2 || in->comp > SGX535_FS_TEX_LOD || in->imm || s->compare || s->linear ||
        (sample_words(s) != 1 && s->result != SGX535_FS_RESULT_F16X4 &&
         s->result != SGX535_FS_RESULT_F32X4) ||
        bordered(s) || (in->comp == SGX535_FS_TEX_LOD ? e->out->per_instance : pixels_part(e, i)) ||
        s->stride_levels > SGX535_FS_MAX_STRIDE_LEVELS)
        return fail(e, i,
                    "a read choosing its stride level other than 2D, nearest and borderless, or in "
                    "per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    struct lod_read r;
    const bool held = lod_read_temps(e, in, &r);
    const unsigned planes = sgx535_fs_planes(s);
    const int tap = temps(e, planes);
    const int value = planes == 1 ? -1 : temps(e, planes);
    if (!held || tap < 0 || (planes == 1 ? !define(e, i, &dst) : value < 0))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    if (planes > 1)
        dst = TEMP((uint32_t)value);
    bool ok = lod_read_rho(e, in, &r);
    /* the thresholds below compare rho squared, which a bias on lambda scales by 2^(2 bias) */
    if (in->comp == SGX535_FS_TEX_BIAS) {
        const struct sgx535_use_operand scale = TEMP((uint32_t)r.scratch);
        ok = ok && copy(e, 0, scale, operand(e, in->src[2], in->mod[2])) &&
             op3(e, SGX535_USE_FMAD, scale, scale, ONE, scale) &&
             op3(e, SGX535_USE_FEXP, scale, none, scale, none) &&
             op3(e, SGX535_USE_FMAD, TEMP(r.rho), TEMP(r.rho), scale, ZERO);
    }
    ok = ok && lod_coordinates(e, NULL, s, &r);
    for (unsigned k = 0; ok && k < s->stride_levels; k++) {
        uint8_t sa[4] = {0};
        for (unsigned p = 0; p < planes; p++) {
            const int at = texture_words(e, SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL,
                                         (uint32_t)in->index << 8 | k << 4 | p << 2);
            if (at < 0)
                return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
            sa[p] = (uint8_t)at;
        }
        struct sgx535_use_operand threshold = none;
        if (k && !level_edge(e, in, k, &threshold))
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        ok = sample_planes(e, i, TEMP((uint32_t)tap), r.coordinates, sa, planes, 1, 0,
                           SGX535_USE_SA) &&
             wait(e) && (!k || compare(e, SGX535_USE_TEST_GT, TEMP(r.rho), threshold));

        for (unsigned p = 0; ok && p < planes; p++)
            ok = copy(e, k ? 1 : 0, TEMP(dst.number + p), TEMP((uint32_t)tap + p));
    }
    if (!ok)
        return exhausted(e, i);
    release_span(e, r.rho, 2), release(e, (uint32_t)r.scratch), release_span(e, tap, planes);
    if (!r.iterated)
        release_span(e, r.base, 2);
    if (planes > 1)
        own_value(e, i, (uint32_t)value, planes);
    return SGX535_FS_OK;
}

/* ---- a padded cube's read ---- */
/* The unit picks the face from the direction and reads the stored cube of size P, whose logical N x
 * N texels are in the top-left corner. USE finds the face by Mesa's rule (Z ahead of Y ahead of X)
 * and maps each in-face coordinate w = sc / |ma|, in [-1, 1], into the logical texels:
 *     v  = clamp(w N / 2, -(N - 1) / 2, (N - 1) / 2)    the first and last texel's centres
 *     w' = v 2 / P + (N / P - 1)                        the stored cube's, |w'| < 1
 * The direction is rebuilt with the major component at plus or minus one and the others sign * w',
 * so the unit picks the same face and no tap reaches the padding. A LOD made in USE is taken from
 * the unclamped direction, since the clamp would turn minification into magnification. */
struct padded {
    /* the direction, its major axis one-hot, the major component, its sign and 1 / it */
    struct sgx535_use_operand d[3], mask[3], major, sign, rcp;
    /* the level's N and 2 / P, and a chain's level number */
    struct sgx535_use_operand n, two_p, level;
    /* 1/2 as an SA literal; N / 2, (N - 1) / 2, N / P - 1 and N / (2 |major|) of the level */
    struct sgx535_use_operand half, h, q, k, rho;
};

static struct sgx535_use_operand modified(struct sgx535_use_operand o, uint8_t mod)
{
    o.mod = mod == SGX535_USE_ABS ? SGX535_USE_ABS : (uint8_t)(o.mod ^ mod);
    return o;
}

/* G, where taken: dx of x, y, z, dy of x, y, z, then dx and dy of the major component. */
static bool padded_face(struct emitter *e, const struct sgx535_fs_instruction *in,
                        const struct padded *p, int g)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    const int abs3 = temps(e, 3);
    bool ok = abs3 >= 0;
    for (unsigned c = 0; ok && c < 3; c++)
        ok = copy(e, 0, p->d[c], operand(e, in->src[c], in->mod[c]));
    for (unsigned c = 0; ok && c < 3; c++)
        ok = copy(e, 0, TEMP((uint32_t)abs3 + c), modified(p->d[c], SGX535_USE_ABS));
    for (unsigned c = 0; ok && g >= 0 && c < 6; c++)
        ok = op3(e, c < 3 ? SGX535_USE_FDSX : SGX535_USE_FDSY, TEMP((uint32_t)g + c), none,
                 p->d[c % 3u], p->d[c % 3u]);
    /* X until Y's test, then Z's, which wins a tie */
    ok = ok && copy(e, 0, p->mask[0], ONE) && copy(e, 0, p->mask[1], ZERO) &&
         copy(e, 0, p->mask[2], ZERO) && copy(e, 0, p->major, p->d[0]) &&
         (g < 0 || (copy(e, 0, TEMP((uint32_t)g + 6u), TEMP((uint32_t)g)) &&
                    copy(e, 0, TEMP((uint32_t)g + 7u), TEMP((uint32_t)g + 3u))));
    for (unsigned k = 1; ok && k < 3; k++) {
        ok = op3(e, SGX535_USE_FMAX, p->rcp, none, TEMP((uint32_t)abs3),
                 TEMP((uint32_t)abs3 + (k == 1 ? 2u : 1u))) &&
             compare(e, SGX535_USE_TEST_GE, TEMP((uint32_t)abs3 + k), p->rcp);
        for (unsigned m = 0; ok && m <= k; m++)
            ok = copy(e, 1, p->mask[m], m == k ? ONE : ZERO);
        ok = ok && copy(e, 1, p->major, p->d[k]) &&
             (g < 0 || (copy(e, 1, TEMP((uint32_t)g + 6u), TEMP((uint32_t)g + k)) &&
                        copy(e, 1, TEMP((uint32_t)g + 7u), TEMP((uint32_t)g + 3u + k))));
    }
    ok = ok && compare(e, SGX535_USE_TEST_LT, p->major, ZERO) && copy(e, 0, p->sign, ONE) &&
         copy(e, 1, p->sign, minus_one) && op3(e, SGX535_USE_FRCP, p->rcp, none, p->major, none);
    release_span(e, abs3, 3);
    return ok;
}

/* H, Q, K and RHO from N, a temporary, and TWO_P. */
static bool padded_level(struct emitter *e, const struct padded *p)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    return op3(e, SGX535_USE_FMAD, p->h, p->n, p->half, ZERO) &&
           op3(e, SGX535_USE_FMAD, p->q, p->n, p->half, modified(p->half, SGX535_USE_NEG)) &&
           op3(e, SGX535_USE_FMAD, p->k, p->h, p->two_p, minus_one) &&
           op3(e, SGX535_USE_FMAD, p->rho, p->h, modified(p->rcp, SGX535_USE_ABS), ZERO);
}

/* RHO2 = rho squared at level 0's size from the gradients G: the larger over x and y of N^2 / 4 the
 * squared length of (dQ - Q dQ.major / Q.major) / Q.major. The major component is zero up to
 * rounding. */
static bool padded_rho2(struct emitter *e, const struct padded *p, int g,
                        struct sgx535_use_operand rho2, struct sgx535_use_operand y)
{
    for (unsigned axis = 0; axis < 2; axis++) {
        const struct sgx535_use_operand along = TEMP((uint32_t)g + 6u + axis),
                                        sum = axis ? y : rho2;
        bool ok = op3(e, SGX535_USE_FMAD, along, along, p->rcp, ZERO);
        for (unsigned c = 0; ok && c < 3; c++) {
            const struct sgx535_use_operand rate = TEMP((uint32_t)g + 3u * axis + c);
            ok = op3(e, SGX535_USE_FMAD, rate, p->d[c], modified(along, SGX535_USE_NEG), rate) &&
                 op3(e, SGX535_USE_FMAD, sum, rate, rate, c ? sum : ZERO);
        }
        if (!ok)
            return false;
    }
    return op3(e, SGX535_USE_FMAX, rho2, none, rho2, y) &&
           op3(e, SGX535_USE_FMAD, y, p->rho, p->rho, ZERO) &&
           op3(e, SGX535_USE_FMAD, rho2, rho2, y, ZERO);
}

/* The read's coordinates into the three temporaries from C0; SCRATCH is three more. */
static bool padded_coordinates(struct emitter *e, const struct padded *p, uint32_t c0,
                               uint32_t scratch)
{
    const struct sgx535_use_operand minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    const struct sgx535_use_operand sx = TEMP(scratch), sz = TEMP(scratch + 1u),
                                    u = TEMP(scratch + 2u);
    /* the sign of an axis' in-face coordinate in the face's own: y's is -1, x's is -1 only on -Z,
     * z's follows the face table (+X -1, -X +1, +Y +1, -Y -1) */
    bool ok = op3(e, SGX535_USE_FMAD, u, p->sign, ONE, minus_one) &&
              op3(e, SGX535_USE_FMAD, sx, p->mask[2], u, ONE) &&
              op3(e, SGX535_USE_FMAD, u, p->mask[0], minus_one, p->mask[1]) &&
              op3(e, SGX535_USE_FMAD, sz, p->sign, u, ZERO);
    for (unsigned c = 0; ok && c < 3; c++) {
        const struct sgx535_use_operand v = TEMP(c0 + c), sigma = c == 0 ? sx : sz;
        if (c == 1) /* v = -w N / 2; w' is negated by the same sign */
            ok = op3(e, SGX535_USE_FMAD, v, p->d[c], modified(p->rho, SGX535_USE_NEG), ZERO);
        else
            ok = op3(e, SGX535_USE_FMAD, u, p->rho, sigma, ZERO) &&
                 op3(e, SGX535_USE_FMAD, v, p->d[c], u, ZERO);
        ok = ok && op3(e, SGX535_USE_FMAX, v, none, v, modified(p->q, SGX535_USE_NEG)) &&
             op3(e, SGX535_USE_FMIN, v, none, v, p->q) &&
             (c == 1 ? op3(e, SGX535_USE_FMAD, v, v, modified(p->two_p, SGX535_USE_NEG),
                           modified(p->k, SGX535_USE_NEG))
                     : op3(e, SGX535_USE_FMAD, v, v, p->two_p, p->k) &&
                           op3(e, SGX535_USE_FMAD, v, v, sigma, ZERO));
    }
    for (unsigned c = 0; ok && c < 3; c++)
        ok = compare(e, SGX535_USE_TEST_NE, p->mask[c], ZERO) && copy(e, 1, TEMP(c0 + c), p->sign);
    return ok;
}

/* Whether USE can make the padded read IN of S. A LOD made there needs gradients, so no per-pixel
 * flow. */
static bool padded_cube_admits(const struct emitter *e, uint32_t i,
                               const struct sgx535_fs_instruction *in,
                               const struct sgx535_fs_sampler *s)
{
    const bool chain = s->padded_cube == SGX535_FS_PADDED_CHAIN,
               gradients = (chain || s->padded_cube == SGX535_FS_PADDED_FILTER) &&
                           in->comp != SGX535_FS_TEX_LOD;
    return in->dim == 3 && !in->imm && !s->compare && !s->linear && !s->lod_select &&
           sample_words(s) == 1 && !bordered(s) &&
           !(chain && (in->comp == SGX535_FS_TEX_BIAS || s->padded_levels < 2 ||
                       s->padded_levels > SGX535_FS_MAX_CUBE_LEVELS)) &&
           !(gradients && pixels_part(e, i));
}

static enum sgx535_fs_status padded_cube_texture(struct emitter *e, uint32_t i,
                                                 const struct sgx535_fs_instruction *in,
                                                 const struct sgx535_fs_sampler *s)
{
    const bool chain = s->padded_cube == SGX535_FS_PADDED_CHAIN,
               filter = s->padded_cube == SGX535_FS_PADDED_FILTER,
               gradients = (chain || filter) && in->comp != SGX535_FS_TEX_LOD;
    const unsigned levels = chain ? s->padded_levels : 1u;
    struct sgx535_use_operand dst, lod = none, tiny;
    bool has_lod = false;
    struct padded p;
    int n_sa[SGX535_FS_MAX_CUBE_LEVELS], two_p_sa[SGX535_FS_MAX_CUBE_LEVELS], user = -1;
    int block, level, grad = -1, rho = -1, coordinates = -1;
    bool ok;
    if (!padded_cube_admits(e, i, in, s))
        return fail(e, i,
                    "a padded cube read other than a plain colour read, its chain's with a bias, "
                    "or its gradients in per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    for (unsigned k = 0; k < levels; k++) {
        n_sa[k] = constant(e, SGX535_FS_CONSTANT_CUBE_SCALE, (uint32_t)in->index << 5 | k << 1);
        two_p_sa[k] =
            constant(e, SGX535_FS_CONSTANT_CUBE_SCALE, (uint32_t)in->index << 5 | k << 1 | 1u);
        if (n_sa[k] < 0 || two_p_sa[k] < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    }
    /* the direction, its face and the level's terms; the level's sizes; a LOD's gradients */
    block = temps(e, 13);
    level = block < 0 ? -1 : temps(e, chain ? 3 : 1);
    if (gradients && level >= 0)
        grad = temps(e, 8);
    if ((chain && level >= 0) || grad >= 0)
        rho = temps(e, 2);
    if (level < 0 || (gradients && grad < 0) || ((chain || gradients) && rho < 0))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    struct sgx535_use_operand *const slot[13] = {
        &p.d[0], &p.d[1], &p.d[2], &p.mask[0], &p.mask[1], &p.mask[2], &p.major,
        &p.sign, &p.rcp,  &p.h,    &p.q,       &p.k,       &p.rho};
    for (unsigned k = 0; k < 13; k++)
        *slot[k] = TEMP((uint32_t)block + k);
    p.n = TEMP((uint32_t)level);
    p.two_p = chain ? TEMP((uint32_t)level + 1u) : reg(SGX535_USE_SA, (uint32_t)two_p_sa[0]);
    p.level = chain ? TEMP((uint32_t)level + 2u) : none;
    ok = literal(e, UINT32_C(0x3f000000), &p.half) && padded_face(e, in, &p, grad) &&
         copy(e, 0, p.n, reg(SGX535_USE_SA, (uint32_t)n_sa[0])) &&
         (!chain || (copy(e, 0, p.two_p, reg(SGX535_USE_SA, (uint32_t)two_p_sa[0])) &&
                     copy(e, 0, p.level, ZERO))) &&
         padded_level(e, &p);
    if (ok && (chain || gradients)) {
        const struct sgx535_use_operand rho2 = TEMP((uint32_t)rho);
        ok = gradients ? padded_rho2(e, &p, grad, rho2, TEMP((uint32_t)rho + 1u))
                       : copy(e, 0, rho2, operand(e, in->src[3], in->mod[3]));
        for (unsigned k = 1; ok && k < levels; k++) {
            struct sgx535_use_operand edge;
            ok = level_edge(e, in, k, &edge) && compare(e, SGX535_USE_TEST_GT, rho2, edge) &&
                 copy(e, 1, p.n, reg(SGX535_USE_SA, (uint32_t)n_sa[k])) &&
                 copy(e, 1, p.two_p, reg(SGX535_USE_SA, (uint32_t)two_p_sa[k])) &&
                 emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                         .pred = 1,
                                                         .dst = p.level,
                                                         .src = {p.level, ONE, ONE}});
        }
        /* a chain's lod is its level number; else lambda = log2(rho squared) / 2 plus the bias */
        ok = ok &&
             (chain ? padded_level(e, &p)
                    : literal(e, UINT32_C(0x30800000), &tiny) &&
                          op3(e, SGX535_USE_FMAX, rho2, none, rho2, tiny) &&
                          op3(e, SGX535_USE_FLOG, rho2, none, rho2, none) &&
                          op3(e, SGX535_USE_FMAD, rho2, rho2, p.half,
                              in->comp == SGX535_FS_TEX_BIAS ? operand(e, in->src[3], in->mod[3])
                                                             : ZERO));
        lod = chain ? p.level : rho2, has_lod = true;
        release_span(e, grad, 8);
    } else if (ok && in->comp == SGX535_FS_TEX_LOD) {
        lod = operand(e, in->src[3], in->mod[3]), has_lod = true;
        ok = plain(e, &lod, &user);
    }
    coordinates = ok ? temps(e, 6) : -1; /* the read's three, three more spent on the way */
    ok = coordinates >= 0 &&
         padded_coordinates(e, &p, (uint32_t)coordinates, (uint32_t)coordinates + 3u) &&
         define(e, i, &dst) && wait(e) &&
         emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_SMP,
                                                 .cdim = 2,
                                                 .lodm = has_lod ? 2 : 0,
                                                 .dst = dst,
                                                 .src = {TEMP((uint32_t)coordinates),
                                                         reg(SGX535_USE_SA, state_words(e, in)[0]),
                                                         lod}});
    issued(e, i);
    release_span(e, block, 13), release_span(e, level, chain ? 3 : 1);
    release_span(e, rho, 2), release_span(e, coordinates, 6), release_span(e, user, 1);
    return ok ? SGX535_FS_OK : exhausted(e, i);
}

/* ---- the level of a power-of-two cube's chain ---- */
/* A POT_BASE read of its first level alone (no mipmap filter, or a one-level view) needs no
 * lambda. */
static bool cube_level_fixed(const struct sgx535_fs_sampler *s)
{
    return s->padded_cube == SGX535_FS_PADDED_POT_BASE && s->padded_first + 1u == s->padded_levels;
}
/* Whether USE makes the level of the read IN of S. A LOD of the read's own is the unit's on a
 * POT_CHAIN, but for the fraction of MIN_LOD that the words lack (padded_min). Gradients allow no
 * per-pixel flow, and in uniform flow a POT_CHAIN's level stays the unit's, whose read costs 39
 * instructions less. */
static bool cube_level_admits(const struct emitter *e, uint32_t i,
                              const struct sgx535_fs_instruction *in,
                              const struct sgx535_fs_sampler *s)
{
    const bool own = in->comp == SGX535_FS_TEX_LOD;
    return in->dim == 3 && !in->imm &&
           (s->padded_cube == SGX535_FS_PADDED_POT_CHAIN
                ? !own || s->padded_min
                : s->padded_levels <= SGX535_FS_MAX_CUBE_LEVELS &&
                      s->padded_first < s->padded_levels) &&
           (own || cube_level_fixed(s) || !e->nest[i] ||
            (s->padded_cube == SGX535_FS_PADDED_POT_BASE && !pixels_part(e, i)));
}

/* LAMBDA, the first of eleven temporaries, = log2 of GL's rho of the direction at C (three
 * registers), at level 0's size N. On the pixel's own face, whose major component is M, a
 * coordinate's rate is (dQ - Q dM / M) / M, zero for M itself: the squares of all three add up, and
 * rho is N / 2 times the longer of the x and y rates. M is the direction's largest component, Z
 * ahead of Y ahead of X. */
static bool cube_lambda(struct emitter *e, const struct sgx535_fs_instruction *in,
                        struct sgx535_use_operand c, uint32_t lambda)
{
    const struct sgx535_use_operand major = TEMP(lambda + 2u);
    const uint32_t k = lambda + 3u, g = lambda + 5u;
    const int scale = constant(e, SGX535_FS_CONSTANT_TEXSIZE, (uint32_t)in->index << 2 | 3u);
    struct sgx535_use_operand q[3], half, tiny;
    bool ok = true;
    if (scale < 0 || !literal(e, UINT32_C(0x3f000000), &half) ||
        !literal(e, UINT32_C(0x30800000), &tiny))
        return false;
    for (unsigned a = 0; ok && a < 3; a++) {
        q[a] = reg(c.bank, (uint32_t)c.number + a);
        ok = op3(e, SGX535_USE_FDSX, TEMP(g + a), none, q[a], q[a]) &&
             op3(e, SGX535_USE_FDSY, TEMP(g + 3u + a), none, q[a], q[a]);
    }
    /* the largest component and its two rates */
    ok = ok && copy(e, 0, major, q[0]) && copy(e, 0, TEMP(k), TEMP(g)) &&
         copy(e, 0, TEMP(k + 1u), TEMP(g + 3u));
    for (unsigned a = 1; ok && a < 3; a++) {
        const struct sgx535_use_operand magnitude = {q[a].bank, q[a].number, SGX535_USE_ABS},
                                        less = {SGX535_USE_R, major.number,
                                                SGX535_USE_ABS | SGX535_USE_NEG};
        ok = op3(e, SGX535_USE_FMAD, TEMP(lambda), magnitude, ONE, less) &&
             compare(e, SGX535_USE_TEST_GE, TEMP(lambda), ZERO) && copy(e, 1, major, q[a]) &&
             copy(e, 1, TEMP(k), TEMP(g + a)) && copy(e, 1, TEMP(k + 1u), TEMP(g + 3u + a));
    }
    ok = ok && op3(e, SGX535_USE_FRCP, major, none, major, none);
    for (unsigned axis = 0; ok && axis < 2; axis++) {
        const struct sgx535_use_operand along = {SGX535_USE_R, (uint8_t)(k + axis), SGX535_USE_NEG};
        ok = op3(e, SGX535_USE_FMAD, TEMP(k + axis), TEMP(k + axis), major, ZERO);
        for (unsigned a = 0; ok && a < 3; a++) {
            const struct sgx535_use_operand rate = TEMP(g + 3u * axis + a);
            ok = op3(e, SGX535_USE_FMAD, rate, q[a], along, rate) &&
                 add_rate(e, lambda, axis, a, rate);
        }
    }
    /* log2(rho) = log2(rates squared / M^2) / 2 + log2(N / 2); TINY keeps the logarithm off zero */
    return ok && op3(e, SGX535_USE_FMAX, TEMP(lambda), none, TEMP(lambda), TEMP(lambda + 1u)) &&
           op3(e, SGX535_USE_FMAD, TEMP(lambda), TEMP(lambda), major, ZERO) &&
           op3(e, SGX535_USE_FMAD, TEMP(lambda), TEMP(lambda), major, tiny) &&
           op3(e, SGX535_USE_FLOG, TEMP(lambda), none, TEMP(lambda), none) &&
           op3(e, SGX535_USE_FMAD, TEMP(lambda), TEMP(lambda), half,
               reg(SGX535_USE_SA, (uint32_t)scale));
}

/* *LOD = the LOD of the read IN of the chain S at the direction C: a constant, or the temporary
 * *SCRATCH, which the caller releases. The unit reads the level of it that the filters name. */
static bool cube_level(struct emitter *e, const struct sgx535_fs_instruction *in,
                       const struct sgx535_fs_sampler *s, struct sgx535_use_operand c,
                       struct sgx535_use_operand *lod, int *scratch)
{
    const bool base = s->padded_cube == SGX535_FS_PADDED_POT_BASE;
    struct sgx535_use_operand first, less;
    int lod_sa[4];
    if (!literal(e, depth_float_bits((float)s->padded_first), &first) ||
        !literal(e, depth_float_bits(-(float)s->padded_first), &less))
        return false;
    *lod = first;
    if (cube_level_fixed(s))
        return true;
    /* a LOD of the read's own is the first level's already */
    const bool own = in->comp == SGX535_FS_TEX_LOD;
    const int at = temps(e, own ? 2 : 11);
    if (at < 0 || !(own ? copy(e, 0, TEMP((uint32_t)at), operand(e, in->src[3], in->mod[3]))
                        : cube_lambda(e, in, c, (uint32_t)at)))
        return false;
    if (!own)
        release_span(e, at + 2, 9);
    *scratch = at, *lod = TEMP((uint32_t)at);
    bool ok = true;
    if (base || in->comp == SGX535_FS_TEX_BIAS) {
        /* GL's bias and clamps, relative to the first level. A POT_CHAIN's words add the sampler's
         * bias themselves, within the bias limit: it comes off here, as it does from the draw's
         * clamps. */
        const struct sgx535_use_operand added = TEMP((uint32_t)at + 1u);
        for (unsigned k = 0; ok && k < 4; k++)
            ok = (lod_sa[k] = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2 | k)) >=
                 0;
        if (!ok)
            return false;
        const struct sgx535_use_operand bias = reg(SGX535_USE_SA, (uint32_t)lod_sa[0]),
                                        limit = reg(SGX535_USE_SA, (uint32_t)lod_sa[3]);
        ok = (base ? !s->padded_first || own || op3(e, SGX535_USE_FMAD, *lod, *lod, ONE, less)
                   : op3(e, SGX535_USE_FMIN, added, none, bias, limit) &&
                         op3(e, SGX535_USE_FMAX, added, none, added,
                             modified(limit, SGX535_USE_NEG)) &&
                         op3(e, SGX535_USE_FMAD, *lod, *lod, ONE,
                             modified(added, SGX535_USE_NEG))) &&
             lod_bias_limits(e, in, *lod, added, lod_sa) &&
             (!s->padded_first || (op3(e, SGX535_USE_FMAD, *lod, *lod, ONE, first) &&
                                   op3(e, SGX535_USE_FMAX, *lod, none, *lod, first)));
    } else if (s->padded_min) {
        lod_sa[1] = constant(e, SGX535_FS_CONSTANT_LOD, (uint32_t)in->index << 2 | 1u);
        ok = lod_sa[1] >= 0 &&
             op3(e, SGX535_USE_FMAX, *lod, none, *lod, reg(SGX535_USE_SA, (uint32_t)lod_sa[1]));
    }
    release(e, (uint32_t)at + 1u);
    return ok;
}

/* Whether an smp takes IN's two coordinates as the shader computes them. */
static bool plain_coordinates(const struct emitter *e, const struct sgx535_fs_instruction *in)
{
    const struct sgx535_fs_sampler *s = &e->key->sampler[in->index];
    return in->dim == 2 && !in->mod[0] && !in->mod[1] && !s->wrap[0] && !s->wrap[1] && !s->apron;
}

/* The two coordinates such a read computes get neighbouring temporaries where they are made, which
 * saves their copies in front of it. A value has one neighbour: its first read's. The first of the
 * two keeps a temporary for the other, so far apart they stay as they are. */
static void pair_coordinates(struct emitter *e)
{
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        const uint16_t u = in->src[0], v = in->src[1];
        bool made = in->op == SGX535_FS_TEX && u != v && (u > v ? u - v : v - u) <= 24 &&
                    plain_coordinates(e, in) && !iterated_coordinates(e, in);
        for (unsigned c = 0; made && c < 2; c++) {
            const uint8_t op = e->ir[in->src[c]].op;
            made = !e->beside[in->src[c]] &&
                   ((op >= SGX535_FS_MOV && op <= SGX535_FS_SEL) || op == SGX535_FS_TEXC);
        }
        if (made)
            e->beside[u] = (uint16_t)(v + 1u), e->beside[v] = (uint16_t)(u + 1u),
            e->upper[v] = true;
    }
}

static enum sgx535_fs_status texture(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const struct sgx535_fs_sampler *s = &e->key->sampler[in->index];
    struct sgx535_use_operand dst, coordinates, lod = none;
    const unsigned plane_count = sgx535_fs_planes(s), result_words = sample_words(s);
    int sa, base, value, scratch = -1;
    bool iterated;
    if (POULSBACK_SELFCHECK &&
        (s->result > SGX535_FS_RESULT_U16X4 || s->compare > 8 ||
         s->wrap[0] > SGX535_FS_WRAP_CLAMP || s->wrap[1] > SGX535_FS_WRAP_CLAMP ||
         (s->wrap[2] && (in->dim != 3 || (s->wrap[2] != SGX535_FS_WRAP_BORDER &&
                                          !(s->padded_volume && use_wrap(s->wrap[2])) &&
                                          !(s->linear && s->wrap[2] == SGX535_FS_WRAP_CLAMP)))) ||
         (s->apron &&
          (in->dim != 2 || s->linear || s->apron > SGX535_FS_APRON_CONTAINER ||
           (s->apron != SGX535_FS_APRON_CONTAINER &&
            ((s->apron == SGX535_FS_APRON_COPY) != (s->wrap[0] == SGX535_FS_WRAP_REPEAT) ||
             (s->apron == SGX535_FS_APRON_COPY) != (s->wrap[1] == SGX535_FS_WRAP_REPEAT))) ||
           s->wrap[0] > SGX535_FS_WRAP_MIRRORED || s->wrap[1] > SGX535_FS_WRAP_MIRRORED))))
        return fail(e, i, "texture result or sampler form", SGX535_FS_ERR_ARGUMENT);
    for (unsigned c = 0; c < 4; c++)
        if (POULSBACK_SELFCHECK && s->swizzle[c] > SGX535_FS_SWIZZLE_ONE)
            return fail(e, i, "texture swizzle", SGX535_FS_ERR_ARGUMENT);
    if (s->result == SGX535_FS_RESULT_U16X4 ? s->linear || s->compare
                                            : s->linear && compares(in, s) && in->dim != 2)
        return fail(e, i,
                    "USE's filter or a compare of a gamma result, or a bilinear compare "
                    "other than 2D",
                    SGX535_FS_ERR_UNSUPPORTED);
    if (s->lod_select &&
        (!s->linear || !((uint32_t)e->decoded >> in->index & 1u) || in->dim != 2 ||
         (in->comp != SGX535_FS_TEX_IMPLICIT && in->comp != SGX535_FS_TEX_LOD) || in->imm ||
         s->wrap[0] || s->wrap[1] || (in->comp != SGX535_FS_TEX_LOD && pixels_part(e, i))))
        return fail(e, i,
                    "a read choosing its filter other than 2D and without a bias, or its gradients "
                    "in per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    if (sgx535_fs_direct(e->ir, e->key, e->decoded, in)) {
        e->value[i] = reg(SGX535_USE_PA, e->texture_pa[i]);
        return SGX535_FS_OK;
    }
    /* Per-pixel flow takes one read that the unit filters, at a coordinate that USE may wrap and
     * map, its texel one dword of bytes. */
    if (e->out->per_instance && (s->result > SGX535_FS_RESULT_U8 || s->linear || bordered(s) ||
                                 s->decode || s->apron == SGX535_FS_APRON_CONTAINER))
        return fail(e, i, "varying loop read form", SGX535_FS_ERR_UNSUPPORTED);
    if (chain_levels(s))
        return chain_levels_texture(e, i, in, s);
    if (s->stride_levels)
        return stride_levels_texture(e, i, in, s);
    if (s->padded_volume == SGX535_FS_VOLUME_MIP)
        return mip_volume_texture(e, i, in, s);
    if (s->fractional_lod_clamp && in->dim == 2 && !in->imm &&
        (in->comp == SGX535_FS_TEX_LOD || (clamps_gradients(s) && !e->nest[i])))
        return color_lod_texture(e, i, in, s);
    for (unsigned p = 0; p < plane_count; p++)
        if (state_words(e, in)[p] == NO_REG) {
            uint32_t w = (uint32_t)in->index << 4 | p << 2 |
                         (in->comp == SGX535_FS_TEX_LOD ? SGX535_FS_TEXTURE_EXPLICIT : 0u);
            const uint32_t kind = (uint32_t)e->decoded >> in->index & 1u
                                      ? SGX535_FS_CONSTANT_TEXTURE_DECODE
                                      : SGX535_FS_CONSTANT_TEXTURE;
            sa = texture_words(e, kind, w);
            if (sa < 0)
                return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
            state_words(e, in)[p] = (uint8_t)sa;
        }
    const bool cube_chain = s->padded_cube >= SGX535_FS_PADDED_POT_CHAIN,
               own_level = cube_chain && cube_level_admits(e, i, in, s);
    if (s->padded_cube && !cube_chain)
        return padded_cube_texture(e, i, in, s);
    /* a POT_CHAIN read whose level USE cannot make is the unit's own */
    if (s->padded_cube == SGX535_FS_PADDED_POT_BASE && !own_level)
        return fail(e, i,
                    "a cube read from a level above its first with its gradients in per-pixel flow",
                    SGX535_FS_ERR_UNSUPPORTED);
    if (s->apron == SGX535_FS_APRON_CONTAINER)
        return container_texture(e, i, in, s);
    if (s->lod_select)
        return lod_select_texture(e, i, in, s);
    if (s->depth_levels)
        return mixed_filter_texture(e, i, in, s);
    if (s->padded_volume && (in->dim != 3 || in->comp == SGX535_FS_TEX_BIAS))
        return fail(e, i, "a padded volume's read with a bias", SGX535_FS_ERR_UNSUPPORTED);
    if (s->padded_volume > SGX535_FS_VOLUME_ALIKE) {
        if (!s->linear || s->padded_volume > SGX535_FS_VOLUME_MAG_LINEAR ||
            (in->comp != SGX535_FS_TEX_LOD && pixels_part(e, i)))
            return fail(e, i, "a padded volume choosing its filter by gradients in per-pixel flow",
                        SGX535_FS_ERR_UNSUPPORTED);
        return mixed_volume_texture(e, i, in, s);
    }
    if (s->linear)
        return linear_texture(e, i, state_words(e, in), -1, -1, SGX535_USE_SA, NULL, NULL, NULL,
                              NULL);
    iterated = iterated_coordinates(e, in);
    const bool stage =
        !iterated && e->gradients && in->dim == 2 && in->comp == SGX535_FS_TEX_IMPLICIT &&
        !in->imm && s->result == SGX535_FS_RESULT_U8X4 && !s->compare && !s->wrap[0] && !s->wrap[1];
    const int primary = stage ? dead_varying_primary(e, i) : -1;
    const struct sgx535_use_operand u = e->value[in->src[0]], v = e->value[in->src[1]];
    const bool made = !iterated && primary < 0 && plain_coordinates(e, in) &&
                      u.bank == SGX535_USE_R && v.bank == SGX535_USE_R && !u.mod && !v.mod &&
                      v.number == u.number + 1u;
    base = iterated || primary >= 0 || made ? -1 : temps(e, in->dim);
    if (!iterated && primary < 0 && !made && base < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    coordinates = iterated       ? iterated_pa(e, in)
                  : made         ? u
                  : primary >= 0 ? reg(SGX535_USE_PA, (uint32_t)primary)
                                 : TEMP((uint32_t)base);
    /* an outstanding sample still owns its staged primary coordinates */
    if (primary >= 0 && !wait(e))
        return exhausted(e, i);
    for (unsigned c = 0; !iterated && !made && c < in->dim; c++) {
        const struct sgx535_use_operand x = reg(coordinates.bank, (uint32_t)coordinates.number + c),
                                        from = operand(e, in->src[c], in->mod[c]);
        const bool wraps = (c < 2 || s->padded_volume) && use_wrap(s->wrap[c]);
        if (!(wraps ? wrap(e, x, from, s->wrap[c]) : copy(e, 0, x, from)) ||
            (c < 2 && s->apron && !apron_coordinate(e, in->index, c, x)))
            return exhausted(e, i);
    }
    if (own_level) {
        if (!cube_level(e, in, s, coordinates, &lod, &scratch))
            return exhausted(e, i);
    } else if (in->comp != SGX535_FS_TEX_IMPLICIT) {
        lod = in->comp == SGX535_FS_TEX_LEVEL0 ? ZERO
                                               : operand(e, in->src[in->dim], in->mod[in->dim]);
        if (!plain(e, &lod, &scratch))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    }
    if (!materialize(e, &lod, &scratch,
                     in->dim == 3 && lod.bank == SGX535_USE_C && target(e)->level_register))
        return exhausted(e, i);
    if (result_words == 1 && !bordered(s)) {
        if (!define(e, i, &dst))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    } else {
        const unsigned span = result_words + (bordered(s) ? 2u : 0u);
        value = temps(e, span);
        if (value < 0)
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        dst = TEMP(value);
        if (bordered(s) && !nearest_border_flag(e, s, in->dim, (uint32_t)base,
                                                TEMP((uint32_t)value + result_words)))
            return exhausted(e, i);
        /* The border decision needs the coordinates before this clamp. */
        for (unsigned c = 0; in->dim == 3 && c < 3; c++)
            if (border_axis(s, c) &&
                !clamp01(e, TEMP((uint32_t)base + c), TEMP((uint32_t)base + c)))
                return exhausted(e, i);
        own_value(e, i, (uint32_t)value, span);
    }
    for (unsigned c = 0; s->padded_volume && c < 3; c++)
        if (!padded_volume_coordinate(e, in->index, c, TEMP((uint32_t)base + c), NULL))
            return fail(e, i, "padded volume coordinates", SGX535_FS_ERR_LIMIT);
    /* On drc0 beside the reads in flight; no SYNCSTART, implicit LOD or not. */
    for (unsigned p = 0; p < plane_count; p++)
        if (!wait_to_issue(e, i) ||
            !emit(e, (struct sgx535_use_instruction){
                         .opcode = SGX535_USE_SMP,
                         .cdim = (uint8_t)(in->dim - 1u),
                         .lodm = own_level || in->comp >= SGX535_FS_TEX_LOD ? 2
                                 : in->comp == SGX535_FS_TEX_BIAS           ? 1
                                                                            : 0,
                         .dst = TEMP(dst.number + p),
                         .src = {coordinates, reg(SGX535_USE_SA, state_words(e, in)[p]), lod}}))
            return exhausted(e, i);
        else
            issued(e, i);
    for (unsigned c = 0; base >= 0 && c < in->dim; c++)
        release(e, (uint32_t)base + c);
    if (scratch >= 0)
        release(e, (uint32_t)scratch);
    if (compares(in, s)) {
        const struct sgx535_use_operand outside = TEMP(dst.number + result_words);
        if (!wait(e) || !shadow(e, i, dst, bordered(s) ? &outside : NULL))
            return exhausted(e, i);
    }
    return SGX535_FS_OK;
}

static enum sgx535_fs_status system_value(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    struct sgx535_use_operand dst;
    bool ok;
    const bool frag_y = in->index == SGX535_FS_FRAG_Y;
    if (frag_y || (in->index == SGX535_FS_FRAG_X && e->key->frag_origin)) {
        /* y = sign * y_window + height; x = x_window + origin, for a stage whose column 0 is the
         * window's origin */
        int add = constant(e, frag_y ? SGX535_FS_CONSTANT_FRAG_Y : SGX535_FS_CONSTANT_FRAG_X, 0);
        int sign = frag_y ? constant(e, SGX535_FS_CONSTANT_FRAG_YSIGN, 0) : 0;
        if (add < 0 || sign < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        if (!define(e, i, &dst))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        ok = emit(e, (struct sgx535_use_instruction){
                         .opcode = SGX535_USE_FMAD,
                         .dst = dst,
                         .src = {reg(SGX535_USE_PA, e->pos_pa + (frag_y ? 1u : 0u)),
                                 frag_y ? reg(SGX535_USE_SA, (uint32_t)sign) : ONE,
                                 reg(SGX535_USE_SA, (uint32_t)add)}});
    } else if (in->index == SGX535_FS_FRONT_FACING) {
        /* front = ((g16 ^ sense) & 1) == 0
         * (docs/re/findings/fragment-state-and-textures.md#isp-state-and-epilogues) */
        int sense = constant(e, SGX535_FS_CONSTANT_FACING, 0), t;
        if (sense < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        if (!define(e, i, &dst) || (t = temp(e)) < 0)
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        ok =
            emit(e,
                 (struct sgx535_use_instruction){.opcode = SGX535_USE_XOR,
                                                 .dst = TEMP(t),
                                                 .src = {none,
                                                         reg(SGX535_USE_G, SGX535_USE_G_FACING),
                                                         reg(SGX535_USE_SA, (uint32_t)sense)}}) &&
            emit(e,
                 (struct sgx535_use_instruction){.opcode = SGX535_USE_TEST,
                                                 .alu = SGX535_USE_ALU_AND,
                                                 .test = SGX535_USE_TEST_EQ,
                                                 .src = {none, TEMP(t), reg(SGX535_USE_IMM, 1)}}) &&
            copy(e, 0, dst, ZERO) && copy(e, 1, dst, ONE);
        release(e, (uint32_t)t);
    } else {
        e->value[i] = reg(SGX535_USE_PA, (uint32_t)e->pos_pa + in->index);
        return SGX535_FS_OK;
    }
    return ok ? SGX535_FS_OK : exhausted(e, i);
}

/* DST = A + B as fmad(A, 1.0, B), whose src0 must be a temporary or PA. */
static bool sum(struct emitter *e, struct sgx535_use_operand dst, struct sgx535_use_operand a,
                struct sgx535_use_operand b)
{
    struct sgx535_use_operand t;
    int scratch = -1;
    if (!r_or_pa(&a) && r_or_pa(&b))
        t = a, a = b, b = t;
    bool ok = to_r_or_pa(e, &a, &scratch) &&
              emit(e, (struct sgx535_use_instruction){
                          .opcode = SGX535_USE_FMAD, .dst = dst, .src = {a, ONE, b}});
    if (scratch >= 0)
        release(e, (uint32_t)scratch);
    return ok;
}

static bool finite_constant(const struct emitter *e, uint16_t v)
{
    return e->ir[v].op == SGX535_FS_CONST &&
           (e->ir[v].imm & UINT32_C(0x7f800000)) != UINT32_C(0x7f800000);
}

/* V is neither NaN nor infinite where its read's coordinates are finite: a filter in USE makes a
 * NaN of others. */
static bool finite_value(const struct emitter *e, uint16_t v)
{
    const struct sgx535_fs_instruction *x = &e->ir[v];
    if (x->op == SGX535_FS_SYSTEM)
        return x->index <= SGX535_FS_FRAG_Z || x->index == SGX535_FS_FRONT_FACING;
    if (x->op == SGX535_FS_TEXC) {
        const uint8_t result = e->key->sampler[e->ir[x->src[0]].index].result;
        return result != SGX535_FS_RESULT_F32 && result != SGX535_FS_RESULT_F16X4 &&
               result != SGX535_FS_RESULT_F32X4;
    }
    return finite_constant(e, v);
}

/* p1 = the pass of a sole discard of SLT (OP 0) or SGE (OP 1) of A and B, both false for an
 * unordered difference, which must pass. Where the difference is ORDERED (two finite operands) one
 * test of it is the negation. Otherwise d = b - a goes to a temporary, where any NaN the USSE
 * computes is 0x7fffffff (measured on GMA 500), and
 * - SLT passes where max(d, 0) is zero, a float test: MAX returns the operand that is not NaN
 *   (the same measurement), so an unordered d passes. Assumed: the test holds for either zero.
 * - SGE passes where d's word has the sign clear and is non-zero (a bitwise GT): the NaN word
 *   passes and both zeros kill, as the sign of -0 fails GT.
 * Assumed: a bitwise test reads the signed word, so SLT avoids a bitwise GE, which would kill x =
 * -0 against +0. */
static bool kill_pass(struct emitter *e, unsigned op, bool ordered, struct sgx535_use_operand a,
                      struct sgx535_use_operand b)
{
    int t;
    bool ok;
    if (ordered)
        return compare_into(e, op ? SGX535_USE_TEST_LT : SGX535_USE_TEST_GE, 1, a, b);
    t = temp(e);
    if (t < 0)
        return false;
    a.mod ^= SGX535_USE_NEG;
    ok = sum(e, TEMP(t), b, a) && emit(e, (struct sgx535_use_instruction){
                                              .opcode = SGX535_USE_TEST,
                                              .alu = op ? SGX535_USE_ALU_OR : SGX535_USE_ALU_FMAX,
                                              .test = op ? SGX535_USE_TEST_GT : SGX535_USE_TEST_EQ,
                                              .pdst = 1,
                                              .src = {none, TEMP(t), ZERO}});
    release(e, (uint32_t)t);
    return ok;
}

static bool is_compare(const struct sgx535_fs_instruction *in)
{
    return in->op >= SGX535_FS_SLT && in->op <= SGX535_FS_SNE;
}
static uint8_t compare_test(uint8_t op)
{
    static const uint8_t test[] = {SGX535_USE_TEST_LT, SGX535_USE_TEST_GE, SGX535_USE_TEST_EQ,
                                   SGX535_USE_TEST_NE};
    return test[op - SGX535_FS_SLT];
}
/* The test against zero by which value V holds. */
static uint8_t condition_test(const struct emitter *e, uint16_t v)
{
    return e->condition[v] == CONDITION_NUMBER ? SGX535_USE_TEST_NE : compare_test(e->ir[v].op);
}
/* inf - inf is NaN, which tests unequal: == and != of two floats that may be infinite compare |a - b|
 * without it, while a finite constant's NaN difference has a NaN operand. */
static bool scrubs(const struct emitter *e, const struct sgx535_fs_instruction *in)
{
    return in->op >= SGX535_FS_SEQ && !in->imm && !finite_constant(e, in->src[0]) &&
           !finite_constant(e, in->src[1]);
}
/* DST = the number that compare IN tests against zero: a - b, or max(|a - b|, 0), as MAX returns the
 * operand that is not NaN. */
static bool difference(struct emitter *e, const struct sgx535_fs_instruction *in,
                       struct sgx535_use_operand dst)
{
    const struct sgx535_use_operand magnitude = {dst.bank, dst.number, SGX535_USE_ABS};
    struct sgx535_use_operand a = operand(e, in->src[0], in->mod[0]),
                              b = operand(e, in->src[1], in->mod[1] ^ SGX535_USE_NEG);
    if (!r_or_pa(&a) && !r_or_pa(&b)) {
        if (!copy(e, 0, dst, a))
            return false;
        a = dst;
    }
    return sum(e, dst, a, b) &&
           (!scrubs(e, in) || op3(e, SGX535_USE_FMAX, dst, none, magnitude, ZERO));
}
/* p[PDST] = the TEST of compare IN's operands. */
static bool test_compare(struct emitter *e, const struct sgx535_fs_instruction *in, uint8_t test,
                         uint8_t pdst)
{
    int t;
    if (!scrubs(e, in))
        return compare_into(e, test, pdst, operand(e, in->src[0], in->mod[0]),
                            operand(e, in->src[1], in->mod[1]));
    t = temp(e);
    const bool ok =
        t >= 0 && difference(e, in, TEMP(t)) && compare_into(e, test, pdst, TEMP(t), ZERO);
    if (t >= 0)
        release(e, (uint32_t)t);
    return ok;
}

/* The source of compare IN that is itself the number tested, the other one being zero, or -1. A
 * temporary or PA serves in place; its sign matters to < and >= alone. */
static int tested_source(const struct emitter *e, const struct sgx535_fs_instruction *in)
{
    for (unsigned k = 0; k < 2; k++) {
        const struct sgx535_fs_instruction *zero = &e->ir[in->src[1u - k]];
        if (zero->op == SGX535_FS_CONST && !(zero->imm << 1))
            return (int)k;
    }
    return -1;
}
static uint8_t tested_modifiers(const struct sgx535_fs_instruction *in, unsigned k)
{
    return in->op >= SGX535_FS_SEQ ? 0 : k ? in->mod[k] ^ SGX535_USE_NEG : in->mod[k];
}

/* A value that stands in a constant register or a hardware constant. */
static bool constant_word(const struct emitter *e, uint16_t v)
{
    return e->ir[v].op == SGX535_FS_UNIFORM || e->ir[v].op == SGX535_FS_CONST || e->computed[v];
}
/* Whether movc takes value V under MOD only as a copy: it has no operand modifiers, and one stands
 * for the sign of a hardware constant too. */
static bool copied_arm(const struct emitter *e, uint16_t v, uint8_t mod)
{
    const struct sgx535_fs_instruction *in = &e->ir[v];
    return mod || (in->op == SGX535_FS_CONST && in->imm >> 31 && hardware_constant(in->imm));
}
/* Whether SEL I may leave its arm K where it is and move the other one over it: a result of the
 * ALU, in a temporary of its own that dies here. */
static bool kept_arm(const struct emitter *e, uint32_t i, unsigned k)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const uint16_t v = in->src[k];
    return !in->mod[k] && e->last[v] == i && !e->computed[v] && e->ir[v].op > SGX535_FS_SYSTEM &&
           e->ir[v].op <= SGX535_FS_SEL;
}
/* Whether condition V is a compare whose readers, tested by p0, spare it an instruction: one that is
 * not itself a number to test and whose operands a TEST takes as they are. */
static bool spares_difference(const struct emitter *e, uint16_t v)
{
    const struct sgx535_fs_instruction *in = &e->ir[v];
    if (e->condition[v] != CONDITION_DIFFERENCE || scrubs(e, in))
        return false;
    const int own = tested_source(e, in);
    return own < 0 || tested_modifiers(in, (unsigned)own) || constant_word(e, in->src[own]);
}
static bool reads_condition(const struct emitter *e, uint32_t i)
{
    return (e->ir[i].op == SGX535_FS_SEL && !e->computed[i]) ||
           (e->ir[i].op == SGX535_FS_KILL && e->kill_compare != e->ir[i].src[0] + 1u);
}

/* The row of selects by one condition that starts at SEL I: those up to a branch or an effect, for
 * p0 lives through what stands between them. A movc costs one instruction and one more for each arm
 * it takes as a copy; predicated moves cost one where an arm is kept and two elsewhere, and one TEST
 * for the row. That may be the compare itself where nothing else reads it: READS readers in all. What
 * movc tests is made once, outside a loop that the row is in: COPIED if an earlier row has done so.
 * The row goes by predicated moves where these are no longer, as they take fewer temporaries. Returns
 * the row's end if it does, else 0. */
static uint32_t plan_row(struct emitter *e, uint32_t i, uint32_t reads, bool copied, bool may,
                         bool *planned)
{
    const uint16_t v = e->ir[i].src[0];
    const bool constant = constant_word(e, v), here = e->inner_loop[i] == e->inner_loop[v];
    unsigned movc = constant && here && !copied, predicated = 1u, fit = 0;
    uint32_t end = 0;
    for (unsigned pass = 0; pass < 2u; pass++) {
        const bool chosen = pass && may && fit && predicated <= movc;
        for (uint32_t j = i; j < e->count; j++) {
            const struct sgx535_fs_instruction *in = &e->ir[j];
            if (in->op > SGX535_FS_SEL && in->op != SGX535_FS_TEXC && in->op != SGX535_FS_OUTPUT &&
                in->op != SGX535_FS_LOAD)
                break;
            if (in->op != SGX535_FS_SEL || e->computed[j] || in->src[0] != v)
                continue;
            const unsigned one = 1u + copied_arm(e, in->src[1], in->mod[1]) +
                                 copied_arm(e, in->src[2], in->mod[2]),
                           other = kept_arm(e, j, 1) || kept_arm(e, j, 2) ? 1u : 2u;
            const bool better = constant || other < one;
            planned[j] = true;
            if (!pass)
                movc += one, predicated += better ? other : one, fit += better;
            else if (chosen && better)
                e->predicated[j] = true, end = j + 1u;
        }
        if (!pass && here && fit == reads && spares_difference(e, v))
            movc++;
    }
    return end;
}
/* How the selects and discards of each condition are made. A condition in a constant register, which
 * movc does not test, is copied once for all that do: where the first of them stands, or, as that
 * one need not run when it is inside a branch or a loop, behind its definition. */
static void plan_selects(struct emitter *e)
{
    uint16_t reads[SGX535_FS_MAX_INSTRUCTIONS] = {0}, moves[SGX535_FS_MAX_INSTRUCTIONS] = {0},
             first[SGX535_FS_MAX_INSTRUCTIONS], ifs[SGX535_FS_MAX_INSTRUCTIONS] = {0};
    bool planned[SGX535_FS_MAX_INSTRUCTIONS] = {false};
    /* of the last row that holds p0; per-pixel flow has none (sgx535_fs_varying_flow) */
    uint32_t end = e->out->per_instance ? e->count : 0;
    for (uint32_t i = 0; i < e->count; i++)
        if (reads_condition(e, i))
            reads[e->ir[i].src[0]]++;
        else if (e->ir[i].op == SGX535_FS_IF)
            ifs[e->ir[i].src[0]]++;
    for (uint32_t i = 0; i < e->count; i++) {
        const uint16_t v = e->ir[i].src[0];
        if (!reads_condition(e, i))
            continue;
        if (e->ir[i].op == SGX535_FS_SEL && !planned[i]) {
            const uint32_t row = plan_row(e, i, reads[v], moves[v], i >= end, planned);
            end = row ? row : end;
        }
        if (!e->predicated[i] && !moves[v]++)
            first[v] = (uint16_t)i;
    }
    for (uint32_t v = 0; v < e->count; v++) {
        /* a difference of two instructions is made once for several tests */
        const bool shared = is_compare(&e->ir[v]) && scrubs(e, &e->ir[v]) && reads[v] + ifs[v] > 1u;
        if (shared && e->condition[v] == CONDITION_BRANCH)
            e->condition[v] = CONDITION_DIFFERENCE;
        else if (!shared && reads[v] && !moves[v] && e->condition[v] == CONDITION_DIFFERENCE)
            e->condition[v] = CONDITION_BRANCH;
        if (!moves[v] || !constant_word(e, (uint16_t)v))
            continue;
        if (!e->nest[v] && !e->nest[first[v]]) {
            if (moves[v] > 1u)
                e->copied_at[v] = (uint16_t)(first[v] + 1u);
        } else if (e->nest[first[v]] >= e->nest[v] &&
                   (moves[v] > 1u || e->inner_loop[first[v]] != e->inner_loop[v]))
            e->copied_at[v] = (uint16_t)(v + 1u);
    }
}

/* What stands for each compare. One that is read as a condition alone needs no 1.0 or 0.0: a movc
 * tests its difference, whose own operand lives as long where the other one is zero, and what goes
 * by p0, a branch or predicated moves, the operands themselves, which live up to it. */
static void plan_conditions(struct emitter *e)
{
    if (e->predicates)
        return;
    for (uint32_t i = 0; i < e->count; i++)
        if (is_compare(&e->ir[i]) && !e->computed[i] && e->kill_compare != i + 1u)
            e->condition[i] = CONDITION_BRANCH;
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        for (unsigned s = 0; s < sgx535_fs_sources(in); s++) {
            const uint8_t as = in->op == SGX535_FS_IF ? CONDITION_BRANCH
                               : in->op == SGX535_FS_KILL || (in->op == SGX535_FS_SEL && !s)
                                   ? CONDITION_DIFFERENCE
                                   : CONDITION_NUMBER;
            if (as < e->condition[in->src[s]])
                e->condition[in->src[s]] = as;
        }
    }
    plan_selects(e);
    for (uint32_t i = e->count; i--;) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        const int own = e->condition[i] == CONDITION_DIFFERENCE ? tested_source(e, in) : -1;
        for (unsigned s = 0; e->condition[i] && s < 2; s++)
            if ((e->condition[i] == CONDITION_BRANCH || own == (int)s) &&
                e->last[in->src[s]] < e->last[i])
                e->last[in->src[s]] = e->last[i];
    }
}

static enum sgx535_fs_status compare_value(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const int own = tested_source(e, in);
    struct sgx535_use_operand dst, x = none;
    if (e->kill_compare == i + 1u) {
        e->out->kill_pred = 1;
        /* p1 = pass: SEQ's negation NE, SNE's EQ */
        const bool ok =
            in->op >= SGX535_FS_SEQ
                ? test_compare(e, in,
                               in->op == SGX535_FS_SEQ ? SGX535_USE_TEST_NE : SGX535_USE_TEST_EQ, 1)
                : kill_pass(e, (unsigned)(in->op - SGX535_FS_SLT),
                            finite_value(e, in->src[0]) && finite_value(e, in->src[1]),
                            operand(e, in->src[0], in->mod[0]), operand(e, in->src[1], in->mod[1]));
        return ok ? SGX535_FS_OK : exhausted(e, i);
    }
    if (e->condition[i] == CONDITION_BRANCH)
        return SGX535_FS_OK;
    if (own >= 0)
        x = operand(e, in->src[own], tested_modifiers(in, (unsigned)own));
    const bool in_place = own >= 0 && r_or_pa(&x) && !x.mod;
    if (in_place && e->condition[i] == CONDITION_DIFFERENCE) {
        e->value[i] = x;
        return SGX535_FS_OK;
    }
    if (!define(e, i, &dst))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    if (!in_place) {
        if (!(own >= 0 ? copy(e, 0, dst, x) : difference(e, in, dst)))
            return exhausted(e, i);
        x = dst;
    }
    return e->condition[i] == CONDITION_DIFFERENCE ||
                   emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOVC,
                                                           .test = compare_test(in->op),
                                                           .dst = dst,
                                                           .src = {x, ONE, ZERO}})
               ? SGX535_FS_OK
               : exhausted(e, i);
}

/* Condition V in a temporary from here on, where it is planned at instruction I. */
static bool copy_condition(struct emitter *e, uint32_t i, uint16_t v)
{
    const struct sgx535_use_operand word = e->value[v];
    if (e->copied_at[v] != i + 1u)
        return true;
    const int t = temp(e);
    if (t < 0 || !copy(e, 0, TEMP(t), word))
        return false;
    own_value(e, v, (uint32_t)t, 0);
    return true;
}
/* p0 = condition V. No code where p0 holds it already. */
static bool hold(struct emitter *e, uint16_t v)
{
    if (e->held == v + 1u)
        return true;
    if (!(e->condition[v] == CONDITION_BRANCH
              ? test_compare(e, &e->ir[v], condition_test(e, v), 0)
              : compare(e, condition_test(e, v), e->value[v], ZERO)))
        return false;
    e->held = v + 1u;
    return true;
}

/* Value I takes the temporary of value V, which I is the last to read. */
static bool inherit(struct emitter *e, uint32_t i, uint16_t v, uint8_t mod)
{
    if (mod || e->beside[i] || e->last[v] > i || e->span[v])
        return false;
    for (uint32_t k = 0; k < e->owned_count; k++)
        if (e->owned[k] == v) {
            e->owned[k] = (uint16_t)i;
            e->value[i] = e->value[v];
            return true;
        }
    return false;
}

static enum sgx535_fs_status select_value(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const uint16_t v = in->src[0];
    struct sgx535_use_operand dst;
    if (!copy_condition(e, i, v))
        return exhausted(e, i);
    struct sgx535_use_operand src[3] = {e->value[v], operand(e, in->src[1], in->mod[1]),
                                        operand(e, in->src[2], in->mod[2])};
    if (e->predicates || e->predicated[i]) {
        /* the arm whose temporary dies here stays where it is and the other one overwrites it */
        bool ok = hold(e, v);
        if (ok && inherit(e, i, in->src[2], in->mod[2]))
            ok = copy(e, 1, e->value[i], src[1]);
        else if (ok && inherit(e, i, in->src[1], in->mod[1]))
            ok = copy(e, 5, e->value[i], src[2]);
        else
            ok = ok && define(e, i, &dst) && copy(e, 0, dst, src[2]) && copy(e, 1, dst, src[1]);
        return ok ? SGX535_FS_OK : exhausted(e, i);
    }
    /* an arm whose temporary dies here gives it to the result */
    bool fresh = !inherit(e, i, in->src[2], 0) && !inherit(e, i, in->src[1], 0);
    if (!fresh)
        dst = e->value[i];
    else if (!define(e, i, &dst))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    /* The movc takes no modifiers and tests a temporary or PA: what does not fit is copied, first to
     * the result's own temporary if that is FRESH, no source of the move. */
    int scratch[3] = {-1, -1, -1};
    bool ok = true;
    for (unsigned k = 0; ok && k < 3; k++) {
        if (k ? !src[k].mod : r_or_pa(&src[k]))
            continue;
        if (!fresh)
            ok = (scratch[k] = temp(e)) >= 0;
        const struct sgx535_use_operand t = fresh ? dst : TEMP(scratch[k]);
        ok = ok && copy(e, 0, t, src[k]);
        src[k] = t;
        fresh = false;
    }
    ok = ok && emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOVC,
                                                       .test = condition_test(e, v),
                                                       .dst = dst,
                                                       .src = {src[0], src[1], src[2]}});
    for (unsigned k = 0; k < 3; k++)
        release_span(e, scratch[k], 1);
    return ok ? SGX535_FS_OK : exhausted(e, i);
}
/* The discard flag = 1.0 where condition V holds. */
static bool kill_where(struct emitter *e, uint32_t i, uint16_t v)
{
    const struct sgx535_use_operand kill = TEMP(e->out->kill);
    if (!copy_condition(e, i, v))
        return false;
    if (e->predicates || !r_or_pa(&e->value[v]))
        return hold(e, v) && copy(e, 1, kill, ONE);
    return emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOVC,
                                                   .test = condition_test(e, v),
                                                   .dst = kill,
                                                   .src = {e->value[v], ONE, kill}});
}

static enum sgx535_fs_status alu(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    struct sgx535_use_operand dst, a, b, c, t;
    int scratch = -1;
    bool ok;
    uint8_t opcode;
    if (!define(e, i, &dst))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    a = operand(e, in->src[0], in->mod[0]);
    b = operand(e, in->src[1], in->mod[1]);
    c = operand(e, in->src[2], in->mod[2]);
    switch (in->op) {
    case SGX535_FS_MOV:
        ok = copy(e, 0, dst, a);
        break;
    case SGX535_FS_ADD:
        ok = sum(e, dst, a, b);
        break;
    case SGX535_FS_MUL:
    case SGX535_FS_MAD:
        if (e->computed[i] == COMPUTED_PRODUCT) {
            if (!computed_word(e, i, &a))
                return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
            ok = sum(e, dst, a, c);
            break;
        }
        /* fmad's src0 must be a temporary or PA */
        if (in->op == SGX535_FS_MUL)
            c = ZERO;
        if (!r_or_pa(&a))
            t = a, a = b, b = t;
        ok = to_r_or_pa(e, &a, &scratch) &&
             emit(e, (struct sgx535_use_instruction){
                         .opcode = SGX535_USE_FMAD, .dst = dst, .src = {a, b, c}});
        break;
    case SGX535_FS_MIN:
    case SGX535_FS_MAX:
        ok = emit(e, (struct sgx535_use_instruction){
                         .opcode = in->op == SGX535_FS_MIN ? SGX535_USE_FMIN : SGX535_USE_FMAX,
                         .dst = dst,
                         .src = {none, a, b}});
        break;
    case SGX535_FS_RCP:
    case SGX535_FS_RSQ:
    case SGX535_FS_LOG2:
    case SGX535_FS_EXP2:
        opcode = (uint8_t)(SGX535_USE_FRCP + (in->op - SGX535_FS_RCP));
        ok = emit(e, (struct sgx535_use_instruction){
                         .opcode = opcode, .dst = dst, .src = {none, a, none}});
        break;
    case SGX535_FS_FRACT:
        b = in->imm ? ZERO : a;
        b.mod ^= in->imm ? SGX535_USE_NEG : 0;
        ok = op3(e, SGX535_USE_FFRC, dst, none, b, a);
        break;
    case SGX535_FS_DDX:
    case SGX535_FS_DDY:
        /* uniforms and constants have no gradient */
        if (!r_or_pa(&a)) {
            ok = copy(e, 0, dst, ZERO);
            break;
        }
        /* SYNCSTART stays clear in straight-line code; the Y orientation is the operand's */
        opcode = in->op == SGX535_FS_DDX ? SGX535_USE_FDSX : SGX535_USE_FDSY;
        ok = op3(e, opcode, dst, none, a, a);
        break;
    default:
        return fail(e, i, "opcode", SGX535_FS_ERR_ARGUMENT);
    }
    if (scratch >= 0)
        release(e, (uint32_t)scratch);
    return ok ? SGX535_FS_OK : exhausted(e, i);
}

/* Whether a branch condition reads, through any chain of values and VARs, a lane of a FETCH marked
 * for it (imm 1). */
static bool fetch_condition(const struct sgx535_fs_instruction *ir, uint32_t count)
{
    bool *from, changed = true, found = false, fetch = false;
    uint64_t vars = 0; /* bit v: VAR v holds such a value (a VAR past 63 always may) */
    for (uint32_t i = 0; i < count; i++)
        fetch |= ir[i].op == SGX535_FS_FETCH && ir[i].imm;
    if (!fetch)
        return false;
    from = calloc(count + 1u, sizeof(*from));
    if (!from)
        return true;  /* the safe form */
    while (changed) { /* VARs carry values around loops */
        changed = false;
        for (uint32_t i = 0; i < count; i++) {
            bool f =
                (ir[i].op == SGX535_FS_FETCH && ir[i].imm) ||
                (ir[i].op == SGX535_FS_LOAD && (ir[i].index >= 64u || (vars >> ir[i].index & 1u)));
            for (unsigned k = 0; k < sgx535_fs_sources(&ir[i]) && !f; k++)
                f = ir[i].src[k] < count && from[ir[i].src[k]];
            if (f && ir[i].op == SGX535_FS_STORE && ir[i].index < 64u &&
                !(vars >> ir[i].index & 1u))
                vars |= UINT64_C(1) << ir[i].index, changed = true;
            if (f && !from[i])
                from[i] = true, changed = true;
        }
    }
    for (uint32_t i = 0; i < count && !found; i++)
        found = (ir[i].op == SGX535_FS_IF || ir[i].op == SGX535_FS_BREAK ||
                 ir[i].op == SGX535_FS_CONTINUE) &&
                sgx535_fs_sources(&ir[i]) && from[i];
    free(from);
    return found;
}

/* The index must be in an unmodified temporary. A constant one (comp 1) is a limm, which takes no
 * SA word. */
static enum sgx535_fs_status fetch(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const int mask = constant(e, SGX535_FS_CONSTANT_MEMORY_MASK, 0), first = temps(e, 4),
              addr = temp(e);
    struct sgx535_use_operand index = in->comp ? none : operand(e, in->src[0], in->mod[0]);
    uint32_t w[10];
    if (mask < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    if (first < 0 || addr < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    if (in->comp) {
        const float at = (float)in->index;
        uint32_t bits;
        memcpy(&bits, &at, sizeof(bits));
        if (!emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_LIMM,
                                                     .dst = TEMP((uint32_t)first),
                                                     .immediate = bits}))
            return exhausted(e, i);
        index = TEMP((uint32_t)first);
    } else if (index.bank != SGX535_USE_R || index.mod) {
        if (!copy(e, 0, TEMP((uint32_t)first), index))
            return exhausted(e, i);
        index = TEMP((uint32_t)first);
    }
    /* in a quad program the read runs in the invalid pixels too: its address is the index
     * under the mask, valid in every pixel */
    if (!wait(e) ||
        sgx535_use_fetch4(w, e->key->core, (uint32_t)first, (uint32_t)addr, 0, index.number,
                          (uint32_t)mask, e->skipinv) != SGX535_USE_OK ||
        !emit_words(e, w, 5))
        return exhausted(e, i);
    e->waits += 2; /* its load and its wdf */
    release(e, (uint32_t)addr);
    e->value[i] = TEMP((uint32_t)first);
    e->span[i] = 4;
    e->owned[e->owned_count++] = (uint16_t)i;
    return SGX535_FS_OK;
}

/* DRC0 is the texture reads' too, so a sample in flight is waited for before a local access. */

/* The loop cap counts a local access's instruction that waits for memory (ldld, stld, idf, wdf)
 * this many times (docs/internals/compiler/index.md#loop-budget), and the price also a fetch's load
 * and its wdf. Not measured: their latency against the ALU rate the budget is in. */
#define LOCAL_WEIGHT 4u
/* What a pixel runs up to here that stays each loop's rounds, 32 bits at most (out->price). */
static uint64_t price(const struct emitter *e)
{
    const uint64_t all =
        e->out->instruction_count + (LOCAL_WEIGHT - 1u) * (uint64_t)e->waits + e->repeated;
    return all < UINT32_MAX ? all : UINT32_MAX;
}
static void count_local(struct emitter *e, uint32_t instructions)
{
    e->waits += instructions;
    if (e->loops)
        e->loop_local += instructions;
}

static bool drain_loads(struct emitter *e)
{
    e->local_loads = 0;
    count_local(e, 1);
    return emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_WDF});
}
/* idf (the ST path), then wdf: the stores so far have reached memory. The caller (a load) or its
 * reader (the end of the code) has waited for any sample in flight. */
static bool fence(struct emitter *e)
{
    e->pending_store = false;
    count_local(e, 2);
    return emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_IDF}) &&
           emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_WDF});
}
/* Stores the round count to the draw's witness dword when a loop's top passed the cap
 * (docs/internals/compiler/index.md#truncation-reports). The count only grows and the top past the
 * cap leaves at once, so rounds > cap at the end holds exactly when the cap ended a loop. */
static bool witness(struct emitter *e)
{
    struct label skip = {0};
    uint32_t w[2];
    const int cap = constant(e, SGX535_FS_CONSTANT_LOOP_CAP, 0),
              at = constant(e, SGX535_FS_CONSTANT_WITNESS, 0);
    if (cap < 0 || at < 0 ||
        !compare(e, SGX535_USE_TEST_GT, TEMP(e->rounds), reg(SGX535_USE_SA, (uint32_t)cap)) ||
        !branch(e, &skip, 5, false) ||
        sgx535_use_store_word(w, e->key->core, (uint32_t)at, e->rounds) != SGX535_USE_OK ||
        !emit_words(e, w, 1))
        return false;
    return fence(e) && label_here(e, &skip);
}
/* The instance's area base, kept in a temporary once something accesses the area: the SA word the
 * draw fills plus the pipe's SGX535_USE_LOCAL_PIPE_INSTANCES strides (instances are numbered from
 * zero on each USE pipe). */
static enum sgx535_fs_status local_area(struct emitter *e)
{
    uint32_t w[6], first = NONE_AT;
    int sa, base, scale, pipe;
    for (uint32_t i = 0; i < e->count; i++) {
        e->local_store |= e->ir[i].op == SGX535_FS_LOCAL_STORE;
        if (first == NONE_AT && local_access(e->ir[i].op))
            first = i;
    }
    if (first == NONE_AT)
        return SGX535_FS_OK;
    sa = constant(e, SGX535_FS_CONSTANT_LOCAL, e->local_stride);
    base = temp(e), scale = temp(e), pipe = temp(e);
    if (sa < 0)
        return fail(e, first, "constants", SGX535_FS_ERR_LIMIT);
    if (base < 0 || scale < 0 || pipe < 0)
        return fail(e, first, "temporaries", SGX535_FS_ERR_LIMIT);
    if (sgx535_use_pipe_base(w, e->key->core, (uint32_t)base, (uint32_t)scale, (uint32_t)pipe,
                             (uint32_t)sa, SGX535_USE_LOCAL_PIPE_INSTANCES * e->local_stride,
                             e->skipinv) != SGX535_USE_OK ||
        !emit_words(e, w, 3))
        return fail(e, first, "code size", SGX535_FS_ERR_LIMIT);
    release(e, (uint32_t)scale), release(e, (uint32_t)pipe);
    e->local_base = (uint8_t)base;
    return SGX535_FS_OK;
}

/* Whether local index I is dword 0, a constant address or a spilled value's: its accesses take
 * their offset from an immediate, and the index has no code. */
static bool zero_index(const struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *from = &e->ir[e->ir[i].src[0]];
    return from->op == SGX535_FS_CONST && !from->imm;
}

static enum sgx535_fs_status local_index(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    struct sgx535_use_operand from = operand(e, in->src[0], in->mod[0]), dst;
    uint32_t w[4];
    if (zero_index(e, i))
        return SGX535_FS_OK;
    const int mask = constant(e, SGX535_FS_CONSTANT_LITERAL, in->imm);
    if (mask < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    if (!define(e, i, &dst))
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    /* the pack reads a temporary, PA or SA word as it is */
    if (from.mod ||
        (from.bank != SGX535_USE_R && from.bank != SGX535_USE_PA && from.bank != SGX535_USE_SA)) {
        if (!copy(e, 0, dst, from))
            return exhausted(e, i);
        from = dst;
    }
    return sgx535_use_index(w, e->key->core, dst.number, from.bank, from.number, (uint32_t)mask,
                            e->skipinv) == SGX535_USE_OK &&
                   emit_words(e, w, 2)
               ? SGX535_FS_OK
               : exhausted(e, i);
}

/* The most loads a wdf waits for; the USE allows seven (HW-SHADER-H002). Not measured: more than
 * four in flight. */
#define LOCAL_GROUP 4u

/* One dword of the area at the index of src0 plus the byte offset in imm. A load that follows a
 * store fences first; consecutive loads wait once. */
static enum sgx535_fs_status local_dword(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    const bool store = in->op == SGX535_FS_LOCAL_STORE, zero = zero_index(e, in->src[0]);
    struct sgx535_use_operand data = none, dst = none;
    int sa, offset, scratch = -1;
    sa = zero ? 0 : constant(e, SGX535_FS_CONSTANT_LITERAL, in->imm);
    if (sa < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    offset = temp(e);
    if (offset < 0)
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    if (store) {
        data = operand(e, in->src[1], in->mod[1]);
        if (data.bank != SGX535_USE_R || data.mod) {
            scratch = temp(e);
            if (scratch < 0)
                return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
            if (!copy(e, 0, TEMP(scratch), data))
                return exhausted(e, i);
            data = TEMP(scratch);
        }
    } else if (!define(e, i, &dst)) {
        return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
    }
    if (!store && (!wait(e) || (e->pending_store && !fence(e))))
        return exhausted(e, i);
    e->pending_store |= store;
    const struct sgx535_use_local x = {store,           store ? data.number : dst.number,
                                       (uint8_t)offset, zero ? 0 : e->value[in->src[0]].number,
                                       (uint8_t)sa,     {SGX535_USE_R, e->local_base, 0}};
    uint32_t w[4]; /* the offset register, then the access */
    if (sgx535_use_local(w, e->key->core, &x, e->skipinv) != SGX535_USE_OK ||
        (zero ? !emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_LIMM,
                                                         .dst = TEMP((uint32_t)offset),
                                                         .immediate = in->imm})
              : !emit_words(e, w, 1)) ||
        !emit_words(e, w + 2, 1))
        return exhausted(e, i);
    count_local(e, 1);
    release(e, (uint32_t)offset);
    if (scratch >= 0)
        release(e, (uint32_t)scratch);
    if (!store && ++e->local_loads == LOCAL_GROUP && !drain_loads(e))
        return exhausted(e, i);
    return SGX535_FS_OK;
}

/* p0: the round count has passed the draw's cap, which ends every loop. */
static bool past_cap(struct emitter *e)
{
    const int slot = constant(e, SGX535_FS_CONSTANT_LOOP_CAP, 0);
    return slot >= 0 &&
           compare(e, SGX535_USE_TEST_GT, TEMP(e->rounds), reg(SGX535_USE_SA, (uint32_t)slot));
}

/* Value I is the draw's SA word of KIND and VALUE. */
static enum sgx535_fs_status constant_value(struct emitter *e, uint32_t i, uint32_t kind,
                                            uint32_t value)
{
    const int sa = constant(e, kind, value);
    if (sa < 0)
        return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    e->value[i] = reg(SGX535_USE_SA, (uint32_t)sa);
    return SGX535_FS_OK;
}

static enum sgx535_fs_status statement(struct emitter *e, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &e->ir[i];
    struct scope *s = e->depth ? &e->scope[e->depth - 1u] : NULL;
    struct sgx535_use_operand a, dst;
    bool ok = true;
    if (e->local_loads && in->op != SGX535_FS_LOCAL_LOAD && !drain_loads(e))
        return exhausted(e, i);
    if (e->computed[i] == COMPUTED_INSIDE)
        return SGX535_FS_OK;
    if (e->computed[i] == COMPUTED_READ && exact_op(in->op)) {
        if (!computed_word(e, i, &a))
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        e->value[i] = a;
        /* beside a read's other coordinate */
        if (e->beside[i] && (!define(e, i, &dst) || !copy(e, 0, dst, a)))
            return exhausted(e, i);
        return SGX535_FS_OK;
    }
    switch (in->op) {
    case SGX535_FS_CONST:
        if (e->last[i] == i)
            return SGX535_FS_OK;
        if (in->index)
            return !define(e, i, &dst) ? fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT)
                   : emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_LIMM,
                                                             .dst = dst,
                                                             .immediate = in->imm})
                       ? SGX535_FS_OK
                       : exhausted(e, i);
        return literal(e, in->imm, &e->value[i]) ? SGX535_FS_OK
                                                 : fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
    case SGX535_FS_INPUT:
        if (!e->key->varying[in->index].packed) {
            e->value[i] = reg(SGX535_USE_PA, (uint32_t)e->varying_pa[in->index] + in->comp);
            return SGX535_FS_OK;
        }
        /* a packed colour's byte as F32, in a texel's lane order */
        if (!define(e, i, &dst))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        return channel(e, dst, reg(SGX535_USE_PA, e->varying_pa[in->index]), SGX535_FS_RESULT_U8X4,
                       false, in->comp)
                   ? SGX535_FS_OK
                   : exhausted(e, i);
    case SGX535_FS_UNIFORM:
        return constant_value(e, i, uniform_kind(in), in->index);
    case SGX535_FS_TEXSIZE:
        return constant_value(e, i, SGX535_FS_CONSTANT_TEXSIZE,
                              (uint32_t)in->index << 2 | in->comp);
    case SGX535_FS_SYSTEM:
        return system_value(e, i);
    case SGX535_FS_TEX: {
        const uint32_t before = e->loop_reads;
        const enum sgx535_fs_status status = texture(e, i);
        if (POULSBACK_SELFCHECK && status == SGX535_FS_OK &&
            e->loop_reads - before > sgx535_fs_most_reads(in->dim, in->imm, e->out->per_instance))
            return fail(e, i, "more reads than a texture instruction may take",
                        SGX535_FS_ERR_ARGUMENT);
        return status;
    }
    case SGX535_FS_FETCH:
        return fetch(e, i);
    case SGX535_FS_LOCAL_INDEX:
        return local_index(e, i);
    case SGX535_FS_LOCAL_LOAD:
    case SGX535_FS_LOCAL_STORE:
        return local_dword(e, i);
    case SGX535_FS_FETCHC:
        if (!define(e, i, &dst) ||
            !copy(e, 0, dst, TEMP((uint32_t)e->value[in->src[0]].number + in->comp)))
            return exhausted(e, i);
        return SGX535_FS_OK;
    case SGX535_FS_TEXC:
        /* reads after the first one in flight are in flight too; the PDS's are not reads */
        if (e->pending_drc && in->src[0] + 1u >= e->pending_drc &&
            !sgx535_fs_direct(e->ir, e->key, e->decoded, &e->ir[in->src[0]]) && !wait(e))
            return exhausted(e, i);
        if (!define(e, i, &dst))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        {
            const struct sgx535_fs_sampler *sampler = &e->key->sampler[e->ir[in->src[0]].index];
            unsigned sel = sampler->swizzle[in->comp];
            /* a bilinear read's value holds its channels as floats */
            const unsigned ch = sel ? sel - 1u : in->comp;
            ok = sampler->linear || e->compared[in->src[0]]
                     ? channel(e, dst, e->value[in->src[0]],
                               sampler->linear ? (uint8_t)SGX535_FS_RESULT_F32X4 : sampler->result,
                               e->compared[in->src[0]], ch)
                     : decoded_channel(e, dst, e->value[in->src[0]], sampler->result,
                                       (uint32_t)e->decoded >> e->ir[in->src[0]].index & 1u, ch);
            /* the component times the inside flag plus the border colour's times the outside one; a
             * shadow read's value has its share */
            if (ok && bordered(sampler) && !e->compared[in->src[0]]) {
                const uint32_t o =
                    e->value[in->src[0]].number + (sampler->linear ? 4u : sample_words(sampler));
                /* a bilinear read's channels are its inside taps' already; a swizzle's constant
                 * takes their weight */
                const struct sgx535_use_operand inv =
                    sampler->linear &&
                            (!sampler->stride_mip_linear || sampler->stride_spatial_linear) &&
                            (!sel || sel <= SGX535_FS_SWIZZLE_A)
                        ? ONE
                        : TEMP(o + 1u);
                const int colour = constant(e, SGX535_FS_CONSTANT_BORDER,
                                            (uint32_t)e->ir[in->src[0]].index << 2 | in->comp),
                          t = temp(e);
                ok = colour >= 0 && t >= 0 &&
                     emit(e,
                          (struct sgx535_use_instruction){
                              .opcode = SGX535_USE_FMAD,
                              .dst = TEMP((uint32_t)t),
                              .src = {TEMP(o), reg(SGX535_USE_SA, (uint32_t)colour), ZERO}}) &&
                     emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                             .dst = dst,
                                                             .src = {dst, inv, TEMP((uint32_t)t)}});
                if (t >= 0)
                    release(e, (uint32_t)t);
            }
        }
        break;
    case SGX535_FS_LOAD: {
        /* The VAR's register stands for the value unless a STORE to the VAR comes before the
         * value's last use. */
        bool alias = true;
        for (uint32_t j = i + 1; j <= e->last[i] && j < e->count; j++)
            if (e->ir[j].op == SGX535_FS_STORE && e->ir[j].index == in->index)
                alias = false;
        if (!var_register(e, in->index))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        if (alias) {
            e->value[i] = TEMP(e->var_reg[in->index]);
            if (e->last[i] > e->var_last[in->index])
                e->var_last[in->index] = e->last[i];
            return SGX535_FS_OK;
        }
        if (!define(e, i, &dst))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        ok = copy(e, 0, dst, TEMP(e->var_reg[in->index]));
        break;
    }
    case SGX535_FS_KILL:
        if (e->kill_compare == in->src[0] + 1u)
            break; /* p1 already holds the passing condition */
        ok = kill_where(e, i, in->src[0]);
        break;
    case SGX535_FS_OUTPUT:
        a = operand(e, in->src[0], in->mod[0]);
        if (e->output_top[in->index]) {
            if (in->index == SGX535_FS_DEPTH)
                e->out->depth = a, e->out->writes_depth = 1;
            else
                e->out->color[in->index] = a;
            break;
        }
        if (!own_register(e, &e->output_reg[in->index]))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        dst = TEMP(e->output_reg[in->index]);
        if (in->index == SGX535_FS_DEPTH)
            e->out->depth = dst, e->out->writes_depth = 1;
        else
            e->out->color[in->index] = dst;
        ok = copy(e, 0, dst, a);
        break;
    case SGX535_FS_STORE:
        if (!var_register(e, in->index))
            return fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        a = operand(e, in->src[0], in->mod[0]);
        if (capped_store(in)) /* one test for a row of them */
            ok =
                (capped_store(in - 1) || past_cap(e)) && copy(e, 1, TEMP(e->var_reg[in->index]), a);
        else if (a.bank != SGX535_USE_R || a.number != e->var_reg[in->index] || a.mod)
            ok = copy(e, 0, TEMP(e->var_reg[in->index]), a);
        break;
    case SGX535_FS_IF:
        e->scope[e->depth++] = (struct scope){.op = SGX535_FS_IF};
        s = &e->scope[e->depth - 1u];
        ok = wait(e) && hold(e, in->src[0]) && branch(e, &s->other, 5, false);
        break;
    case SGX535_FS_ELSE:
        ok = wait(e) && branch(e, &s->exit, 0, false);
        ok = label_here(e, &s->other) && ok;
        break;
    case SGX535_FS_ENDIF:
        ok = wait(e);
        ok = label_here(e, &s->other) && ok;
        ok = label_here(e, &s->exit) && ok;
        e->depth--;
        break;
    case SGX535_FS_LOOP: {
        /* Every instance adds one to the program's round count (loop_rounds), and the top past the
         * draw's cap leaves (cap_test), so that a wrong condition cannot spin the USE past the job
         * timeout. Continues and ENDLOOP enter the next round through it. */
        const int slot = constant(e, SGX535_FS_CONSTANT_LOOP_CAP, 0); /* before the body's */
        if (slot < 0)
            return fail(e, i, "constants", SGX535_FS_ERR_LIMIT);
        e->scope[e->depth++] = (struct scope){.op = SGX535_FS_LOOP,
                                              .rounds = in->index ? in->index : LOOP_ROUNDS,
                                              .entered = price(e)};
        s = &e->scope[e->depth - 1u];
        ok = wait(e);
        ok = label_here(e, &s->top) && ok;
        if (!e->loops++)
            e->loop_top = e->out->instruction_count;
        ok = ok && emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                           .dst = TEMP(e->rounds),
                                                           .src = {TEMP(e->rounds), ONE, ONE}});
        e->cap_test = true;
        break;
    }
    case SGX535_FS_BREAK:
    case SGX535_FS_CONTINUE: {
        uint32_t d = e->depth;
        while (e->scope[d - 1u].op != SGX535_FS_LOOP)
            d--;
        ok = wait(e) && (in->op == SGX535_FS_BREAK ? branch(e, &e->scope[d - 1u].exit, 0, false)
                                                   : branch(e, &e->scope[d - 1u].top, 0, true));
        break;
    }
    case SGX535_FS_ENDLOOP:
        ok = wait(e) && branch(e, &s->top, 0, true);
        if (!--e->loops) {
            e->loop_instructions +=
                e->out->instruction_count - e->loop_top + (LOCAL_WEIGHT - 1u) * e->loop_local;
            e->loop_local = 0;
        }
        e->repeated += (s->rounds - 1u) * (price(e) - s->entered);
        ok = label_here(e, &s->exit) && ok;
        e->depth--;
        break;
    case SGX535_FS_SLT:
    case SGX535_FS_SGE:
    case SGX535_FS_SEQ:
    case SGX535_FS_SNE:
        return compare_value(e, i);
    case SGX535_FS_SEL:
        return select_value(e, i);
    default:
        return alu(e, i);
    }
    return ok ? SGX535_FS_OK : exhausted(e, i);
}

/* Whether I still belongs to the values a loop's rounds hand on: their LOADs, the STORE of one (a
 * register program's copy) or its way to local memory (spill_values), and what costs no code. A
 * local store of the program's own belongs to the round. */
static bool hands_on(const struct sgx535_fs_instruction *ir, uint32_t i)
{
    const struct sgx535_fs_instruction *in = &ir[i];
    return in->op == SGX535_FS_LOAD || in->op == SGX535_FS_CONST || in->op == SGX535_FS_UNIFORM ||
           in->op == SGX535_FS_LOCAL_INDEX ||
           (in->op == SGX535_FS_STORE && !in->imm && ir[in->src[0]].op == SGX535_FS_LOAD) ||
           (in->op == SGX535_FS_LOCAL_STORE && in->index && ir[in->src[1]].op == SGX535_FS_LOAD);
}
/* The end of a loop's top, behind the LOADs of the values its rounds hand on: a loop the cap ends
 * leaves with those of its last whole round, or with the ones it was entered with. */
static bool cap_test(struct emitter *e)
{
    e->cap_test = false;
    return past_cap(e) && branch(e, &e->scope[e->depth - 1u].exit, 1, false);
}

/* ---- COLOR0 as one integer instruction ------------------------------------------------------ */

/* GL's colour from UNORM8 bytes in one or two SOP2s, with no F32 math
 * (docs/internals/compiler/fragment.md#byte-forms). R, G and B have the same form: the saturated
 * sum of two sources, a product of up to three times 1, 2, 4 or 8, such a product of at most two
 * plus a source, or two sources weighted by a third (TERM_BLEND). A source is a direct U8X4
 * read, one USE makes (dword_read), a packed colour, a vec4 uniform the key packs, or an F32
 * colour the key marks unorm. */
struct byte_source {
    uint32_t id; /* the TEX + 1, the varying + 0x10000, or the uniform's dword + 0x20000 */
    struct sgx535_use_operand at;
    bool f32;     /* the unorm F32 colour: the epilogue packs it */
    bool uniform; /* a vec4 uniform in [0, 1]: the upload packs it into an SA word */
    bool read;    /* color_bytes() makes it, AT is its temporary */
    bool alpha;   /* its alpha byte, in R, G or B: a factor only */
    bool wide;    /* all four bytes alike */
    bool rounded; /* its byte is up to half a step of 255 off; else exact (a texel, a flat COL0) */
};
/* TERM_ADDX: the product of the first N - 1 factors times SCALE, plus the last. TERM_BLEND: f[0]
 * and f[1], each times its WEIGHT of f[2]. */
enum { TERM_SOURCE, TERM_MUL, TERM_ADD, TERM_ADDX, TERM_BLEND };
enum { WEIGHT_ZERO, WEIGHT_ONE, WEIGHT_X, WEIGHT_REST }; /* 0, 1, f[2] and 1 - f[2] */
struct byte_term {
    uint8_t op, n, scale; /* N factors of a product (or the two of a sum), times SCALE */
    uint8_t weight[2];
    struct byte_source f[3];
};

static bool f32_constant(const struct sgx535_fs_instruction *ir, uint16_t v, uint32_t bits)
{
    return ir[v].op == SGX535_FS_CONST && ir[v].imm == bits;
}
/* X without one bound of a clamp to [0, 1] around it (MIN 1 or MAX 0), or X. */
static uint16_t unbound(const struct sgx535_fs_instruction *ir, uint16_t x)
{
    const struct sgx535_fs_instruction *in = &ir[x];
    const uint32_t bound = in->op == SGX535_FS_MIN ? F32_ONE : 0u;
    if ((in->op != SGX535_FS_MIN && in->op != SGX535_FS_MAX) || in->mod[0] || in->mod[1])
        return x;
    return f32_constant(ir, in->src[1], bound)   ? in->src[0]
           : f32_constant(ir, in->src[0], bound) ? in->src[1]
                                                 : x;
}
/* X without a clamp to [0, 1] around it, in either order. */
static uint16_t unsaturated(const struct sgx535_fs_instruction *ir, uint16_t x)
{
    return unbound(ir, unbound(ir, x));
}
/* Whether the clamp unsaturated() takes off X has its MIN 1. */
static bool clamped_to_one(const struct sgx535_fs_instruction *ir, uint16_t x)
{
    const uint16_t inner = unbound(ir, x);
    return (inner != x && ir[x].op == SGX535_FS_MIN) ||
           (unbound(ir, inner) != inner && ir[inner].op == SGX535_FS_MIN);
}
/* The factors of X's product into LEAF and its constants 2, 4 and 8 into SCALE; false past three
 * factors or a scale of 8. A clamp around a product of scale 1 is dropped: the leaves are bytes, so
 * their product is in [0, 1]. */
static bool product_leaves(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t x,
                           unsigned depth, uint16_t leaf[3], unsigned *n, unsigned *scale)
{
    const struct sgx535_fs_instruction *in = &ir[x];
    const uint16_t inner = unsaturated(ir, x);
    unsigned one = 1;
    if (in->op == SGX535_FS_MUL && !in->mod[0] && !in->mod[1] && depth < 5 && in->src[0] < count &&
        in->src[1] < count)
        return product_leaves(ir, count, in->src[0], depth + 1, leaf, n, scale) &&
               product_leaves(ir, count, in->src[1], depth + 1, leaf, n, scale);
    if (inner != x && depth < 5)
        return product_leaves(ir, count, inner, depth + 1, leaf, n, &one) && one == 1;
    if (f32_constant(ir, x, F32_TWO) || f32_constant(ir, x, F32_FOUR) ||
        f32_constant(ir, x, F32_EIGHT)) {
        *scale *= in->imm == F32_TWO ? 2u : in->imm == F32_FOUR ? 4u : 8u;
        return *scale <= 8u;
    }
    if (*n == 3)
        return false;
    leaf[(*n)++] = x;
    return true;
}
/* The read IN, made in USE, leaves the unit's dword as it is: TEXC neither decodes nor weights
 * it. */
static bool dword_read(const struct emitter *e, const struct sgx535_fs_instruction *in)
{
    const struct sgx535_fs_sampler *s = &e->key->sampler[in->index];
    return !((uint32_t)e->decoded >> in->index & 1u) && !s->linear && !bordered(s);
}
static bool byte_source(const struct emitter *e, uint16_t x, unsigned k, struct byte_source *out)
{
    const struct sgx535_fs_instruction *in = &e->ir[x];
    if (in->op == SGX535_FS_TEXC) {
        const struct sgx535_fs_instruction *t = &e->ir[in->src[0]];
        const struct sgx535_fs_sampler *s = &e->key->sampler[t->index];
        const bool direct = sgx535_fs_direct(e->ir, e->key, e->decoded, t);
        const unsigned ch =
            s->swizzle[in->comp] ? s->swizzle[in->comp] - SGX535_FS_SWIZZLE_R : in->comp;
        if ((!direct && !dword_read(e, t)) || s->compare || s->wrap[2] ||
            s->result != SGX535_FS_RESULT_U8X4 || (ch != k && ch != 3))
            return false;
        *out = (struct byte_source){.id = in->src[0] + 1u,
                                    .at = reg(SGX535_USE_PA, e->texture_pa[in->src[0]]),
                                    .read = !direct,
                                    .alpha = ch != k};
        return true;
    }
    /* color_bytes() chooses the SA word */
    if (in->op == SGX535_FS_UNIFORM) {
        const bool scalar = e->key->unorm_channels & SGX535_FS_UNIFORM_SCALAR;
        *out = (struct byte_source){.id = e->key->unorm_uniform - 1u + 0x20000u,
                                    .at = none,
                                    .uniform = true,
                                    .wide = scalar,
                                    .rounded = true};
        return !in->comp && e->key->unorm_uniform && (e->key->unorm_channels >> k & 1u) &&
               in->index + 1u == e->key->unorm_uniform + (scalar ? 0u : k);
    }
    if (in->op != SGX535_FS_INPUT || (in->comp != k && in->comp != 3) ||
        e->key->varying[in->index].components != 4)
        return false;
    const struct sgx535_fs_varying *v = &e->key->varying[in->index];
    *out = (struct byte_source){.id = in->index + 0x10000u,
                                .at = reg(SGX535_USE_PA, e->varying_pa[in->index]),
                                .f32 = !v->packed,
                                .alpha = in->comp != k,
                                .rounded = !v->packed || v->interp != SGX535_FS_FLAT};
    return !out->f32 || (e->key->unorm >> in->index & 1u);
}
/* A sampler bordered in USE reads its border word outside, which a format's ONE does not set to 1
 * (an RGBA view over X8 storage), so its channel is not 1 there. */
bool sgx535_fs_sampler_one(const struct sgx535_fs_sampler *s, unsigned comp)
{
    return comp < 4 && s->swizzle[comp] == SGX535_FS_SWIZZLE_ONE && !bordered(s);
}
static bool texel_one(const struct emitter *e, uint16_t x)
{
    const struct sgx535_fs_instruction *in = &e->ir[x];
    return in->op == SGX535_FS_TEXC &&
           sgx535_fs_sampler_one(&e->key->sampler[e->ir[in->src[0]].index], in->comp);
}
/* IN as a sum of TERM's two values: an ADD, or an FMAD without modifiers one of whose factors is
 * 1.0, as a uniform that holds it leaves behind (sgx535_fs_fold_products). */
static bool sum_terms(const struct sgx535_fs_instruction *ir, uint32_t count,
                      const struct sgx535_fs_instruction *in, uint16_t term[2])
{
    term[0] = in->src[0], term[1] = in->src[1];
    if (in->op != SGX535_FS_MAD || in->mod[0] || in->mod[1] || in->mod[2])
        return in->op == SGX535_FS_ADD;
    term[1] = in->src[2];
    for (unsigned s = 0; s < 2; s++)
        if (in->src[s] < count && f32_constant(ir, in->src[s], F32_ONE)) {
            term[0] = in->src[1 - s];
            return true;
        }
    return false;
}
/* X (times Y when TWO: an FMAD's factors) as a product of byte sources; a factor of 1 is
 * dropped. */
static bool product_term(const struct emitter *e, uint16_t x, uint16_t y, bool two, unsigned k,
                         struct byte_term *out)
{
    uint16_t leaf[3];
    unsigned n = 0, m = 0, scale = 1;
    if (!product_leaves(e->ir, e->count, two ? x : unsaturated(e->ir, x), 0, leaf, &n, &scale) ||
        (two && !product_leaves(e->ir, e->count, y, 0, leaf, &n, &scale)) || !n)
        return false;
    *out = (struct byte_term){.scale = (uint8_t)scale};
    for (unsigned i = 0; i < n; i++)
        if (!texel_one(e, leaf[i]) && !byte_source(e, leaf[i], k, &out->f[m++]))
            return false;
    out->op = m == 1 ? TERM_SOURCE : TERM_MUL;
    out->n = (uint8_t)m;
    return m > 0;
}
/* A signed product of leaves, and factors it has still to be multiplied by. */
struct product {
    bool minus;
    uint8_t n, factors;
    uint16_t leaf[3], factor[4];
};
struct product_sum {
    struct product term[4];
    unsigned n, visits;
};
/* Adds P's value to SUM as products of leaves, whichever way sums and products nest in the IR;
 * false past the room of either struct. */
static bool expand(const struct sgx535_fs_instruction *ir, struct product p,
                   struct product_sum *sum)
{
    if (sum->visits++ == 64)
        return false;
    if (!p.factors) {
        if (sum->n == 4)
            return false;
        sum->term[sum->n++] = p;
        return true;
    }
    const uint16_t v = p.factor[--p.factors];
    const struct sgx535_fs_instruction *in = &ir[v];
    const bool two = in->op == SGX535_FS_MUL || in->op == SGX535_FS_MAD;
    if (!two && in->op != SGX535_FS_ADD) {
        if (in->op == SGX535_FS_CONST && !(in->imm & ~F32_MINUS_ZERO))
            return true;
        if (!f32_constant(ir, v, F32_ONE)) {
            if (p.n == 3)
                return false;
            p.leaf[p.n++] = v;
        }
        return expand(ir, p, sum);
    }
    /* a product's two factors, then a sum's terms */
    for (unsigned s = 0, n = sgx535_fs_sources(in); s < n; s++) {
        struct product q = p;
        if (q.factors + 2u > 4u || (in->mod[s] & SGX535_USE_ABS))
            return false;
        q.minus ^= (in->mod[s] & SGX535_USE_NEG) != 0;
        q.factor[q.factors++] = in->src[s];
        if (two && !s) {
            if (in->mod[1] & SGX535_USE_ABS)
                return false;
            q.minus ^= (in->mod[1] & SGX535_USE_NEG) != 0;
            q.factor[q.factors++] = in->src[++s];
        }
        if (!expand(ir, q, sum))
            return false;
    }
    return true;
}
static bool same_source(const struct byte_source *a, const struct byte_source *b)
{
    return a->id == b->id && a->alpha == b->alpha;
}
/* X as one or two sources, each times 1, one source W or 1 - W: a lerp, texels over a colour, a
 * share of a colour. Its real value is what counts, so every nesting of the IR matches. */
static bool blend_term(const struct emitter *e, uint16_t x, unsigned k, struct byte_term *out)
{
    struct product_sum sum = {.n = 0};
    struct byte_source f[4][2], w = {0};
    unsigned n[4] = {0}, terms = 0, used = 0;
    if (!expand(e->ir, (struct product){.factors = 1, .factor = {unsaturated(e->ir, x)}}, &sum) ||
        sum.n < 2)
        return false;
    for (unsigned i = 0; i < sum.n; i++) {
        for (unsigned j = 0; j < sum.term[i].n; j++) {
            if (texel_one(e, sum.term[i].leaf[j]))
                continue;
            if (n[i] == 2 || !byte_source(e, sum.term[i].leaf[j], k, &f[i][n[i]++]))
                return false;
        }
        if (!n[i])
            return false;
    }
    /* S less S W is S times 1 - W */
    uint8_t weight[4] = {0};
    for (unsigned j = 0; j < sum.n; j++)
        for (unsigned i = 0; sum.term[j].minus && n[j] == 2 && i < 2 * sum.n; i++) {
            const unsigned s = i / 2;
            if (sum.term[s].minus || n[s] != 1 || weight[s] || !same_source(&f[s][0], &f[j][i % 2]))
                continue;
            w = f[s][1] = f[j][1 - i % 2];
            weight[s] = WEIGHT_REST;
            used |= 1u << j;
            break;
        }
    *out = (struct byte_term){.op = TERM_BLEND, .n = 3, .scale = 1};
    for (unsigned i = 0; i < sum.n; i++) {
        if (sum.term[i].minus)
            continue;
        if (!weight[i])
            weight[i] = n[i] == 2 ? WEIGHT_X : WEIGHT_ONE;
        const unsigned by =
            weight[i] == WEIGHT_REST || !(f[i][0].alpha || same_source(&f[i][0], &w));
        const struct byte_source share = f[i][weight[i] == WEIGHT_ONE ? 0 : 1 - by];
        if (terms == 2 || share.alpha)
            return false;
        if (weight[i] != WEIGHT_ONE) {
            if (w.id && !same_source(&w, &f[i][by]))
                return false;
            w = f[i][by];
        }
        used |= 1u << i;
        out->f[terms] = share, out->weight[terms++] = weight[i];
    }
    if (used != (1u << sum.n) - 1u || !w.id)
        return false;
    if (terms == 1)
        out->f[1] = w, out->f[1].alpha = false;
    out->f[2] = w;
    return true;
}
/* FUSED: X is an FMAD that stands for its product alone (struct fog_shape). */
static bool byte_term(const struct emitter *e, uint16_t x, bool fused, unsigned k,
                      struct byte_term *out)
{
    const uint16_t y = unsaturated(e->ir, x);
    const struct sgx535_fs_instruction *in = &e->ir[y];
    uint16_t sum[2];
    if (fused)
        return product_term(e, in->src[0], in->src[1], true, k, out);
    const bool two = sum_terms(e->ir, e->count, in, sum);
    if (in->op == SGX535_FS_MAD && !two) {
        struct byte_source added;
        if (in->mod[0] || in->mod[1] || in->mod[2] || !byte_source(e, in->src[2], k, &added) ||
            !product_term(e, in->src[0], in->src[1], true, k, out) || out->n >= 3 ||
            (out->n < 2 && out->scale < 2))
            return false;
        out->op = TERM_ADDX;
        out->f[out->n++] = added;
        return true;
    }
    if (!two)
        return product_term(e, y, 0, false, k, out);
    *out = (struct byte_term){.op = TERM_ADD, .n = 2, .scale = 1};
    if (in->mod[0] || in->mod[1])
        return false;
    if (byte_source(e, sum[0], k, &out->f[0]) && byte_source(e, sum[1], k, &out->f[1]))
        return true;
    /* a product plus a source: its byte saturation is GL's clamp of the product, which adds nothing
     * below the sum's (both are at least 0) */
    for (unsigned j = 0; j < 2; j++) {
        struct byte_source added;
        if (byte_source(e, sum[1 - j], k, &added) && product_term(e, sum[j], 0, false, k, out) &&
            out->n < 3 && (out->n > 1 || out->scale > 1)) {
            out->op = TERM_ADDX;
            out->f[out->n++] = added;
            return true;
        }
    }
    return false;
}
/* Whether the bytes of T end within two steps of 255 of its value. The byte of a uniform, an F32
 * colour or a smooth packed one is up to half a step off, which the scale multiplies. A SOP2 rounds
 * a product by up to half a step, which what follows it multiplies (byte_chain). Sums are exact,
 * and the two weights of a blend are 2 at most: neither passes two steps. HALF counts half steps,
 * and five of them round to two steps. */
static bool rounding_bounded(const struct byte_term *t)
{
    const unsigned factors = t->op == TERM_ADDX ? t->n - 1u : t->n;
    unsigned half = 0;
    if (t->op == TERM_ADD || t->op == TERM_BLEND)
        return true;
    for (unsigned n = 0; n < factors; n++)
        half += t->f[n].rounded ? t->scale : 0u;
    if (factors == 3)
        half += t->scale + 1u; /* the first SOP2's, scaled by the second, and the second's */
    else if (factors == 2)
        half += t->scale > 2 ? t->scale / 2u : 1u; /* at a scale of 2, then doubled */
    if (t->op == TERM_ADDX)
        half += t->f[factors].rounded;
    return half <= 5;
}
/* Channel K of the colour X. A blend of two sources is one SOP2 where a product plus a source,
 * which any three take, is two. */
static bool channel_term(const struct emitter *e, uint16_t x, bool fused, unsigned k,
                         struct byte_term *out)
{
    struct byte_term blend;
    const bool term = byte_term(e, x, fused, k, out) && rounding_bounded(out);
    if (fused || (term && out->op != TERM_ADDX) || !blend_term(e, x, k, &blend) ||
        (term && blend.f[2].id != blend.f[0].id && blend.f[2].id != blend.f[1].id))
        return term;
    *out = blend;
    return true;
}
/* F as a SOP2 factor: s1 or s2 (SECOND), or that source's alpha in R, G and B. */
static uint8_t byte_selector(const struct byte_source *f, bool second)
{
    return (uint8_t)(1u + second + (f->alpha ? 2u : 0u));
}
/* TERM's SOP2 factors of src1 and src2 (zero 0, s1 or s1a 1, s2 or s2a 2, in R, G and B s1a 3 and
 * s2a 4; ONE is zero complemented) with the ADD op; a scale of 2 adds the
 * product, or a lone source, to itself. False when it needs another source, a source twice beside
 * another, three factors or a scale of 4. */
static bool byte_factors(const struct byte_term *t, uint32_t src1, uint32_t src2, uint8_t sel[2],
                         uint8_t comp[2])
{
    const bool one = src1 == src2;
    const uint32_t a = t->f[0].id, b = t->f[t->n - 1].id;
    sel[0] = sel[1] = comp[0] = comp[1] = 0;
    for (unsigned n = 0; n < t->n; n++)
        if (t->f[n].id != src1 && t->f[n].id != src2)
            return false;
    if (t->op == TERM_BLEND) {
        const struct byte_source *w = &t->f[2];
        const unsigned at = a == src1 ? 0 : 1; /* f[0]'s place */
        if (t->f[1].id != (at ? src1 : src2))
            return false;
        for (unsigned i = 0; i < 2; i++) {
            const uint8_t weight = t->weight[i];
            sel[at ^ i] = weight >= WEIGHT_X ? byte_selector(w, w->id != src1) : 0u;
            comp[at ^ i] = weight == WEIGHT_ONE || weight == WEIGHT_REST;
        }
        return true;
    }
    const struct byte_source *x = &t->f[a == src1 ? 0 : t->n - 1],
                             *y = &t->f[a == src1 ? t->n - 1 : 0]; /* a product's src1 and src2 */
    const bool alpha = x->alpha || y->alpha;
    if (t->op == TERM_ADDX || t->n > 2 || t->scale > 2 || (t->scale == 2 && t->op == TERM_ADD) ||
        (alpha && (t->op != TERM_MUL || t->scale == 2 || (x->alpha && y->alpha))))
        return false;
    if (t->op == TERM_SOURCE && t->scale == 1)
        comp[a == src1 ? 0 : 1] = 1;
    else if (t->op != TERM_MUL && (one || a != b))
        comp[0] = comp[1] = 1; /* the sum, or the lone source twice */
    else if (t->op == TERM_MUL && (one || a != b)) {
        /* src1 times src2, plus src2 times src1 */
        sel[0] = x->alpha ? 0u : byte_selector(y, true);
        sel[1] = t->scale == 2 || x->alpha ? byte_selector(x, false) : 0u;
    } else if (t->op == TERM_MUL && t->scale == 1) /* a source squared, or times its alpha */
        sel[a == src1 ? 0 : 1] = byte_selector(x->alpha ? x : y, a != src1);
    else
        return false;
    return true;
}
/* byte_factors() with a scale past 2 left to DOUBLED doublings of the result (DOUBLING). They add
 * nothing below the final clamp, as the values are at least 0. */
static bool doubled_factors(struct byte_term t, bool doubling, uint32_t src1, uint32_t src2,
                            uint8_t sel[2], uint8_t comp[2], uint8_t *doubled)
{
    *doubled = 0;
    while (doubling && t.scale > 2 && t.op != TERM_ADD)
        t.scale /= 2, ++*doubled;
    return byte_factors(&t, src1, src2, sel, comp);
}
/* Two SOP2s where one cannot: the first of src1 and src2 into a temporary R, the second of R and X,
 * the third source (0: none, R again). SEL and COMP hold the first's, then the second's. DOUBLING,
 * tried after the forms without it, adds DOUBLED[h] SOP2s of R plus R between them where a scale of
 * 8 needs them, before X is added. Never before X multiplies in: that product would have to be
 * clamped first. */
static bool byte_chain(const struct byte_term term[4], uint32_t src1, uint32_t src2, uint32_t x,
                       bool doubling, uint8_t sel[2][4], uint8_t comp[2][4], uint8_t doubled[2])
{
    for (unsigned h = 0; h < 2; h++) {
        struct byte_term t = term[h ? 3 : 0];
        uint8_t *s = &sel[1][2 * h], *c = &comp[1][2 * h], *s0 = &sel[0][2 * h],
                *c0 = &comp[0][2 * h];
        unsigned with = 0, at = 0;
        for (unsigned i = 0; i < t.n; i++)
            if (t.f[i].id == x)
                with++, at = i;
        s[0] = s[1] = c[0] = c[1] = 0;
        doubled[h] = 0;
        if (t.op == TERM_BLEND)
            return false;
        const bool alpha = with && t.f[at].alpha;
        if (t.op == TERM_ADDX) {
            if (!x || with != 1 || t.f[t.n - 1].id != x || alpha)
                return false;
            t.n--;
            t.op = t.n == 1 ? TERM_SOURCE : TERM_MUL;
            if (!doubled_factors(t, doubling, src1, src2, s0, c0, &doubled[h]))
                return false;
            c[0] = c[1] = 1; /* R plus X */
        } else if (doubling && t.op == TERM_SOURCE && t.scale == 1 && with == 1 && !alpha) {
            s0[0] = s0[1] = c0[1] = 0, c0[0] = 1; /* unread: src1 alone, as other colours send */
            c[1] = 1;                             /* X alone */
        } else if (with) {
            const unsigned scale = t.scale;
            if (with > 1 || t.op != TERM_MUL || scale > (alpha ? 1u : 2u))
                return false;
            t.f[at] = t.f[--t.n];
            t.op = t.n == 1 ? TERM_SOURCE : TERM_MUL, t.scale = 1;
            if (!byte_factors(&t, src1, src2, s0, c0))
                return false;
            s[0] = alpha ? 4u : 2u;      /* R times X */
            s[1] = scale == 2 ? 1u : 0u; /* plus X times R */
        } else if (byte_factors(&t, src1, src2, s0, c0)) {
            c[0] = 1; /* R alone */
        } else if (x) {
            if (!doubling || !doubled_factors(t, doubling, src1, src2, s0, c0, &doubled[h]))
                return false;
            c[0] = 1; /* R, doubled, alone */
        } else {
            t.scale /= 2;
            if (!t.scale || !doubled_factors(t, doubling, src1, src2, s0, c0, &doubled[h]))
                return false;
            c[0] = c[1] = 1; /* R plus R */
        }
    }
    return true;
}
/* Two SOP2s for a blend of three sources: the first puts the one of src1 and src2 that is no weight
 * beside the weight, in the alpha of a temporary R, the second blends R with X by that alpha. R
 * holds no alpha of the first source, so the colour's reads the weight and X alone. */
static bool byte_weighted(const struct byte_term term[4], uint32_t src1, uint32_t src2, uint32_t x,
                          uint8_t sel[2][4], uint8_t comp[2][4])
{
    struct byte_term t = term[0], a = term[3];
    const unsigned w = t.f[2].id == src1 ? 0 : 1, base = t.f[0].id == x ? 1 : 0;
    if (t.op != TERM_BLEND || !x || t.f[2].id != (w ? src2 : src1) || t.f[1 - base].id != x ||
        t.f[base].id != (w ? src1 : src2) || (!t.f[2].alpha && !t.f[2].wide))
        return false;
    memset(sel[0], 0, sizeof(sel[0])), memset(comp[0], 0, sizeof(comp[0]));
    comp[0][1 - w] = comp[0][2 + w] = 1;
    t.f[base].id = t.f[2].id, t.f[2].alpha = true;
    return byte_factors(&t, t.f[2].id, x, &sel[1][0], &comp[1][0]) &&
           byte_factors(&a, t.f[2].id, x, &sel[1][2], &comp[1][2]);
}

/* ---- GL's fog after a colour of bytes ------------------------------------------------------- */

/* Mesa's fog lowering (st_nir_lower_fog) on COLOR0, or a mix(): R, G and B are C f + F (1 - f), the
 * alpha C's. F is three dwords of a uniform, f one clamped F32 scalar of varyings, uniforms and
 * arithmetic (docs/internals/compiler/fragment.md#matched-shape). COLOUR: C's four values, a FUSED
 * one an FMAD whose product alone is C; FOG: F's uniforms; G: f without its clamp, which PCKU8F32
 * applies; SWAPPED: f weighs F, and 1 - f C. */
struct fog_shape {
    uint16_t colour[4], fog[3], f, g;
    int32_t base;
    bool fused[3], swapped;
};
static bool is_one(const struct sgx535_fs_instruction *ir, uint16_t v)
{
    return ir[v].op == SGX535_FS_CONST && ir[v].imm == F32_ONE;
}
/* 1 - F as ADD(1, -F) in either order: F, else NO_VALUE. */
static uint16_t one_minus(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t v)
{
    const struct sgx535_fs_instruction *in = &ir[v];
    if (v >= count || in->op != SGX535_FS_ADD || in->src[0] >= count || in->src[1] >= count)
        return NO_VALUE;
    for (unsigned j = 0; j < 2; j++)
        if (is_one(ir, in->src[j]) && !in->mod[j] && in->mod[1 - j] == SGX535_USE_NEG)
            return in->src[1 - j];
    return NO_VALUE;
}
static bool fog_channel(const struct sgx535_fs_instruction *ir, uint16_t v)
{
    return ir[v].op == SGX535_FS_UNIFORM && !ir[v].comp;
}
/* F's channel times 1 - f, in either order. */
static bool fog_term(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t v,
                     uint16_t *uniform, uint16_t *f)
{
    const struct sgx535_fs_instruction *in = &ir[v];
    if (v >= count || in->op != SGX535_FS_MUL || in->mod[0] || in->mod[1])
        return false;
    for (unsigned j = 0; j < 2; j++) {
        const uint16_t u = in->src[j], g = one_minus(ir, count, in->src[1 - j]);
        if (u < count && g != NO_VALUE && fog_channel(ir, u)) {
            *uniform = u, *f = g;
            return true;
        }
    }
    return false;
}
/* V = X times F in either order: X, else NO_VALUE. */
static uint16_t times(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t v,
                      uint16_t f)
{
    const struct sgx535_fs_instruction *in = &ir[v];
    if (v >= count || in->op != SGX535_FS_MUL || in->mod[0] || in->mod[1])
        return NO_VALUE;
    return in->src[1] == f ? in->src[0] : in->src[0] == f ? in->src[1] : NO_VALUE;
}
/* D = X - Z: X, or D itself where X is a product fused with the subtraction (FUSED), else
 * NO_VALUE. */
static uint16_t minuend(const struct sgx535_fs_instruction *ir, uint16_t d, uint16_t z, bool *fused)
{
    const struct sgx535_fs_instruction *in = &ir[d];
    *fused = in->op == SGX535_FS_MAD;
    if (*fused)
        return in->src[2] == z && in->mod[2] == SGX535_USE_NEG && !in->mod[0] && !in->mod[1]
                   ? d
                   : NO_VALUE;
    for (unsigned j = 0; in->op == SGX535_FS_ADD && j < 2; j++)
        if (in->src[j] == z && in->mod[j] == SGX535_USE_NEG && !in->mod[1 - j])
            return in->src[1 - j];
    return NO_VALUE;
}
/* V = mix(F, C, f), F + f (C - F), or mix(C, F, f), C + f (F - C) (SWAPPED): C, else NO_VALUE.
 * Where C is a product FUSED with a sum, that FMAD stands for it. */
static uint16_t fog_mix(const struct sgx535_fs_instruction *ir, uint16_t v, uint16_t *uniform,
                        uint16_t *f, bool *fused, bool *swapped)
{
    const struct sgx535_fs_instruction *in = &ir[v];
    if (in->op != SGX535_FS_MAD || in->mod[0] || in->mod[1] || in->mod[2])
        return NO_VALUE;
    const uint16_t z = in->src[2];
    for (unsigned j = 0; j < 2; j++) {
        const uint16_t x = minuend(ir, in->src[1 - j], z, fused);
        *swapped = !fog_channel(ir, z);
        *uniform = *swapped ? x : z, *f = in->src[j];
        if (x != NO_VALUE && fog_channel(ir, *uniform))
            return *swapped ? z : x;
    }
    /* C = a b: a b + f (F - a b), its sum and its difference both fused */
    *fused = *swapped = true;
    for (unsigned j = 0; ir[z].op == SGX535_FS_MUL && !ir[z].mod[0] && !ir[z].mod[1] && j < 2;
         j++) {
        const struct sgx535_fs_instruction *d = &ir[ir[z].src[1 - j]];
        *uniform = d->src[2], *f = ir[z].src[j];
        if (d->op == SGX535_FS_MAD && d->src[0] == in->src[0] && d->src[1] == in->src[1] &&
            (d->mod[0] ^ d->mod[1]) == SGX535_USE_NEG && !(d->mod[0] & d->mod[1]) && !d->mod[2] &&
            fog_channel(ir, *uniform))
            return v;
    }
    return NO_VALUE;
}
/* Whether V is a scalar of varyings, uniforms, constants and arithmetic (no texel, no flow). */
static bool fog_factor(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t v,
                       unsigned depth)
{
    if (v >= count || depth > 8)
        return false;
    switch (ir[v].op) {
    case SGX535_FS_CONST:
    case SGX535_FS_INPUT:
    case SGX535_FS_UNIFORM:
        return ir[v].op != SGX535_FS_UNIFORM || !ir[v].comp;
    case SGX535_FS_MAD:
        if (!fog_factor(ir, count, ir[v].src[2], depth + 1))
            return false;
        /* fallthrough */
    case SGX535_FS_MUL:
    case SGX535_FS_ADD:
    case SGX535_FS_MIN:
    case SGX535_FS_MAX:
        if (!fog_factor(ir, count, ir[v].src[1], depth + 1))
            return false;
        /* fallthrough */
    case SGX535_FS_MOV:
    case SGX535_FS_EXP2:
        return fog_factor(ir, count, ir[v].src[0], depth + 1);
    default:
        return false;
    }
}
static bool fog_shape(const struct sgx535_fs_instruction *ir, uint32_t count, struct fog_shape *out)
{
    uint16_t output[4] = {NO_VALUE, NO_VALUE, NO_VALUE, NO_VALUE}, f = NO_VALUE;
    for (uint32_t i = 0; ir && i < count; i++)
        if (ir[i].op == SGX535_FS_OUTPUT && ir[i].index <= SGX535_FS_COLOR_A && !ir[i].mod[0])
            output[ir[i].index] = ir[i].src[0];
    out->base = -1;
    for (unsigned k = 0; k < 3; k++) {
        const struct sgx535_fs_instruction *in = output[k] < count ? &ir[output[k]] : NULL;
        uint16_t uniform = NO_VALUE, c = NO_VALUE, g = NO_VALUE;
        bool swapped = false;
        out->fused[k] = false;
        if (in && in->op == SGX535_FS_ADD && !in->mod[0] && !in->mod[1]) {
            for (unsigned j = 0; j < 2 && c == NO_VALUE; j++)
                if (fog_term(ir, count, in->src[j], &uniform, &g))
                    c = times(ir, count, in->src[1 - j], g);
        } else if (in && in->op == SGX535_FS_MAD && !in->mod[0] && !in->mod[1] && !in->mod[2] &&
                   fog_term(ir, count, in->src[2], &uniform, &g))
            c = in->src[1] == g ? in->src[0] : in->src[0] == g ? in->src[1] : NO_VALUE;
        else if (in &&
                 (c = fog_mix(ir, output[k], &uniform, &g, &out->fused[k], &swapped)) != NO_VALUE) {
            const uint16_t rest = one_minus(ir, count, g);
            if (rest != NO_VALUE) /* the factor is 1 - f */
                g = rest, swapped = !swapped;
        }
        if (c == NO_VALUE || (k && (g != f || swapped != out->swapped)) ||
            (k && (int32_t)ir[uniform].index != out->base + (int32_t)k) || ir[uniform].index < k)
            return false;
        f = g, out->swapped = swapped;
        out->base = (int32_t)(ir[uniform].index - k);
        out->colour[k] = c, out->fog[k] = uniform;
    }
    if (output[3] == NO_VALUE)
        return false;
    out->colour[3] = output[3];
    /* the clamp: MIN 1 and MAX 0, or MIN 1 alone over an EXP2 (never below 0); PCKU8F32 saturates
     * as the clamp does, NaN to 0 */
    bool low = false, high = false;
    uint16_t g = f;
    for (unsigned round = 0; round < 2; round++) {
        const uint16_t inner = unbound(ir, g);
        if (inner == g)
            break;
        low |= ir[g].op == SGX535_FS_MAX, high |= ir[g].op == SGX535_FS_MIN;
        g = inner;
    }
    if (!high || (!low && ir[g].op != SGX535_FS_EXP2) || !fog_factor(ir, count, g, 0))
        return false;
    out->f = f, out->g = g;
    return true;
}
int32_t sgx535_fs_fog_uniform(const struct sgx535_fs_instruction *ir, uint32_t count)
{
    struct fog_shape s;
    return fog_shape(ir, count, &s) ? s.base : -1;
}

/* The F32 values C as DST's bytes, C[0] in R's place: G and R into bytes 1 and 2, then B and A into
 * 0 and 3. Packs take no modifiers. */
static bool pack_bytes(struct emitter *e, const struct sgx535_use_operand c[4],
                       struct sgx535_use_operand dst)
{
    for (unsigned k = 0; k < 2; k++) {
        const struct sgx535_use_operand low = c[1 + k], high = c[3 * k];
        if (low.mod || high.mod ||
            !emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_PCKU8F32,
                                                     .scale = 1,
                                                     .writemask = 1,
                                                     .mask = k ? 9 : 6,
                                                     .dst = dst,
                                                     .src = {none, low, high}}))
            return false;
    }
    return true;
}
/* Closes NEED, a set of statements outside control flow, over what they read. */
static void close_need(const struct emitter *e, bool need[])
{
    for (uint32_t i = e->count; i--;)
        for (unsigned j = 0; need[i] && j < sgx535_fs_sources(&e->ir[i]); j++)
            need[e->ir[i].src[j]] = true;
}
/* COLOR0 from TERM (R, G and B alike); false where no byte form fits. Only with EMIT does it write
 * the program. DEAD: the alpha is unread, R's term stands in its place, and its half is never
 * doubled. FOG: fog follows, for which an F32 colour alone is packed too. */
static bool color_bytes(struct emitter *e, struct byte_term term[4], bool emit, bool dead, bool fog)
{
    struct sgx535_fs_program *p = e->out;
    struct byte_source src[3] = {{0}};
    unsigned sources = 0;
    uint8_t sel[2][4], comp[2][4], doubled[2] = {0, 0};
    uint32_t x = 0;
    bool chain = false;
    for (unsigned k = 0; k < 4; k++)
        for (unsigned n = 0; n < term[k].n; n++) {
            unsigned j = 0;
            while (j < sources && src[j].id != term[k].f[n].id)
                j++;
            if (j == 3)
                return false;
            if (j == sources)
                src[sources++] = term[k].f[n];
        }
    /* the F32 colour is src1, which the epilogue packs; a lone source is both */
    if (sources == 2 && src[1].f32) {
        const struct byte_source t = src[0];
        src[0] = src[1], src[1] = t;
    }
    if (sources == 1)
        src[1] = src[0];
    const bool copy = sources == 1 && term[0].op == TERM_SOURCE && term[3].op == TERM_SOURCE &&
                      term[0].scale == 1 && term[3].scale == 1;
    if (sources == 3 || (src[1].f32 && !(copy && fog)) ||
        !byte_factors(&term[0], src[0].id, src[1].id, &sel[0][0], &comp[0][0]) ||
        !byte_factors(&term[3], src[0].id, src[1].id, &sel[0][2], &comp[0][2])) {
        /* bytes once more than beside one source: not for a colour alone, nor scaled past 2 */
        if (src[0].f32 + src[1].f32 + src[2].f32 > 1 ||
            ((src[0].f32 || src[1].f32 || src[2].f32) &&
             (sources == 1 || term[0].scale > 2 || term[3].scale > 2)))
            return false;
        /* the doublings only where the two SOP2s alone cannot */
        for (unsigned doubling = 0; doubling < 2 && !chain; doubling++) {
            if (sources < 3)
                chain = byte_chain(term, src[0].id, src[1].id, 0, doubling, sel, comp, doubled);
            /* the second SOP2 takes the third source: the last that fits */
            for (unsigned n = 3; sources == 3 && n-- > 0 && !chain;) {
                const struct byte_source t = src[n];
                src[n] = src[2], src[2] = t;
                chain =
                    byte_weighted(term, src[0].id, src[1].id, src[2].id, sel, comp) ||
                    byte_chain(term, src[0].id, src[1].id, src[2].id, doubling, sel, comp, doubled);
                if (!chain)
                    src[2] = src[n], src[n] = t;
            }
        }
        if (!chain)
            return false;
        if (dead)
            doubled[1] = 0;
        x = sources == 3 ? src[2].id : 0u;
    }
    if (!emit)
        return true;
    /* SOP2 addresses SA words below 64 only */
    for (unsigned n = 0; n < 3; n++)
        if (src[n].uniform) {
            const int sa = constant(e,
                                    e->key->unorm_channels & SGX535_FS_UNIFORM_SCALAR
                                        ? SGX535_FS_CONSTANT_UNIFORM_U8X1
                                        : SGX535_FS_CONSTANT_UNIFORM_U8X4,
                                    e->key->unorm_uniform - 1u);
            if (sa < 0 || sa >= 64)
                return false;
            for (unsigned m = 0; m < 3; m++)
                if (src[m].uniform)
                    src[m].at = reg(SGX535_USE_SA, (uint32_t)sa);
            break;
        }
    /* The reads and the discards. What does not fit here does not in the F32 program, which has the
     * same and more, but that one can spill (compile_form() starts it anew). */
    bool need[SGX535_FS_MAX_INSTRUCTIONS] = {false};
    for (uint32_t i = 0; i < e->count; i++)
        need[i] = e->ir[i].op == SGX535_FS_KILL;
    for (unsigned n = 0; n < 3; n++)
        if (src[n].read)
            need[src[n].id - 1u] = true, e->last[src[n].id - 1u] = e->count;
    close_need(e, need);
    if (kill_flag(e) != SGX535_FS_OK)
        return false;
    for (uint32_t i = 0; i < e->count; i++) {
        if (!need[i])
            continue;
        if (statement(e, i) != SGX535_FS_OK)
            return false;
        retire(e, i);
    }
    for (unsigned n = 0; n < 3; n++)
        if (src[n].read) {
            src[n].at = e->value[src[n].id - 1u];
            p->color_temps |= UINT64_C(1) << src[n].at.number;
        }
    /* A chain reads an F32 colour's bytes from a temporary. */
    for (unsigned n = 0; chain && n < 3; n++)
        if (src[n].f32) {
            struct sgx535_use_operand c[4];
            const int t = temp(e);
            for (unsigned k = 0; k < 4; k++)
                c[k] = reg(SGX535_USE_PA, (uint32_t)src[n].at.number + k);
            if (t < 0 || !pack_bytes(e, c, TEMP(t)))
                return false;
            p->color_temps |= UINT64_C(1) << t;
            src[n].at = TEMP(t);
        }
    if (!wait(e))
        return false;
    if (chain) {
        /* the second's src1 is the first's temporary, which the epilogue names */
        p->color_pre = sgx535_fs_sop2(src[0].at, src[1].at, sel[0], comp[0], 0, 0);
        p->color_word = sgx535_fs_sop2(none, x ? src[2].at : none, sel[1], comp[1], 0, 0);
        p->color_third = x != 0;
        p->color_form = SGX535_FS_COLOR_CHAINED_WORD;
        p->color_scale = term[0].scale > term[3].scale ? term[0].scale : term[3].scale;
        /* R plus R in a half doubled there, R alone in the other */
        p->color_doubles = doubled[0] > doubled[1] ? doubled[0] : doubled[1];
        for (unsigned i = 0; i < p->color_doubles; i++) {
            const uint8_t zero[4] = {0, 0, 0, 0},
                          twice[4] = {1, i < doubled[0] ? 1u : 0u, 1, i < doubled[1] ? 1u : 0u};
            p->color_double[i] = sgx535_fs_sop2(none, none, zero, twice, 0, 0);
        }
        return true;
    }
    if (copy)
        p->color_word = (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                                        .src = {none, src[0].at, none}};
    else
        p->color_word = sgx535_fs_sop2(src[0].at, src[1].at, sel[0], comp[0], 0, 0);
    p->color_form = src[0].f32 ? SGX535_FS_COLOR_PACKED_WORD : SGX535_FS_COLOR_WORD;
    for (unsigned k = 0; src[0].f32 && k < 4; k++)
        p->color[k] = reg(SGX535_USE_PA, (uint32_t)src[0].at.number + k);
    return true;
}

/* ---- COLOR0 as an F16x2 colour matrix (docs/internals/compiler/fragment.md#f16x2-colour-matrix) ---- */

/* a CB0 dword (uniform) or F32 bits */
struct f16_term {
    uint32_t value;
    bool uniform;
};
/* a TEX and its GL component, or under a key the byte of the read's PA word */
struct f16_channel {
    uint16_t tex;
    uint8_t at;
};
struct f16_matrix {
    struct f16_term term[4][4]; /* as sgx535_fs_color_matrix's */
    struct f16_channel channel[3];
    unsigned channels;
};
struct f16_parse {
    const struct sgx535_fs_instruction *ir;
    uint32_t count;
    const struct sgx535_fs_key *key; /* NULL: channels by GL component, samplers unchecked */
    struct f16_matrix *m;
    unsigned row;
};
static bool f16_zero(struct f16_term t)
{
    return !t.uniform && !(t.value & ~F32_MINUS_ZERO);
}
static bool f16_scalar(const struct f16_parse *p, uint16_t v, struct f16_term *out)
{
    if (v >= p->count)
        return false;
    const struct sgx535_fs_instruction *in = &p->ir[v];
    if (in->op == SGX535_FS_UNIFORM && !in->comp && in->index < SGX535_FS_F16_ONE)
        *out = (struct f16_term){in->index, true};
    else if (in->op == SGX535_FS_CONST && (in->imm & F32_INF) != F32_INF)
        *out = (struct f16_term){in->imm, false};
    else
        return false;
    return true;
}
/* V as a channel of an implicit 2D read; under a key, of an unsigned 8-bit read without depth
 * compare or decode, its swizzle applied. */
static bool f16_channel(const struct f16_parse *p, uint16_t v, struct f16_channel *out)
{
    static const uint8_t bgra[4] = {2, 1, 0, 3}; /* U8X4's byte of R, G, B, A */
    if (v >= p->count || p->ir[v].op != SGX535_FS_TEXC)
        return false;
    const uint16_t tex = p->ir[v].src[0];
    if (tex >= p->count || p->ir[tex].op != SGX535_FS_TEX || p->ir[tex].dim != 2 ||
        p->ir[tex].comp != SGX535_FS_TEX_IMPLICIT)
        return false;
    *out = (struct f16_channel){tex, p->ir[v].comp};
    if (!p->key)
        return true;
    const struct sgx535_fs_sampler *s = &p->key->sampler[p->ir[tex].index];
    const unsigned swizzle = s->swizzle[p->ir[v].comp & 3u];
    const unsigned ch = swizzle ? swizzle - SGX535_FS_SWIZZLE_R : p->ir[v].comp;
    if (s->compare || s->decode || swizzle >= SGX535_FS_SWIZZLE_ZERO ||
        !(s->result == SGX535_FS_RESULT_U8X4 || (s->result == SGX535_FS_RESULT_U8 && ch == 0) ||
          (s->result == SGX535_FS_RESULT_U88 && ch <= 1)) ||
        ch > 3)
        return false;
    out->at = (uint8_t)(s->result == SGX535_FS_RESULT_U8X4 ? bgra[ch] : ch);
    return true;
}
/* At most one term a channel a row. */
static bool f16_product(const struct f16_parse *p, uint16_t a, uint16_t b)
{
    struct f16_matrix *m = p->m;
    struct f16_term t;
    struct f16_channel c;
    unsigned k = 0;
    if (!(f16_scalar(p, a, &t) && f16_channel(p, b, &c)) &&
        !(f16_scalar(p, b, &t) && f16_channel(p, a, &c)))
        return false;
    if (f16_zero(t))
        return true;
    while (k < m->channels && (m->channel[k].tex != c.tex || m->channel[k].at != c.at))
        k++;
    if (k == 3u || !f16_zero(m->term[p->row][k]))
        return false;
    if (k == m->channels)
        m->channel[m->channels++] = c;
    m->term[p->row][k] = t;
    return true;
}
/* V as a sum of products and at most one term, through MOV, ADD, MUL and MAD without modifiers. */
static bool f16_affine(const struct f16_parse *p, uint16_t v, unsigned depth)
{
    struct f16_term t;
    if (v >= p->count || depth > 8u)
        return false;
    const struct sgx535_fs_instruction *in = &p->ir[v];
    if (in->op == SGX535_FS_MOV)
        return !in->mod[0] && f16_affine(p, in->src[0], depth + 1u);
    if (in->op == SGX535_FS_MUL || in->op == SGX535_FS_MAD)
        return !in->mod[0] && !in->mod[1] && f16_product(p, in->src[0], in->src[1]) &&
               (in->op == SGX535_FS_MUL || (!in->mod[2] && f16_affine(p, in->src[2], depth + 1u)));
    if (in->op == SGX535_FS_ADD)
        return !in->mod[0] && !in->mod[1] && f16_affine(p, in->src[0], depth + 1u) &&
               f16_affine(p, in->src[1], depth + 1u);
    if (!f16_scalar(p, v, &t))
        return false;
    if (f16_zero(t))
        return true;
    if (!f16_zero(p->m->term[p->row][3]))
        return false;
    p->m->term[p->row][3] = t;
    return true;
}
static bool f16_matrix(const struct sgx535_fs_instruction *ir, uint32_t count,
                       const struct sgx535_fs_key *key, struct f16_matrix *m)
{
    static const uint32_t allowed =
        1u << SGX535_FS_CONST | 1u << SGX535_FS_INPUT | 1u << SGX535_FS_UNIFORM |
        1u << SGX535_FS_MOV | 1u << SGX535_FS_ADD | 1u << SGX535_FS_MUL | 1u << SGX535_FS_MAD |
        1u << SGX535_FS_MIN | 1u << SGX535_FS_MAX | 1u << SGX535_FS_TEX | 1u << SGX535_FS_TEXC |
        1u << SGX535_FS_OUTPUT;
    uint16_t output[4] = {NO_VALUE, NO_VALUE, NO_VALUE, NO_VALUE};
    struct f16_parse p = {ir, count, key, m, 0};
    memset(m, 0, sizeof(*m));
    for (uint32_t i = 0; i < count; i++) {
        if (ir[i].op >= 32u || !(allowed >> ir[i].op & 1u))
            return false;
        if (ir[i].op == SGX535_FS_OUTPUT) {
            if (ir[i].index > SGX535_FS_COLOR_A || ir[i].mod[0])
                return false;
            output[ir[i].index] = ir[i].src[0];
        }
    }
    for (unsigned c = 0; c < 4; c++)
        if (output[c] == NO_VALUE)
            return false;
    for (p.row = 0; p.row < 3; p.row++)
        if (!f16_affine(&p, unsaturated(ir, output[p.row]), 0))
            return false;
    return m->channels >= 2u && f16_scalar(&p, unsaturated(ir, output[3]), &m->term[3][3]);
}
bool sgx535_fs_color_matrix(const struct sgx535_fs_instruction *ir, uint32_t count,
                            struct sgx535_fs_color_matrix *out)
{
    struct f16_matrix m;
    if (!ir || !out || count > SGX535_FS_MAX_INSTRUCTIONS || !f16_matrix(ir, count, NULL, &m))
        return false;
    memset(out, 0, sizeof(*out));
    for (unsigned r = 0; r < 4; r++)
        for (unsigned k = 0; k < 4; k++) {
            out->term[r][k] = m.term[r][k].value;
            out->uniform |= (uint16_t)(m.term[r][k].uniform ? 1u << (4u * r + k) : 0u);
        }
    return true;
}
/* Half a binary16 ulp at magnitude M: the largest rounding error of a result up to M. */
static double f16_half_ulp(double m)
{
    double h = 0x1p-25; /* subnormals */
    for (double binade = 0x1p-14; binade <= m; binade *= 2.0)
        h = binade * 0x1p-11;
    return h;
}
bool sgx535_fs_color_matrix_f16(const struct sgx535_fs_color_matrix *m, const void *cb0,
                                uint32_t dwords)
{
    double v[4][4];
    if (!m)
        return false;
    for (unsigned r = 0; r < 4; r++)
        for (unsigned k = 0; k < 4; k++) {
            uint32_t bits = m->term[r][k];
            float f;
            if (m->uniform >> (4u * r + k) & 1u) {
                if (!cb0 || bits >= dwords)
                    return false;
                memcpy(&bits, (const uint8_t *)cb0 + 4u * bits, 4);
            }
            if ((bits & F32_INF) == F32_INF)
                return false;
            memcpy(&f, &bits, 4);
            v[r][k] = f;
        }
    if (v[3][3] > 2.0 || v[3][3] < -2.0)
        return false;
    for (unsigned r = 0; r < 3; r++) {
        const double b = v[r][3] < 0.0 ? -v[r][3] : v[r][3];
        double low = v[r][3], high = v[r][3], error = f16_half_ulp(b) + 0x1p-16;
        unsigned terms = 0;
        for (unsigned k = 0; k < 3; k++) {
            const double c = v[r][k] < 0.0 ? -v[r][k] : v[r][k];
            if (c == 0.0)
                continue;
            if (c > 64.0)
                return false;
            const double rounded = c + f16_half_ulp(c);
            /* the coefficient's conversion, the channel's (x in [0, 1]: half an ulp of 0.5 to 1)
             * and the product's rounding */
            error += f16_half_ulp(c) + rounded * 0x1p-12 + f16_half_ulp(rounded * (1.0 + 0x1p-11));
            low += v[r][k] < 0.0 ? v[r][k] : 0.0;
            high += v[r][k] > 0.0 ? v[r][k] : 0.0;
            terms++;
        }
        /* every partial sum lies within [low, high], widened by the errors so far */
        const double reach = (high > -low ? high : -low) + 0x1p-5;
        if (reach > 1024.0)
            return false;
        error += terms * f16_half_ulp(reach);
        if (error * 255.0 >= 2.0)
            return false;
    }
    return true;
}
/* The SA word of the F16 pair (LO, HI), or ZERO. */
static bool f16_pair(struct emitter *e, struct f16_term lo, struct f16_term hi,
                     struct sgx535_use_operand *out)
{
    int sa;
    if (f16_zero(lo) && f16_zero(hi)) {
        *out = ZERO;
        return true;
    }
    if (!lo.uniform && !hi.uniform)
        sa = constant(e, SGX535_FS_CONSTANT_LITERAL,
                      sgx535_fs_f32_to_f16(lo.value) | (uint32_t)sgx535_fs_f32_to_f16(hi.value)
                                                           << 16);
    else {
        uint32_t spec[2];
        const struct f16_term t[2] = {lo, hi};
        for (unsigned h = 0; h < 2; h++)
            spec[h] = t[h].uniform            ? t[h].value
                      : f16_zero(t[h])        ? SGX535_FS_F16_ZERO
                      : t[h].value == F32_ONE ? SGX535_FS_F16_ONE
                                              : UINT32_MAX;
        if (spec[0] == UINT32_MAX || spec[1] == UINT32_MAX)
            return false; /* another literal beside a uniform has no F16X2 constant form */
        sa = constant(e, SGX535_FS_CONSTANT_UNIFORM_F16X2, spec[0] | spec[1] << 16);
    }
    if (sa < 0)
        return false;
    *out = reg(SGX535_USE_SA, (uint32_t)sa);
    return true;
}
/* DST = A x (LO, HI) + ADD's pair, or with ADD NULL + DST. */
static bool f16_fmad(struct emitter *e, int dst, int a, struct f16_term lo, struct f16_term hi,
                     const struct f16_term *add)
{
    struct sgx535_use_operand m, c = TEMP(dst);
    return f16_pair(e, lo, hi, &m) && (!add || f16_pair(e, add[0], add[1], &c)) &&
           emit(e, (struct sgx535_use_instruction){
                       .opcode = SGX535_USE_FMAD16, .dst = TEMP(dst), .src = {TEMP(a), m, c}});
}
/* The alpha's term beside RGB when nothing reads it, one that adds no source: RGB's own, or the
 * weight of a blend, which byte_weighted() leaves there. */
static struct byte_term unread_alpha(struct byte_term rgb)
{
    if (rgb.op == TERM_BLEND)
        rgb = (struct byte_term){.op = TERM_SOURCE, .n = 1, .scale = 1, .f = {rgb.f[2]}};
    for (unsigned n = 0; n < rgb.n; n++)
        rgb.f[n].alpha = false;
    return rgb;
}
/* COLOR0 under key color_matrix_f16 in F16x2 halves, which the epilogue packs. Where two rows each
 * skip a different channel, five FMAD16 compute them two at a time; otherwise each half takes every
 * channel. Every read must be the PDS's. False leaves E as it was. */
static bool color_matrix_f16(struct emitter *e)
{
    struct sgx535_fs_program *p = e->out;
    struct f16_matrix m;
    struct sgx535_use_operand bytes[3];
    const struct f16_term zero = {0, false};
    int in[3] = {0, 0, 0}, out[2] = {0, 0}, skip[2] = {-1, -1}, row[2] = {-1, -1};
    if (!f16_matrix(e->ir, e->count, e->key, &m))
        return false;
    for (unsigned k = 0; k < m.channels; k++) {
        if (!sgx535_fs_direct(e->ir, e->key, e->decoded, &e->ir[m.channel[k].tex]))
            return false;
        bytes[k] = reg(SGX535_USE_PA, e->texture_pa[m.channel[k].tex]);
    }
    /* two rows that each skip a different channel */
    for (int a = 0; m.channels == 3u && a < 3 && row[0] < 0; a++)
        for (int b = a + 1; b < 3 && row[0] < 0; b++)
            for (int i = 0; i < 3 && row[0] < 0; i++)
                for (int j = 0; j < 3 && row[0] < 0; j++)
                    if (i != j && f16_zero(m.term[a][i]) && f16_zero(m.term[b][j]))
                        row[0] = a, row[1] = b, skip[0] = i, skip[1] = j;
    const uint32_t instructions = p->instruction_count, constants = p->constant_count,
                   temps = p->temps;
    bool busy[SGX535_FS_TEMPS], ok = true;
    memcpy(busy, e->busy, sizeof(busy));
    for (unsigned k = 0; ok && k < m.channels; k++)
        ok = (in[k] = temp(e)) >= 0;
    ok = ok && (out[0] = temp(e)) >= 0 && (out[1] = temp(e)) >= 0;
    /* the unpacked pairs: sparse (shared, shared), (skip[1], skip[0]), (skip[0], skip[0]); dense
     * each channel in both halves */
    const int shared = 3 - skip[0] - skip[1];
    const int lo[3] = {shared, skip[1], skip[0]}, hi[3] = {shared, skip[0], skip[0]};
    for (unsigned k = 0; ok && k < m.channels; k++) {
        const unsigned a = row[0] >= 0 ? (unsigned)lo[k] : k, b = row[0] >= 0 ? (unsigned)hi[k] : k;
        ok = emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_UNPCKF16U8,
                                                     .scale = 1,
                                                     .mask = 15,
                                                     .lane1 = m.channel[a].at,
                                                     .lane2 = m.channel[b].at,
                                                     .dst = TEMP(in[k]),
                                                     .src = {none, bytes[a], bytes[b]}});
    }
    if (ok && row[0] >= 0) {
        /* out[0] = (row[0], row[1]); out[1] = (the third row, alpha) */
        const int r0 = row[0], r1 = row[1], r2 = 3 - r0 - r1;
        const struct f16_term add0[2] = {m.term[r0][3], m.term[r1][3]},
                              add1[2] = {m.term[r2][3], m.term[3][3]};
        ok = f16_fmad(e, out[0], in[0], m.term[r0][shared], m.term[r1][shared], add0) &&
             f16_fmad(e, out[0], in[1], m.term[r0][skip[1]], m.term[r1][skip[0]], NULL) &&
             f16_fmad(e, out[1], in[0], m.term[r2][shared], zero, add1) &&
             f16_fmad(e, out[1], in[1], m.term[r2][skip[1]], zero, NULL) &&
             f16_fmad(e, out[1], in[2], m.term[r2][skip[0]], zero, NULL);
        p->color[r0] = p->color[r1] = TEMP(out[0]);
        p->color[r2] = p->color[3] = TEMP(out[1]);
        p->color_lane[r0] = p->color_lane[r2] = 0, p->color_lane[r1] = p->color_lane[3] = 2;
    } else if (ok) {
        /* out[0] = (G, R); out[1] = (B, A) */
        static const unsigned low[2] = {1, 2}, high[2] = {0, 3};
        for (unsigned g = 0; ok && g < 2; g++) {
            const struct f16_term add[2] = {m.term[low[g]][3], m.term[high[g]][3]};
            for (unsigned k = 0; ok && k < m.channels; k++)
                ok = f16_fmad(e, out[g], in[k], m.term[low[g]][k], m.term[high[g]][k],
                              k ? NULL : add);
            p->color[low[g]] = p->color[high[g]] = TEMP(out[g]);
            p->color_lane[low[g]] = 0, p->color_lane[high[g]] = 2;
        }
    }
    if (ok) {
        p->color_form = SGX535_FS_COLOR_F16;
        return true;
    }
    p->instruction_count = instructions, p->constant_count = constants, p->temps = temps;
    memcpy(e->busy, busy, sizeof(busy));
    return false;
}

static bool color_word(struct emitter *e, const struct fog_shape *fog)
{
    struct sgx535_fs_program *p = e->out;
    struct byte_term term[4];
    uint16_t output[4] = {NO_VALUE, NO_VALUE, NO_VALUE, NO_VALUE};
    for (uint32_t i = 0; i < e->count; i++) {
        const struct sgx535_fs_instruction *in = &e->ir[i];
        switch (in->op) {
        case SGX535_FS_OUTPUT:
            if (in->index > SGX535_FS_COLOR_A || in->mod[0])
                return false;
            output[in->index] = fog ? fog->colour[in->index] : in->src[0];
            break;
        case SGX535_FS_KILL:
            if (fog)
                return false;
            break;
        case SGX535_FS_FETCH: /* color_bytes() makes these where a discard or a read needs them */
        case SGX535_FS_FETCHC:
        case SGX535_FS_TEXSIZE:
            break;
        case SGX535_FS_DDX: /* dead_varying_primary() would take the colour's PAs */
        case SGX535_FS_DDY:
            return false;
        default:
            if (in->op > SGX535_FS_TEXC)
                return false;
        }
    }
    for (unsigned k = 0; k < 3; k++)
        if (output[k] == NO_VALUE || !channel_term(e, output[k], fog && fog->fused[k], k, &term[k]))
            return false;
    /* Fog blends the colour GL has. A scaled product or a sum can pass 1 and its SOP2 cuts it at 1
     * before the blend, which is GL's value only where the IR clamps it there; a colour sum, an ARB
     * program and GLSL need not. Alpha is not fogged: its cut is the target's. */
    for (unsigned k = 0; fog && k < 3; k++)
        if ((term[k].scale > 1 || term[k].op == TERM_ADD || term[k].op == TERM_ADDX ||
             (term[k].op == TERM_BLEND && term[k].weight[1] != WEIGHT_ZERO &&
              term[k].weight[0] + term[k].weight[1] != WEIGHT_X + WEIGHT_REST)) &&
            !clamped_to_one(e->ir, fog->colour[k]))
            return false;
    /* R, G and B share the colour selectors */
    for (unsigned k = 1; k < 3; k++) {
        if (term[k].op != term[0].op || term[k].n != term[0].n || term[k].scale != term[0].scale ||
            term[k].weight[0] != term[0].weight[0] || term[k].weight[1] != term[0].weight[1])
            return false;
        for (unsigned n = 0; n < term[0].n; n++)
            if (!same_source(&term[k].f[n], &term[0].f[n]))
                return false;
    }
    /* With COLOR0's alpha unread R's term takes its place, which needs no source of its own; a lone
     * source outside fog is one instruction with any alpha. Without the key the draw learns that
     * this fits, or that it may save the alpha's SOP2. */
    term[3] = unread_alpha(term[0]);
    if (e->key->alpha_dead && (fog || term[0].n > 1) &&
        color_bytes(e, term, true, true, fog != NULL))
        return true;
    if (output[3] != NO_VALUE && channel_term(e, output[3], false, 3, &term[3]) &&
        color_bytes(e, term, true, false, fog != NULL)) {
        p->alpha_values |= fog || p->color_form == SGX535_FS_COLOR_CHAINED_WORD;
        return true;
    }
    term[3] = unread_alpha(term[0]);
    if (!color_bytes(e, term, e->key->alpha_dead, true, fog != NULL))
        return false;
    p->alpha_dead_bytes = !e->key->alpha_dead;
    return e->key->alpha_dead;
}

/* GL's fog after the colour word: f's F32 statements, then the fog colour and f packed into a
 * temporary for the epilogue's SOP2, which reads f from the alpha byte. The pack clamps f. */
static bool fog_body(struct emitter *e, const struct fog_shape *fog)
{
    const struct sgx535_fs_instruction *g = &e->ir[fog->g];
    const struct sgx535_fs_instruction *m =
        g->op == SGX535_FS_ADD && !g->mod[0] && !g->mod[1] ? &e->ir[g->src[0]] : NULL;
    uint16_t addend = m ? g->src[1] : NO_VALUE;
    if (m && (m->op != SGX535_FS_MUL || m->mod[0] || m->mod[1])) {
        m = &e->ir[g->src[1]], addend = g->src[0];
        if (m->op != SGX535_FS_MUL || m->mod[0] || m->mod[1])
            m = NULL;
    }
    /* fused only when the sum is the product's one reader and the program makes both */
    unsigned readers = 0;
    for (uint32_t i = 0; m && i < e->count; i++)
        for (unsigned j = 0; j < sgx535_fs_sources(&e->ir[i]); j++)
            readers += e->ir[i].src[j] == (uint16_t)(m - e->ir);
    if (readers != 1 || e->computed[m - e->ir])
        m = NULL;
    bool need[SGX535_FS_MAX_INSTRUCTIONS] = {false}; /* the statements f needs */
    need[fog->g] = true;
    close_need(e, need);
    if (m)
        need[fog->g] = false, need[m - e->ir] = false;
    for (unsigned k = 0; k < 3; k++)
        need[fog->fog[k]] = true;
    /* f's clamp and the fog colour's share may be the draw's work: then the pack below is the
     * program's one reader of both. */
    for (unsigned k = 0; k < 4; k++) {
        uint8_t *const computed = &e->computed[k < 3 ? fog->fog[k] : fog->g];
        if (*computed == COMPUTED_INSIDE)
            *computed = COMPUTED_READ;
    }
    for (uint32_t i = 0; i < e->count; i++)
        if (need[i] && statement(e, i) != SGX535_FS_OK)
            return false;
    struct sgx535_use_operand f = e->value[fog->g];
    int scratch = -1, t;
    if (m) {
        struct sgx535_use_operand a = operand(e, m->src[0], 0), b = operand(e, m->src[1], 0),
                                  c = operand(e, addend, 0), x;
        if (!r_or_pa(&a))
            x = a, a = b, b = x;
        if ((t = temp(e)) < 0 || !to_r_or_pa(e, &a, &scratch) ||
            !emit(e, (struct sgx535_use_instruction){
                         .opcode = SGX535_USE_FMAD, .dst = TEMP(t), .src = {a, b, c}}))
            return false;
        f = TEMP(t);
    }
    if (!plain(e, &f, &scratch) || (t = temp(e)) < 0)
        return false;
    const struct sgx535_use_operand c[4] = {e->value[fog->fog[0]], e->value[fog->fog[1]],
                                            e->value[fog->fog[2]], f};
    if (!pack_bytes(e, c, TEMP(t)))
        return false;
    e->out->fog = 1;
    e->out->fog_swapped = fog->swapped;
    e->out->fog_src = TEMP(t);
    return true;
}

/* The uniform dword whose channel K is X's (directly or under a clamp), -2 for a uniform below
 * dword K (no vec4's channel K), else -1. */
static int32_t uniform_channel(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t x,
                               unsigned k)
{
    if (x >= count)
        return -1;
    x = unsaturated(ir, x);
    if (ir[x].op != SGX535_FS_UNIFORM || ir[x].comp)
        return -1;
    return ir[x].index >= k ? (int32_t)(ir[x].index - k) : -2;
}
/* Appends X's leaves as byte_term() may read them to LEAF at N: a product's factors, or X
 * itself. */
static void color_leaves(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t x,
                         uint16_t leaf[6], unsigned *n)
{
    const uint16_t y = x < count ? unsaturated(ir, x) : x;
    unsigned m = 0, scale = 1;
    if (x >= count || ir[y].op != SGX535_FS_MUL)
        leaf[(*n)++] = x;
    else if (!ir[y].mod[0] && !ir[y].mod[1] &&
             product_leaves(ir, count, y, 0, leaf + *n, &m, &scale))
        *n += m;
    else
        leaf[(*n)++] = ir[y].src[0], leaf[(*n)++] = ir[y].src[1];
}
/* Channel k reads dword FIRST + k, or FIRST alone (SCALAR). *BYTES: every other leaf is a texel, a
 * varying or a constant that is a channel by itself. False does not say that bytes cannot. */
static int32_t color_uniform(const struct sgx535_fs_instruction *ir, uint32_t count, bool scalar,
                             uint8_t *channels, bool *bytes)
{
    int32_t first = -1;
    struct fog_shape fog;
    const bool fogged = fog_shape(ir, count, &fog); /* the colour before the fog */
    *channels = 0, *bytes = true;
    for (uint32_t i = 0; ir && i < count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        if (in->op != SGX535_FS_OUTPUT || in->index > SGX535_FS_COLOR_A || in->src[0] >= count)
            continue;
        const uint16_t value = fogged ? fog.colour[in->index] : in->src[0];
        const struct sgx535_fs_instruction *t = &ir[unsaturated(ir, value)];
        const bool fused = fogged && in->index < 3 && fog.fused[in->index];
        uint16_t leaf[6], sum[2];
        unsigned n = 0;
        /* a sum's two terms, else the value */
        if (!fused && sum_terms(ir, count, t, sum)) {
            color_leaves(ir, count, sum[0], leaf, &n);
            color_leaves(ir, count, sum[1], leaf, &n);
        } else if (t->op == SGX535_FS_MAD) { /* a fused sum: its product's factors, then src2 */
            unsigned scale = 1;
            if (t->src[0] >= count || t->src[1] >= count ||
                !product_leaves(ir, count, t->src[0], 0, leaf, &n, &scale) ||
                !product_leaves(ir, count, t->src[1], 0, leaf, &n, &scale))
                n = 0, leaf[n++] = t->src[0], leaf[n++] = t->src[1];
            if (!fused) /* else the fog's */
                leaf[n++] = t->src[2];
        } else /* as product_term(): two clamps off the value, two off the product */
            color_leaves(ir, count, unsaturated(ir, value), leaf, &n);
        for (unsigned j = 0; j < n; j++) {
            const int32_t at = uniform_channel(ir, count, leaf[j], scalar ? 0u : in->index);
            if (at == -2 || (at >= 0 && first >= 0 && at != first)) {
                *channels = 0;
                return -1;
            }
            if (at >= 0)
                first = at, *channels |= (uint8_t)(1u << in->index);
            const uint16_t x = leaf[j] < count ? unsaturated(ir, leaf[j]) : leaf[j];
            *bytes &= at >= 0 ||
                      (x < count && (ir[x].op == SGX535_FS_TEXC || ir[x].op == SGX535_FS_INPUT ||
                                     (n == 1 && ir[x].op == SGX535_FS_CONST)));
        }
    }
    if (first < 0)
        *channels = 0;
    return first;
}
uint16_t sgx535_fs_color_varyings(const struct sgx535_fs_instruction *ir, uint32_t count)
{
    uint8_t reach[SGX535_FS_MAX_INSTRUCTIONS] = {0}; /* COLOR0's channels that read a value */
    uint16_t bytes = 0, other = 0;
    for (uint32_t i = count; i--;) {
        const struct sgx535_fs_instruction *in = &ir[i];
        if (in->op == SGX535_FS_OUTPUT && in->index <= SGX535_FS_COLOR_A)
            reach[in->src[0]] |= (uint8_t)(1u << in->index);
        else if (in->op == SGX535_FS_INPUT && reach[i])
            *(in->comp == 3 || reach[i] == 1u << in->comp ? &bytes : &other) |=
                (uint16_t)(1u << in->index);
        else if (in->op == SGX535_FS_MUL || in->op == SGX535_FS_ADD || in->op == SGX535_FS_MAD ||
                 in->op == SGX535_FS_MIN || in->op == SGX535_FS_MAX)
            for (unsigned j = 0; j < sgx535_fs_sources(in); j++)
                reach[in->src[j]] |= reach[i];
    }
    return bytes & (uint16_t)~other;
}
int32_t sgx535_fs_color_uniform(const struct sgx535_fs_instruction *ir, uint32_t count,
                                uint8_t *channels, bool *bytes)
{
    bool alone;
    int32_t first = color_uniform(ir, count, false, channels, &alone);
    if (first < 0 && (first = color_uniform(ir, count, true, channels, &alone)) >= 0)
        *channels |= SGX535_FS_UNIFORM_SCALAR;
    if (bytes)
        *bytes = alone;
    return first;
}

/* Products with uniforms that hold +0.0 or 1.0 (keys zero_uniforms and one_uniforms). A finite
 * factor times +0.0 becomes +0.0, a sum loses its +0.0 and a factor of 1.0 its product. That is
 * exact up to a zero's sign and a NaN's payload, so it is done only where every use passes such a
 * difference on into COLOR0's channels alone, whose pack to bytes takes both zeros and every NaN to
 * 0 (docs/internals/compiler/fragment.md#products-with-uniforms-of-0-and-1). */

/* Whether every use of V reaches only COLOR0, through ops that carry a zero's sign or a NaN's
 * payload on as such; false after *VISITS uses. */
static bool zero_sign_free(const struct sgx535_fs_instruction *ir, uint32_t count, uint32_t v,
                           unsigned *visits)
{
    for (uint32_t j = v + 1u; j < count; j++) {
        const struct sgx535_fs_instruction *in = &ir[j];
        for (unsigned s = 0, n = sgx535_fs_sources(in); s < n; s++) {
            if (in->src[s] != v)
                continue;
            if (!*visits)
                return false;
            --*visits;
            switch (in->op) {
            case SGX535_FS_SEL:
                if (!s) /* a condition */
                    return false;
                if (!zero_sign_free(ir, count, j, visits))
                    return false;
                break;
            case SGX535_FS_MOV:
            case SGX535_FS_ADD:
            case SGX535_FS_MUL:
            case SGX535_FS_MAD:
            case SGX535_FS_MIN:
            case SGX535_FS_MAX:
                if (!zero_sign_free(ir, count, j, visits))
                    return false;
                break;
            case SGX535_FS_OUTPUT:
                if (in->index > SGX535_FS_COLOR_A)
                    return false;
                break;
            default:
                return false;
            }
        }
    }
    return true;
}
/* E with |V| <= 2^E, or -1: no bound. It counts a texel channel as at most 1 and a float uniform as
 * at most 2^SGX535_FS_BOUND_LOG2, and names both in OUT for the draw to check
 * (sgx535_fs_product_bits, sgx535_fs_sampler_finite). *TEXEL: V reads a texel. */
static int bound(const struct sgx535_fs_instruction *ir, uint32_t count, uint32_t v,
                 unsigned *visits, struct sgx535_fs_products *out, bool *texel)
{
    if (v >= count || !*visits)
        return -1;
    --*visits;
    const struct sgx535_fs_instruction *in = &ir[v];
    int e[3] = {0}, most = 0;
    switch (in->op) {
    case SGX535_FS_CONST:
        most = (int)(in->imm >> 23 & 0xffu) - 126;
        break;
    case SGX535_FS_UNIFORM:
        if (in->comp)
            return 32;
        for (unsigned k = 0; k < out->bounded_count; k++)
            if (out->bounded[k] == in->index)
                return SGX535_FS_BOUND_LOG2;
        if (out->bounded_count == SGX535_FS_PRODUCT_UNIFORMS)
            return -1;
        out->bounded[out->bounded_count++] = in->index;
        return SGX535_FS_BOUND_LOG2;
    case SGX535_FS_TEXC:
        if (in->src[0] >= count || ir[in->src[0]].op != SGX535_FS_TEX ||
            ir[in->src[0]].index >= SGX535_FS_MAX_SAMPLERS)
            return -1;
        out->units |= (uint16_t)(1u << ir[in->src[0]].index);
        *texel = true;
        return 0;
    case SGX535_FS_MOV:
    case SGX535_FS_ADD:
    case SGX535_FS_MUL:
    case SGX535_FS_MAD:
    case SGX535_FS_MIN:
    case SGX535_FS_MAX:
        for (unsigned s = 0; s < sgx535_fs_sources(in); s++)
            if ((e[s] = bound(ir, count, in->src[s], visits, out, texel)) < 0)
                return -1;
        most = in->op == SGX535_FS_MUL || in->op == SGX535_FS_MAD ? e[0] + e[1]
               : e[0] > e[1]                                      ? e[0]
                                                                  : e[1];
        if (in->op == SGX535_FS_MAD && e[2] > most)
            most = e[2];
        most += in->op == SGX535_FS_ADD || in->op == SGX535_FS_MAD;
        break;
    default:
        return -1;
    }
    return most > 120 ? -1 : most < 0 ? 0 : most;
}
static bool float_uniform(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t v)
{
    return v < count && ir[v].op == SGX535_FS_UNIFORM && !ir[v].comp;
}
/* The place of DWORD in OUT's list, which takes it in. */
static unsigned list_product(struct sgx535_fs_products *out, uint16_t dword)
{
    unsigned k = 0;
    while (k < out->count && out->dword[k] != dword)
        k++;
    if (k == out->count && k < SGX535_FS_PRODUCT_UNIFORMS)
        out->dword[out->count++] = dword;
    return k;
}
/* OUT for IR, and in PRODUCT the MULs and MADs of such a uniform and the ADDs behind them. A dword
 * that is a factor of more than one product, none of them a term of a sum, is left out: that is an
 * opacity or a brightness, which passes 0 and 1 while it changes and would ask for a program each
 * time. */
static void find_products(const struct sgx535_fs_instruction *ir, uint32_t count,
                          struct sgx535_fs_products *out, bool *product)
{
    uint16_t factors[SGX535_FS_PRODUCT_UNIFORMS + 1u] = {0};
    bool summed[SGX535_FS_PRODUCT_UNIFORMS + 1u] = {false};
    bool saves[SGX535_FS_PRODUCT_UNIFORMS + 1u] = {false};
    bool fused[SGX535_FS_MAX_INSTRUCTIONS] = {false};    /* a sum's product, one FMAD with it */
    uint8_t kept = 0, place[SGX535_FS_MAX_INSTRUCTIONS]; /* of the factor's dword, in OUT */
    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0; i < count; i++) {
        product[i] = false;
        if (ir[i].op == SGX535_FS_IF || ir[i].op == SGX535_FS_LOOP) {
            memset(product, 0, count);
            out->count = 0;
            return;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        const struct sgx535_fs_products before = *out;
        uint16_t factor = NO_VALUE, addend = NO_VALUE;
        unsigned visits = 64;
        for (unsigned s = 0; s < 2 && !product[i]; s++) {
            const uint16_t other = in->src[s ^ 1u];
            bool texel = false;
            if (in->op == SGX535_FS_ADD) {
                product[i] = other < i && product[other];
                addend = in->src[s];
            } else if ((in->op == SGX535_FS_MUL || in->op == SGX535_FS_MAD) &&
                       float_uniform(ir, i, in->src[s])) {
                product[i] = bound(ir, i, other, &visits, out, &texel) >= 0 &&
                             (texel || ir[other].op == SGX535_FS_CONST);
                factor = in->src[s], addend = in->op == SGX535_FS_MAD ? in->src[2] : NO_VALUE;
            }
        }
        visits = 64;
        if (!product[i] || !zero_sign_free(ir, count, i, &visits)) {
            product[i] = false;
            *out = before;
            continue;
        }
        if (factor != NO_VALUE) {
            place[i] = (uint8_t)list_product(out, ir[factor].index);
            factors[place[i]]++;
            summed[place[i]] |= in->op == SGX535_FS_MAD;
        }
        for (unsigned s = in->op == SGX535_FS_ADD ? 0 : 2; s < sgx535_fs_sources(in); s++)
            if (in->src[s] < i && product[in->src[s]] && ir[in->src[s]].op == SGX535_FS_MUL) {
                const uint16_t other = in->src[s ^ 1u];
                summed[place[in->src[s]]] = true;
                fused[in->src[s]] =
                    in->op == SGX535_FS_ADD && other < i && ir[other].op != SGX535_FS_MUL;
            }
        if (float_uniform(ir, i, addend))
            list_product(out, ir[addend].index);
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        const bool multiplies = in->op == SGX535_FS_MUL || in->op == SGX535_FS_MAD;
        for (unsigned s = 0; multiplies && s < 2; s++)
            out->lit |= in->src[s] < i && product[in->src[s]] && ir[in->src[s]].op != SGX535_FS_MUL;
        if (!product[i] || !multiplies)
            continue;
        if (in->op == SGX535_FS_MUL) {
            saves[place[i]] |= !fused[i];
            continue;
        }
        /* two products that both go leave a sum, which bytes may take */
        const struct sgx535_fs_instruction *sum = &ir[in->src[2]];
        saves[place[i]] |= sum->op == SGX535_FS_MUL &&
                           (product[in->src[2]] || product[sum->src[0]] || product[sum->src[1]]);
    }
    for (unsigned k = 0; k < out->count; k++)
        if (factors[k] < 2u || summed[k]) {
            out->terms |= (uint32_t)!factors[k] << kept;
            out->idle_ones |= (uint32_t)!saves[k] << kept;
            out->dword[kept++] = out->dword[k];
        }
    out->count = kept;
}
void sgx535_fs_products(const struct sgx535_fs_instruction *ir, uint32_t count,
                        struct sgx535_fs_products *out)
{
    bool product[SGX535_FS_MAX_INSTRUCTIONS];
    find_products(ir, count, out, product);
}
void sgx535_fs_product_bits(const struct sgx535_fs_products *p, const void *cb0, uint32_t dwords,
                            uint32_t *zero, uint32_t *one)
{
    uint32_t u;
    *zero = *one = 0;
    for (unsigned k = 0; k < p->count; k++) {
        if (!cb0 || p->dword[k] >= dwords)
            continue;
        memcpy(&u, (const uint8_t *)cb0 + 4u * p->dword[k], 4);
        *zero |= (uint32_t)(u == 0) << k;
        *one |= (uint32_t)(u == F32_ONE) << k;
    }
    for (unsigned k = 0; (*zero | *one) && k < p->bounded_count; k++) {
        if (p->bounded[k] < dwords)
            memcpy(&u, (const uint8_t *)cb0 + 4u * p->bounded[k], 4);
        if (p->bounded[k] >= dwords || (u & ~F32_MINUS_ZERO) > (127u + SGX535_FS_BOUND_LOG2) << 23)
            *zero = *one = 0;
    }
}
bool sgx535_fs_sampler_finite(const struct sgx535_fs_sampler *s)
{
    return (s->result == SGX535_FS_RESULT_U8X4 || s->result == SGX535_FS_RESULT_U8 ||
            s->result == SGX535_FS_RESULT_U88 || s->result == SGX535_FS_RESULT_U16 ||
            s->result == SGX535_FS_RESULT_U16X4) &&
           !bordered(s);
}
/* The uses are judged on the program as written: a value that differs only in a zero's sign or a
 * NaN's payload is passed on alike. analyse() drops the dead values. */
void sgx535_fs_fold_products(const struct sgx535_fs_instruction *ir, uint32_t count, uint32_t zero,
                             uint32_t one, struct sgx535_fs_instruction *out)
{
    struct sgx535_fs_products p;
    bool product[SGX535_FS_MAX_INSTRUCTIONS];
    uint16_t alias[SGX535_FS_MAX_INSTRUCTIONS];
    find_products(ir, count, &p, product);
    memcpy(out, ir, count * sizeof(*out));
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_fs_instruction *in = &out[i];
        int keep = -1; /* the source I comes down to */
        alias[i] = (uint16_t)i;
        for (unsigned s = 0, m = sgx535_fs_sources(in); s < m; s++)
            if (in->src[s] < i)
                in->src[s] = alias[in->src[s]];
        for (unsigned k = 0; k < p.count && float_uniform(ir, count, (uint16_t)i); k++)
            if (p.dword[k] == ir[i].index && ((zero | one) >> k & 1u))
                *in = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST,
                                                     .imm = one >> k & 1u ? F32_ONE : 0u};
        if (!product[i])
            continue;
        const unsigned terms = sgx535_fs_sources(in);
        if (in->op != SGX535_FS_ADD) {
            bool zeroed = false;
            for (unsigned s = 0; s < 2; s++)
                if (float_uniform(ir, count, ir[i].src[s]) &&
                    out[in->src[s]].op == SGX535_FS_CONST) {
                    zeroed |= !out[in->src[s]].imm;
                    if (out[in->src[s]].imm && !in->mod[s])
                        keep = (int)(s ^ 1u);
                }
            if (zeroed && in->op == SGX535_FS_MUL) {
                *in = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST};
                continue;
            }
            if (zeroed)
                keep = 2;
            else if (in->op == SGX535_FS_MAD &&
                     (out[in->src[2]].op != SGX535_FS_CONST || out[in->src[2]].imm))
                keep = -1;
            else
                in->op = SGX535_FS_MUL;
        } else
            for (unsigned s = 0; s < terms; s++)
                if (out[in->src[s]].op == SGX535_FS_CONST && !out[in->src[s]].imm)
                    keep = (int)(s ^ 1u);
        if (keep < 0)
            continue;
        if (!in->mod[keep])
            alias[i] = in->src[keep];
        *in = (struct sgx535_fs_instruction){
            .op = SGX535_FS_MOV, .src = {in->src[keep]}, .mod = {in->mod[keep]}};
    }
}

/* The values of straight-line IR that only COLOR0's alpha reads, marked in DROP. Returns how many
 * of them cost code; 0 for a program with control flow or VARs. A texture read whose lanes only the
 * alpha reads stays without them, dead for analyse(). */
static uint32_t alpha_values(const struct sgx535_fs_instruction *ir, uint32_t count, bool *drop)
{
    /* bit 0: a value something other than the alpha needs; bit 1: one the alpha needs */
    uint8_t need[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t n = 0;
    /* a form naming more sources than an instruction holds is analyse()'s refusal */
    for (uint32_t i = 0; i < count; i++)
        if ((ir[i].op >= SGX535_FS_STORE && ir[i].op <= SGX535_FS_ENDLOOP) ||
            ir[i].op == SGX535_FS_BREAK || ir[i].op == SGX535_FS_CONTINUE ||
            sgx535_fs_sources(&ir[i]) > sizeof(ir[i].src) / sizeof(ir[i].src[0]))
            return 0;
    memset(need, 0, count);
    for (uint32_t i = count; i-- > 0;) {
        const struct sgx535_fs_instruction *in = &ir[i];
        const bool pure = in->op <= SGX535_FS_SEL || in->op == SGX535_FS_TEXC ||
                          in->op == SGX535_FS_TEXSIZE || in->op == SGX535_FS_FETCHC,
                   alpha = in->op == SGX535_FS_OUTPUT && in->index == SGX535_FS_COLOR_A;
        if (!pure)
            need[i] |= alpha ? 2u : 1u;
        for (unsigned s = 0, m = sgx535_fs_sources(in); s < m; s++)
            need[in->src[s]] |= need[i];
        const bool only = pure && need[i] == 2u;
        n += only &&
             ((in->op >= SGX535_FS_MOV && in->op <= SGX535_FS_SEL) || in->op == SGX535_FS_TEXC);
        if (drop)
            drop[i] = only;
    }
    return n;
}
/* Under key alpha_dead an alpha of values nothing else reads becomes 1.0, which leaves them dead
 * for analyse(). */
static void drop_alpha(struct emitter *e)
{
    bool drop[SGX535_FS_MAX_INSTRUCTIONS];
    if (!alpha_values(e->ir, e->count, drop))
        return;
    struct sgx535_fs_instruction *out = writable_ir(e);
    for (uint32_t i = 0; i < e->count; i++)
        if (out[i].op == SGX535_FS_OUTPUT && out[i].index == SGX535_FS_COLOR_A &&
            drop[out[i].src[0]]) {
            out[out[i].src[0]] =
                (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = F32_ONE};
            out[i].mod[0] = 0;
        }
}
/* Under key swap_rb. */
static void swap_outputs(struct emitter *e)
{
    struct sgx535_fs_instruction *out = writable_ir(e);
    for (uint32_t i = 0; i < e->count; i++)
        if (out[i].op == SGX535_FS_OUTPUT &&
            (out[i].index == SGX535_FS_COLOR_R || out[i].index == SGX535_FS_COLOR_B))
            out[i].index = (uint16_t)(SGX535_FS_COLOR_R + SGX535_FS_COLOR_B - out[i].index);
}

/* Whether X is 1.0 wherever OUT's leaves are, the texel channels and float uniforms it reads, which
 * are appended there. False after *VISITS values. */
static bool alpha_one(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t x,
                      unsigned *visits, struct sgx535_fs_alpha_one *out)
{
    if (x >= count || !*visits)
        return false;
    --*visits;
    const struct sgx535_fs_instruction *in = &ir[unsaturated(ir, x)];
    const unsigned first = in->op == SGX535_FS_SEL ? 1u : 0u, sources = sgx535_fs_sources(in);
    switch (in->op) {
    case SGX535_FS_CONST:
        return in->imm == F32_ONE;
    case SGX535_FS_TEXC:
        if (in->src[0] >= count || ir[in->src[0]].op != SGX535_FS_TEX || in->comp >= 4)
            return false;
        for (unsigned k = 0; k < out->texels; k++)
            if (out->unit[k] == ir[in->src[0]].index && out->comp[k] == in->comp)
                return true;
        if (out->texels == SGX535_FS_ALPHA_LEAVES)
            return false;
        out->unit[out->texels] = (uint8_t)ir[in->src[0]].index;
        out->comp[out->texels++] = in->comp;
        return true;
    case SGX535_FS_UNIFORM:
        for (unsigned k = 0; k < out->uniforms; k++)
            if (out->dword[k] == in->index)
                return !in->comp;
        if (in->comp || out->uniforms == SGX535_FS_ALPHA_LEAVES)
            return false;
        out->dword[out->uniforms++] = in->index;
        return true;
    case SGX535_FS_MOV:
    case SGX535_FS_MUL:
    case SGX535_FS_SEL:
        for (unsigned j = first; j < sources; j++)
            if ((in->mod[j] & SGX535_USE_NEG) || !alpha_one(ir, count, in->src[j], visits, out))
                return false;
        return true;
    default:
        return false;
    }
}
bool sgx535_fs_alpha_one(const struct sgx535_fs_instruction *ir, uint32_t count,
                         struct sgx535_fs_alpha_one *out)
{
    uint32_t nest = 0, outputs = 0;
    unsigned visits = 64;
    uint16_t alpha = 0;
    bool outside = false;
    *out = (struct sgx535_fs_alpha_one){0};
    for (uint32_t i = 0; ir && i < count; i++) {
        const uint8_t op = ir[i].op;
        nest += op == SGX535_FS_IF || op == SGX535_FS_LOOP;
        nest -= nest && (op == SGX535_FS_ENDIF || op == SGX535_FS_ENDLOOP);
        if (op == SGX535_FS_OUTPUT && ir[i].index == SGX535_FS_COLOR_A) {
            outputs++, alpha = ir[i].src[0];
            outside = !nest && !(ir[i].mod[0] & SGX535_USE_NEG);
        }
    }
    return outputs == 1 && outside && alpha_one(ir, count, alpha, &visits, out);
}

/* Whether the walks for fold candidates go through OP to its sources: arithmetic, roundings (FRACT),
 * compares and selects. */
static bool fold_walks(uint8_t op)
{
    switch (op) {
    case SGX535_FS_MOV:
    case SGX535_FS_ADD:
    case SGX535_FS_MUL:
    case SGX535_FS_MAD:
    case SGX535_FS_MIN:
    case SGX535_FS_MAX:
    case SGX535_FS_FRACT:
    case SGX535_FS_SLT:
    case SGX535_FS_SGE:
    case SGX535_FS_SEQ:
    case SGX535_FS_SNE:
    case SGX535_FS_SEL:
        return true;
    default:
        return false;
    }
}
/* The uniform dword that IN reads: from an SA word or, of an int or a bool, from the draw's copy. */
static bool fold_leaf(const struct sgx535_fs_instruction *in, struct sgx535_fs_fold *leaf)
{
    const bool copy = in->op == SGX535_FS_FETCHC && in->imm;
    *leaf = (struct sgx535_fs_fold){in->index, copy ? (uint8_t)in->imm : in->comp};
    return copy || in->op == SGX535_FS_UNIFORM;
}
/* Marks in FIXED the values that constants and integer or bool uniforms, with FLOATS any uniforms,
 * alone decide. A source comes before its reader. */
static void fixed_values(const struct sgx535_fs_instruction *ir, uint32_t count, bool floats,
                         bool *fixed)
{
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_fs_fold leaf;
        fixed[i] =
            ir[i].op == SGX535_FS_CONST || (fold_leaf(&ir[i], &leaf) && (floats || leaf.kind));
        if (!fold_walks(ir[i].op))
            continue;
        fixed[i] = true;
        for (unsigned j = 0; j < sgx535_fs_sources(&ir[i]); j++)
            fixed[i] &= ir[i].src[j] < i && fixed[ir[i].src[j]];
    }
}
/* Appends to OUT the uniform dwords ROOT is computed from through what fold_walks takes. SEEN marks
 * the values every root of the program walked. */
static void fold_leaves(const struct sgx535_fs_instruction *ir, uint32_t count, uint16_t root,
                        bool *seen, struct sgx535_fs_fold *out, uint32_t *n)
{
    uint16_t stack[256];
    unsigned top = 0;
    stack[top++] = root;
    while (top && *n < SGX535_FS_FOLDS) {
        const uint16_t v = stack[--top];
        if (v >= count || seen[v])
            continue;
        seen[v] = true;
        const struct sgx535_fs_instruction *in = &ir[v];
        struct sgx535_fs_fold leaf;
        bool known = false;
        if (fold_leaf(in, &leaf)) {
            for (uint32_t k = 0; k < *n; k++)
                known |= out[k].dword == leaf.dword;
            if (!known)
                out[(*n)++] = leaf;
        } else if (fold_walks(in->op)) {
            /* a walk past the stack misses leaves, which only keeps their reads */
            for (unsigned j = sgx535_fs_sources(in);
                 j-- > 0 && top < sizeof(stack) / sizeof(stack[0]);)
                stack[top++] = in->src[j];
        }
    }
}
uint32_t sgx535_fs_fold_candidates(const struct sgx535_fs_instruction *ir, uint32_t count,
                                   struct sgx535_fs_fold out[SGX535_FS_FOLDS])
{
    bool seen[SGX535_FS_MAX_INSTRUCTIONS] = {false}, fixed[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t n = 0;
    bool quad = false;
    if (!ir || count > SGX535_FS_MAX_INSTRUCTIONS)
        return 0;
    for (uint32_t i = 0; i < count; i++)
        quad |= ir[i].op == SGX535_FS_DDX || ir[i].op == SGX535_FS_DDY ||
                (ir[i].op == SGX535_FS_TEX && ir[i].comp != SGX535_FS_TEX_LOD);
    fixed_values(ir, count, true, fixed);
    for (unsigned pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t op = ir[i].op;
            /* the arm that an AND or OR left beside its constant (logic_to_select): a condition as
             * well, and one that the values decide alone. An entry of a table is none. */
            for (unsigned k = 1; pass && op == SGX535_FS_SEL && k < 3u; k++) {
                const uint16_t arm = ir[i].src[k], other = ir[i].src[3u - k];
                struct sgx535_fs_fold leaf;
                if (arm < i && fixed[arm] && other < i && ir[other].op == SGX535_FS_CONST &&
                    (is_compare(&ir[arm]) || (fold_leaf(&ir[arm], &leaf) && leaf.kind == 2)))
                    fold_leaves(ir, count, arm, seen, out, &n);
            }
            if (pass == 0 ? op == SGX535_FS_KILL
                          : op == SGX535_FS_SEL || op == SGX535_FS_IF || op == SGX535_FS_EXP2)
                fold_leaves(ir, count, ir[i].src[0], seen, out, &n);
        }
    /* A fetch whose index the values decide is a literal or an SA word in the variant. Not every
     * one: an index that changes with each draw takes the slots and compiles of the others. */
    fixed_values(ir, count, false, fixed);
    for (uint32_t i = 0; i < count; i++)
        if (ir[i].op == SGX535_FS_FETCH && !ir[i].comp && (quad || ir[i].index) &&
            ir[i].src[0] < i && fixed[ir[i].src[0]])
            fold_leaves(ir, count, ir[i].src[0], seen, out, &n);
    return n;
}

/* Flow of its own in each pixel: the implicit reads that it takes are those of key level0. */
static void read_level0(struct emitter *e)
{
    for (uint32_t i = 0; i < e->count; i++)
        if (e->ir[i].op == SGX535_FS_TEX && e->ir[i].comp == SGX535_FS_TEX_IMPLICIT)
            writable_ir(e)[i].comp = SGX535_FS_TEX_LEVEL0;
}

/* PAIRED: with pair_coordinates(). PREDICATES: every SEL and KILL by predicated moves. BYTES: the
 * colour's byte forms are tried before the F32 body. */
static enum sgx535_fs_status compile_form(const struct sgx535_fs_instruction *ir, uint32_t count,
                                          const struct sgx535_fs_key *key, bool paired,
                                          bool predicates, bool bytes,
                                          struct sgx535_fs_program *out)
{
    const struct sgx535_fs_instruction *const written = ir;
    struct emitter *e;
    enum sgx535_fs_status status;
    /* an empty body is a program: a shader that writes no colour (undefined in GL; zero here) */
    if ((!ir && count) || !key || !out || count > SGX535_FS_MAX_INSTRUCTIONS)
        return SGX535_FS_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    e = calloc(1, sizeof(*e));
    if (!e)
        return SGX535_FS_ERR_LIMIT;
    out->core = key->core;
    e->ir = ir, e->count = count, e->key = key, e->out = out;
    e->predicates = predicates;
    memset(e->var_reg, NO_REG, sizeof(e->var_reg));
    memset(e->sampler_sa, NO_REG, sizeof(e->sampler_sa));
    memset(e->output_reg, NO_REG, sizeof(e->output_reg));
    for (unsigned c = 0; c < 4; c++)
        out->color[c] = ZERO;
    out->depth = ZERO;
    out->kill = NO_REG;
    out->constant_count = 1;
    if (key->swap_rb)
        swap_outputs(e);
    if (key->alpha_dead)
        drop_alpha(e);
    else
        out->alpha_values = alpha_values(e->ir, count, NULL) != 0;
    status = analyse(e);
    ir = e->ir;
    if (status == SGX535_FS_OK)
        status = sgx535_fs_varying_flow(ir, count, key->level0, out);
    if (status == SGX535_FS_OK) {
        if (out->per_instance)
            read_level0(e);
        assign_reads(e);
        ir = e->ir;
        if (paired)
            pair_coordinates(e);
        if (key->compute)
            plan_work(e);
    }
    /* Gradients and implicit-LOD or biased samples need the quad's invalid pixels computed, so
     * nothing up to the last of them is .skipinv then. So does a read at an explicit level that
     * chooses its texture words in USE: the unit reads in the invalid pixels too, and there it
     * would take whatever their temporaries hold for a texture's address. A direct read is the
     * pixel PDS's (DOUTT, no USE gradient) and keeps it: without .skipinv a quad with one valid
     * pixel costs several times the ALU time (measured on GMA 500). */
    e->skipinv = true;
    for (uint32_t i = 0; i < count && status == SGX535_FS_OK; i++) {
        if (ir[i].op == SGX535_FS_DDX || ir[i].op == SGX535_FS_DDY) {
            e->gradients = true;
            e->skipinv = false;
        } else if (ir[i].op == SGX535_FS_TEX &&
                   (ir[i].comp < SGX535_FS_TEX_LOD ||
                    words_in_temporaries(&e->key->sampler[ir[i].index])) &&
                   !sgx535_fs_direct(e->ir, e->key, e->decoded, &ir[i]))
            e->skipinv = false;
    }
    out->uses_derivatives = !e->skipinv;
    /* A task-uniform branch on a fetched dword takes its value in every pixel, so the fetch runs in
     * the invalid ones too. */
    if (fetch_condition(ir, count))
        e->skipinv = false;
    /* Branches cannot skip invalid lanes, so their control values must advance there too. */
    if (out->per_instance)
        e->skipinv = false;
    /* The witness's store and fence serve uniform flow alone
     * (docs/internals/compiler/index.md#truncation-reports). */
    e->witness = e->key->witness && !out->per_instance;
    out->unwitnessed = e->key->witness && !e->witness;
    if (status == SGX535_FS_OK)
        status = iterations(e);
    if (status == SGX535_FS_OK)
        plan_conditions(e);
    /* the link makes another PHASE of it when the program gets a second one */
    if (status == SGX535_FS_OK && target(e)->phases &&
        !emit(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_PHASE,
                                                 .wait = SGX535_USE_WAIT_LAST}))
        status = fail(e, 0, "code size", SGX535_FS_ERR_LIMIT);
    const uint32_t start = out->instruction_count;
    if (status == SGX535_FS_OK && bytes) {
        struct fog_shape fog;
        const bool fogged = e->key->unorm_fog && fog_shape(ir, count, &fog) &&
                            fog.base + 1 == (int32_t)e->key->unorm_fog;
        if (color_word(e, fogged ? &fog : NULL)) {
            status = !fogged || fog_body(e, &fog) ? SGX535_FS_OK
                                                  : fail(e, count, "fog", SGX535_FS_ERR_LIMIT);
            if (out->uses_derivatives && !e->branch_end)
                sgx535_use_skip_tail(out->words, out->instruction_count);
            free(e);
            return status;
        }
        if (e->key->color_matrix_f16 && color_matrix_f16(e)) {
            free(e);
            return SGX535_FS_OK;
        }
        /* A form that ran out holds registers and has code: the F32 body starts anew. */
        if (out->reason || out->instruction_count != start) {
            free(e);
            return compile_form(written, count, key, paired, predicates, false, out);
        }
    }
    if (status == SGX535_FS_OK)
        status = kill_flag(e);
    if (status == SGX535_FS_OK)
        status = loop_rounds(e);
    if (status == SGX535_FS_OK)
        status = local_area(e);
    for (uint32_t i = 0; status == SGX535_FS_OK && i < count; i++) {
        e->temps_short = e->constants_short = false;
        status =
            loop_registers(e, i) ? statement(e, i) : fail(e, i, "temporaries", SGX535_FS_ERR_LIMIT);
        if (status == SGX535_FS_OK && !copy_condition(e, i, (uint16_t)i))
            status = exhausted(e, i);
        retire(e, i);
        if (e->rounds_end && i == e->rounds_end && !e->witness)
            release(e, e->rounds);
        if (status == SGX535_FS_OK && e->cap_test && !hands_on(ir, i + 1u) && !cap_test(e))
            status = fail(e, i, "code size", SGX535_FS_ERR_LIMIT);
    }
    /* A branch takes its condition in the invalid pixels too, and a loop's leads back to a read. */
    if (out->uses_derivatives && !e->branch_end)
        sgx535_use_skip_tail(out->words, out->instruction_count);
    /* A branch to the end lands on the fence: the stores reach memory before the epilogue. A sample
     * in flight is waited for before it. */
    if (status == SGX535_FS_OK && (!wait(e) || (e->witness && e->rounds_end && !witness(e)) ||
                                   (e->pending_store && !fence(e))))
        status = fail(e, count, "code size", SGX535_FS_ERR_LIMIT);
    out->price = (uint32_t)price(e);
    /* the loop cap's cost per round: every cycle passes a loop's count, so between two counts an
     * instance runs each instruction inside loops at most once */
    for (uint32_t k = 1; status == SGX535_FS_OK && k < out->constant_count; k++)
        if (out->constant[k].kind == SGX535_FS_CONSTANT_LOOP_CAP)
            out->constant[k].value = e->loop_instructions | e->loop_reads << 16;
    free(e);
    return status;
}

/* Leaves the marked STOREs and LOADs (comp 1) out of IR, in place: what read such a LOAD reads the
 * value that a round stored or, of a VAR that holds one already, the round's own LOAD. False when
 * there are none. */
static bool drop_kept(struct sgx535_fs_instruction *ir, uint32_t count)
{
    uint16_t held[SGX535_FS_MAX_VARS] = {0}, value[SGX535_FS_MAX_INSTRUCTIONS];
    uint8_t held_mod[SGX535_FS_MAX_VARS] = {0}, mod[SGX535_FS_MAX_INSTRUCTIONS];
    bool any = false;
    for (uint32_t i = 0; i < count && !any; i++)
        any = (ir[i].op == SGX535_FS_STORE || ir[i].op == SGX535_FS_LOAD) && ir[i].comp;
    if (!any || count > SGX535_FS_MAX_INSTRUCTIONS)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_fs_instruction *in = &ir[i];
        for (unsigned k = 0; k < sgx535_fs_sources(in); k++) {
            const uint16_t v = in->src[k];
            if (!(in->mod[k] & SGX535_USE_ABS))
                in->mod[k] ^= mod[v];
            in->src[k] = value[v];
        }
        value[i] = (uint16_t)i, mod[i] = 0;
        if (in->op != SGX535_FS_STORE && in->op != SGX535_FS_LOAD)
            continue;
        if (in->op == SGX535_FS_LOAD && in->comp)
            value[i] = held[in->index], mod[i] = held_mod[in->index];
        else if (in->op == SGX535_FS_LOAD)
            held[in->index] = (uint16_t)i, held_mod[in->index] = 0;
        else if (in->comp)
            held[in->index] = in->src[0], held_mod[in->index] = in->mod[0];
        if (in->comp)
            *in = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST};
    }
    return true;
}

/* Pairs of coordinates can leave temporaries unused between them, and conditional moves keep their
 * conditions and copies in some: a program that then finds too few goes without the pairs, and then
 * without the moves too, which takes the fewest. A read needs its temporaries side by side, and
 * which ones are free there is another thing in each form, so the moves go with the pairs first.
 * Each form goes without the marked STOREs and LOADs before the next one is tried. */
static enum sgx535_fs_status compile_once(const struct sgx535_fs_instruction *ir, uint32_t count,
                                          const struct sgx535_fs_key *key,
                                          struct sgx535_fs_program *out)
{
    enum sgx535_fs_status status = SGX535_FS_ERR_LIMIT;
    struct sgx535_fs_instruction *without = NULL;
    for (unsigned form = 0; form < 4u && status == SGX535_FS_ERR_LIMIT; form++) {
        status = compile_form(ir, count, key, !(form & 1u), form > 1u, true, out);
        if (status == SGX535_FS_ERR_LIMIT && !form &&
            (without = malloc((count + 1u) * sizeof(*without)))) {
            memcpy(without, ir, count * sizeof(*ir));
            if (!drop_kept(without, count))
                free(without), without = NULL;
        }
        if (status == SGX535_FS_ERR_LIMIT && without)
            status = compile_form(without, count, key, !(form & 1u), form > 1u, true, out);
    }
    free(without);
    return status;
}

/* A program that does not fit is compiled again without its optional forms, one at a time. */
static enum sgx535_fs_status compile_fallbacks(const struct sgx535_fs_instruction *ir,
                                               uint32_t count, const struct sgx535_fs_key *key,
                                               struct sgx535_fs_program *out)
{
    enum sgx535_fs_status status = compile_once(ir, count, key, out);
    if (!key || !out)
        return status;
    /* GL's fog in bytes that does not fit: the F32 program, not a refused draw */
    struct sgx535_fs_key unfogged;
    if (status != SGX535_FS_OK && key->unorm_fog) {
        unfogged = *key;
        unfogged.unorm_fog = 0;
        key = &unfogged;
        status = compile_once(ir, count, key, out);
    }
    /* A power-of-two cube chain's USE read that does not fit, or takes too many constants: the unit's
     * read, not a refused draw. It goes before the clamp, as it costs more constants. */
    bool pot = false;
    for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        pot |= key->sampler[u].padded_cube == SGX535_FS_PADDED_POT_CHAIN;
    struct sgx535_fs_key unit_read;
    if (pot && (status == SGX535_FS_ERR_LIMIT ||
                (status == SGX535_FS_OK && out->constant_count > SGX535_FS_OPTIONAL_CONSTANTS))) {
        unit_read = *key;
        for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
            if (unit_read.sampler[u].padded_cube == SGX535_FS_PADDED_POT_CHAIN)
                unit_read.sampler[u].padded_cube = SGX535_FS_PADDED_NONE;
        key = &unit_read;
        status = compile_once(ir, count, key, out);
    }
    bool enabled = false;
    for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        enabled |= key->sampler[u].fractional_lod_clamp != 0;
    if (enabled &&
        (status == SGX535_FS_ERR_LIMIT ||
         (status == SGX535_FS_OK && out->constant_count > SGX535_FS_OPTIONAL_CONSTANTS))) {
        struct sgx535_fs_key original = *key;
        for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
            original.sampler[u].fractional_lod_clamp = 0;
        status = compile_once(ir, count, &original, out);
    }
    return status;
}

/* Work on uniforms and a witness must cost no fallback: only a first form that compiles and leaves
 * the link its constant headroom has them. Otherwise the program is compiled without that work, and
 * then without the witness and marked unwitnessed; its cap stays. */
enum sgx535_fs_status sgx535_fs_compile_registers(const struct sgx535_fs_instruction *ir,
                                                  uint32_t count, const struct sgx535_fs_key *key,
                                                  struct sgx535_fs_program *out)
{
    enum sgx535_fs_status status;
    struct sgx535_fs_key whole;
    if (key && out && key->compute) {
        status = compile_once(ir, count, key, out);
        if (status == SGX535_FS_OK && out->constant_count <= SGX535_FS_OPTIONAL_CONSTANTS) {
            bool read = false; /* a byte form may read none */
            for (unsigned k = 0; k < out->work.steps; k++)
                read |= out->work.step[k].sa != 0;
            out->work.steps = read ? out->work.steps : 0;
            return status;
        }
        whole = *key;
        whole.compute = 0;
        key = &whole;
    }
    if (!key || !out || !key->witness)
        return compile_fallbacks(ir, count, key, out);
    status = compile_once(ir, count, key, out);
    if (status == SGX535_FS_OK && out->constant_count <= SGX535_FS_OPTIONAL_CONSTANTS)
        return status;
    struct sgx535_fs_key unwitnessed = *key;
    unwitnessed.witness = 0;
    status = compile_fallbacks(ir, count, &unwitnessed, out);
    out->unwitnessed = 1;
    return status;
}

/* ---- temporaries by spill --------------------------------------------------------------- */

/* Whether IN is one dword the backend computes: not a source of lanes, nor a constant, input or
 * system value, which hold no temporary of their own. */
_Static_assert(SGX535_FS_MOV < SGX535_FS_DDX && SGX535_FS_SEL - SGX535_FS_MOV == 17,
               "MOV to SEL: the one-dword arithmetic ops, in one range");
static bool spillable(const struct sgx535_fs_instruction *in)
{
    return (in->op >= SGX535_FS_MOV && in->op <= SGX535_FS_SEL) || in->op == SGX535_FS_TEXC ||
           in->op == SGX535_FS_FETCHC || in->op == SGX535_FS_LOAD || in->op == SGX535_FS_LOCAL_LOAD;
}

/* One local access at OUT[*N]: the index 0.0, its dword index, the access OP at IMM (a store writes
 * VALUE, and its index 1 names it as a spill's). False when the program is full. */
static bool spill_access(struct sgx535_fs_instruction *out, uint32_t *n, uint8_t op, uint16_t value,
                         uint32_t imm)
{
    const uint16_t at = (uint16_t)*n;
    if (*n + 3u > SGX535_FS_MAX_INSTRUCTIONS)
        return false;
    out[at] = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST};
    out[at + 1u] = (struct sgx535_fs_instruction){.op = SGX535_FS_LOCAL_INDEX, .src = {at}};
    out[at + 2u] = (struct sgx535_fs_instruction){.op = op,
                                                  .index = op == SGX535_FS_LOCAL_STORE,
                                                  .src = {(uint16_t)(at + 1u), value},
                                                  .imm = imm};
    *n += 3u;
    return true;
}

/* The slot of a literal that each reader makes for itself. */
#define SLOT_LITERAL UINT16_MAX

/* IN's copy into OUT (room for SGX535_FS_MAX_INSTRUCTIONS) with each value V that has a SLOT at
 * byte SLOT[V] - 1 of the local area: a store after its definition, a load before each reader,
 * every access at STRIDE. A SLOT_LITERAL is made in a temporary before each reader. Returns the
 * count, or 0 when it does not fit. */
static uint32_t spill_values(const struct sgx535_fs_instruction *in, uint32_t count,
                             const uint16_t *slot, uint32_t stride,
                             struct sgx535_fs_instruction *out, uint16_t *map)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_fs_instruction x = in[i];
        for (unsigned k = 0; k < sgx535_fs_sources(&x); k++) {
            const uint16_t v = in[i].src[k];
            unsigned same = 0;
            while (in[i].src[same] != v)
                same++;
            if (same == k && slot[v] == SLOT_LITERAL) {
                if (n == SGX535_FS_MAX_INSTRUCTIONS)
                    return 0;
                out[n] = in[v];
                out[n++].index = 1;
            } else if (same == k && slot[v] &&
                       !spill_access(out, &n, SGX535_FS_LOCAL_LOAD, 0,
                                     stride << 16 | (slot[v] - 1u)))
                return 0;
            x.src[k] = same < k ? x.src[same] : slot[v] ? (uint16_t)(n - 1u) : map[v];
        }
        if (x.op == SGX535_FS_LOCAL_LOAD || x.op == SGX535_FS_LOCAL_STORE)
            x.imm = stride << 16 | (x.imm & 0xffffu);
        if (n == SGX535_FS_MAX_INSTRUCTIONS)
            return 0;
        map[i] = (uint16_t)n;
        out[n++] = x;
        if (slot[i] && slot[i] != SLOT_LITERAL &&
            !spill_access(out, &n, SGX535_FS_LOCAL_STORE, map[i], stride << 16 | (slot[i] - 1u)))
            return 0;
    }
    return n;
}

/* What a round of compile_spilling() works on. READS: the instructions that read a value. LIVE: at
 * each instruction, the values defined before it and read at it or after, those with a slot left
 * out. */
struct spill {
    struct sgx535_fs_instruction ir[2][SGX535_FS_MAX_INSTRUCTIONS];
    uint16_t slot[SGX535_FS_MAX_INSTRUCTIONS], map[SGX535_FS_MAX_INSTRUCTIONS],
        use[SGX535_FS_MAX_INSTRUCTIONS], live[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t reads[SGX535_FS_MAX_INSTRUCTIONS];
    bool by_reads;
    struct sgx535_fs_program alone; /* read_temporaries' */
};

/* A round starts with no slot and nothing counted. */
static void spill_start(struct spill *s)
{
    memset(s->slot, 0, sizeof(s->slot));
    memset(s->use, 0, sizeof(s->use));
    memset(s->reads, 0, sizeof(s->reads));
    memset(s->live, 0, sizeof(s->live));
}

/* Of the values of IR defined before AT and read after it, one gets the slot at STRIDE and leaves
 * LIVE: the one with the most instructions up to its next read, BY_READS divided by the square of
 * its readers, which take a load each. False when there is none, or none read later than AT where
 * LATER. */
static bool spill_one(struct spill *s, const struct sgx535_fs_instruction *ir, uint32_t n,
                      uint32_t at, uint32_t stride, bool later)
{
    uint32_t best = UINT32_MAX, last = at;
    memset(s->use, 0, at * sizeof(*s->use));
    for (uint32_t i = n; i-- > at;)
        for (unsigned k = 0; k < sgx535_fs_sources(&ir[i]); k++)
            if (ir[i].src[k] < at)
                s->use[ir[i].src[k]] = (uint16_t)i;
    for (uint32_t v = 0; v < at; v++) {
        const uint64_t mine = s->by_reads ? s->reads[v] : 1u,
                       other = s->by_reads && best != UINT32_MAX ? s->reads[best] : 1u;
        if (s->use[v] && !s->slot[v] && spillable(&ir[v]) &&
            (best == UINT32_MAX ||
             (s->use[v] - at) * other * other > (s->use[best] - at) * mine * mine))
            best = v;
    }
    if (best == UINT32_MAX || (later && s->use[best] == at))
        return false;
    s->slot[best] = (uint16_t)(stride + 1u);
    for (uint32_t i = at; i < n; i++)
        for (unsigned k = 0; k < sgx535_fs_sources(&ir[i]); k++)
            last = ir[i].src[k] == best ? i : last;
    for (uint32_t i = at; i <= last; i++)
        s->live[i]--;
    return true;
}

/* Whether A and B take as many temporaries of their own, or nearly: a texture read that is filtered
 * or wrapped in USE takes many. */
static bool same_room(const struct sgx535_fs_instruction *a, const struct sgx535_fs_instruction *b,
                      const struct sgx535_fs_key *key)
{
    if (a->op != SGX535_FS_TEX || b->op != SGX535_FS_TEX)
        return a->op != SGX535_FS_TEX && b->op != SGX535_FS_TEX;
    return a->comp == b->comp && a->dim == b->dim &&
           !memcmp(&key->sampler[a->index], &key->sampler[b->index], sizeof(key->sampler[0]));
}

/* The temporaries that IN, a texture read, takes in a program of its own, where nothing else holds
 * any; 0 when that program does not compile. */
static uint32_t read_temporaries(const struct sgx535_fs_instruction *in,
                                 const struct sgx535_fs_key *key, struct sgx535_fs_program *p)
{
    const uint32_t sources = sgx535_fs_sources(in);
    struct sgx535_fs_instruction ir[4 + 1 + 2 * 4];
    struct sgx535_fs_key alone = *key;
    uint32_t n = 0;
    alone.varying[0] = alone.varying[1] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
    for (; n < sources; n++)
        ir[n] = (struct sgx535_fs_instruction){
            .op = SGX535_FS_INPUT, .index = (uint16_t)(n / 4u), .comp = (uint8_t)(n % 4u)};
    ir[n++] = *in;
    for (uint32_t k = 0; k < sources; k++)
        ir[sources].src[k] = (uint16_t)k;
    for (uint8_t c = 0; c < 4; c++)
        ir[n++] = (struct sgx535_fs_instruction){
            .op = SGX535_FS_TEXC, .comp = c, .src = {(uint16_t)sources}};
    for (uint8_t c = 0; c < 4; c++, n++)
        ir[n] = (struct sgx535_fs_instruction){
            .op = SGX535_FS_OUTPUT, .index = c, .src = {(uint16_t)(n - 4u)}};
    return sgx535_fs_compile_registers(ir, n, &alone, p) == SGX535_FS_OK ? p->temps : 0;
}

/* The values that a compile which ran out of temporaries at AT needs in the local area, from STRIDE
 * up: LEAST at AT, and as many as leave it OWN temporaries, then one at each later instruction like
 * that one where more are live than the compile has held at once so far. Returns the area's new
 * size, STRIDE when nothing can move. */
static uint32_t spill_round(struct spill *s, const struct sgx535_fs_instruction *ir, uint32_t n,
                            const struct sgx535_fs_key *key, uint32_t at, uint32_t least,
                            uint32_t own, uint32_t stride)
{
    const uint32_t first = stride;
    uint32_t held = 0;
    spill_start(s);
    for (uint32_t i = 0; i < n; i++)
        for (unsigned k = 0; k < sgx535_fs_sources(&ir[i]); k++) {
            s->reads[ir[i].src[k]] += s->use[ir[i].src[k]] != i;
            s->use[ir[i].src[k]] = (uint16_t)i;
        }
    for (uint32_t v = 0; v < n; v++)
        for (uint32_t i = v + 1u; spillable(&ir[v]) && i <= s->use[v]; i++)
            s->live[i]++;
    for (uint32_t i = 0; i < at; i++)
        held = s->live[i] > held ? s->live[i] : held;
    for (uint32_t i = at; i < n; i++)
        while ((stride == first ||
                (i == at && (stride < first + 4u * least || s->live[i] + own > SGX535_FS_TEMPS)) ||
                (s->live[i] > held && same_room(&ir[i], &ir[at], key))) &&
               stride < SGX535_USE_LOCAL_MAX_STRIDE &&
               spill_one(s, ir, n, i, stride, stride != first))
            stride += 4u;
    return stride;
}

/* Whether PROGRAM's SA words hold IN's, a literal or a uniform. */
static bool constant_placed(const struct sgx535_fs_program *p,
                            const struct sgx535_fs_instruction *in)
{
    const uint32_t kind = in->op == SGX535_FS_CONST ? SGX535_FS_CONSTANT_LITERAL : uniform_kind(in);
    for (uint32_t k = 1; k < p->constant_count; k++)
        if (p->constant[k].kind == kind &&
            p->constant[k].value == (in->op == SGX535_FS_CONST ? in->imm : in->index))
            return true;
    return false;
}

/* Gives a SLOT_LITERAL to as many literals as the compile P has too few SA words for beside an
 * epilogue's (ROOM words): each reader makes its own by one instruction. Those with
 * the fewest readers go first; one in a loop counts for LOOP_READS. False if there are too few. */
static bool literal_round(struct spill *s, const struct sgx535_fs_instruction *ir, uint32_t n,
                          const struct sgx535_fs_program *p, uint32_t room)
{
    enum { LOOP_READS = 64 };
    uint32_t unplaced = 0, movable = 0, depth = 0;
    /* USE: the first instruction of the same word, plus 1; READS: that one's readers */
    spill_start(s);
    for (uint32_t i = 0; i < n; i++) {
        depth += ir[i].op == SGX535_FS_LOOP;
        depth -= ir[i].op == SGX535_FS_ENDLOOP;
        if ((ir[i].op == SGX535_FS_CONST && !ir[i].index) || ir[i].op == SGX535_FS_UNIFORM) {
            uint32_t first = 0;
            while (ir[first].op != ir[i].op || ir[first].index != ir[i].index ||
                   ir[first].comp != ir[i].comp || ir[first].imm != ir[i].imm)
                first++;
            s->use[i] = (uint16_t)(first + 1u);
        }
        for (unsigned k = 0; k < sgx535_fs_sources(&ir[i]); k++) {
            unsigned same = 0; /* a reader makes a word once */
            while (ir[i].src[same] != ir[i].src[k])
                same++;
            if (same == k && s->use[ir[i].src[k]])
                s->reads[s->use[ir[i].src[k]] - 1u] += depth ? LOOP_READS : 1u;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        const bool hardware = ir[i].op == SGX535_FS_CONST && hardware_constant(ir[i].imm);
        unplaced += s->reads[i] && !hardware && !constant_placed(p, &ir[i]);
        if (hardware || ir[i].op != SGX535_FS_CONST)
            s->reads[i] = 0;
        movable += s->reads[i] != 0;
    }
    if (!movable || movable < unplaced)
        return false;
    uint32_t left = p->constant_count + unplaced;
    do { /* one at least: a refusal may want several words in a row */
        uint32_t best = n;
        for (uint32_t i = 0; i < n; i++)
            if (s->reads[i] && (best == n || s->reads[i] < s->reads[best]))
                best = i;
        s->reads[best] = 0;
        for (uint32_t i = best; i < n; i++)
            if (s->use[i] == best + 1u)
                s->slot[i] = SLOT_LITERAL;
    } while (--left > room && --movable);
    return true;
}

bool sgx535_fs_no_spill;
unsigned sgx535_fs_spill_rounds;
/* Compiles IR, whose first compile OUT returned STATUS, again with values moved to its local area
 * until it has temporaries enough, and with literals made where they are read until it has SA words
 * enough. Returns the last status; sets *MOVED when a value moved. */
static enum sgx535_fs_status spill_rounds(struct spill *s, const struct sgx535_fs_instruction *ir,
                                          uint32_t n, const struct sgx535_fs_key *key,
                                          enum sgx535_fs_status status,
                                          struct sgx535_fs_program *out, bool *moved)
{
    const uint32_t room = SGX535_FS_BODY_CONSTANTS - key->reserved;
    uint32_t stride = 0, again = UINT32_MAX, repeats = 0, own = 0;
    bool literals = key->reserved;
    memcpy(s->ir[0], ir, n * sizeof(*ir));
    for (uint32_t i = 0; i < n; i++)
        if (ir[i].op == SGX535_FS_LOCAL_LOAD || ir[i].op == SGX535_FS_LOCAL_STORE)
            stride = ir[i].imm >> 16;
    for (unsigned from = 0;; from ^= 1u) {
        /* Per-pixel flow takes no local access (sgx535_fs_varying_flow), which leaves the first
         * refusal. */
        const bool refused = status == SGX535_FS_ERR_LIMIT && out->reason,
                   temporaries =
                       refused && !strcmp(out->reason, "temporaries") && out->failed_at < n,
                   constants =
                       refused ? !strcmp(out->reason, "constants")
                               : status == SGX535_FS_OK && literals && out->constant_count > room;
        const uint32_t at = out->failed_at;
        if (refused) /* it was without them */
            (void)drop_kept(s->ir[from], n);
        /* The registers of a read must also lie side by side, which may take several rounds at the
         * same one: from the third on they move more than one value. */
        repeats = temporaries && at == again ? repeats + 1u : 0;
        if (temporaries && at != again) {
            const struct sgx535_fs_instruction *in = &s->ir[from][at];
            own = in->op == SGX535_FS_TEX ? read_temporaries(in, key, &s->alone) : 0;
        }
        const uint32_t size = temporaries
                                  ? spill_round(s, s->ir[from], n, key, at,
                                                repeats > 2u ? repeats - 1u : 1u, own, stride)
                                  : stride;
        if (temporaries ? size == stride
                        : !constants || !literal_round(s, s->ir[from], n, out, room))
            return status;
        literals |= constants;
        *moved |= temporaries;
        n = spill_values(s->ir[from], n, s->slot, size, s->ir[!from], s->map);
        stride = size;
        again = temporaries ? s->map[at] : UINT32_MAX;
        if (!n)
            return SGX535_FS_ERR_LIMIT;
        if (POULSBACK_SELFCHECK)
            sgx535_fs_spill_rounds++;
        status = sgx535_fs_compile_registers(s->ir[!from], n, key, out);
    }
}

/* A program refused for its temporaries or its constants is compiled by spill_rounds(). Which
 * values move best differs, so where any does, the shorter program of both choices is taken. The
 * other one is not tried after a refusal, since it moves among the same values: the first refusal
 * stays
 * (docs/internals/compiler/fragment.md#temporaries-by-spill). */
static enum sgx535_fs_status compile_spilling(const struct sgx535_fs_instruction *ir,
                                              uint32_t count, const struct sgx535_fs_key *key,
                                              struct sgx535_fs_program *out)
{
    const enum sgx535_fs_status first = sgx535_fs_compile_registers(ir, count, key, out);
    enum sgx535_fs_status status = first;
    if ((status == SGX535_FS_OK ? !key->reserved
                                : status != SGX535_FS_ERR_LIMIT || !out || !out->reason) ||
        (POULSBACK_SELFCHECK && sgx535_fs_no_spill) || count > SGX535_FS_MAX_INSTRUCTIONS)
        return status;
    struct sgx535_fs_key whole = *key; /* every step is a compile: not two */
    whole.compute = 0;
    key = &whole;
    struct spill *s = malloc(sizeof(*s));
    struct sgx535_fs_program *other = malloc(sizeof(*other));
    bool moved = false;
    if (s && other) {
        *other = *out;
        s->by_reads = true;
        status = spill_rounds(s, ir, count, key, first, out, &moved);
        s->by_reads = false;
        if (moved && status == SGX535_FS_OK &&
            spill_rounds(s, ir, count, key, first, other, &moved) == SGX535_FS_OK &&
            other->instruction_count < out->instruction_count)
            *out = *other;
    }
    free(s);
    free(other);
    return status == SGX535_FS_OK ? status : sgx535_fs_compile_registers(ir, count, key, out);
}

/* The products' fold, made once on the program as written: the keys count that one's products, and
 * a spilled program has others. It is taken only where its program links no longer and no wider
 * than the unfolded one for a plain colour write: a fold can cost a byte colour form. Where the
 * folded compile fails, the unfolded one is taken. */
enum sgx535_fs_status sgx535_fs_compile(const struct sgx535_fs_instruction *ir, uint32_t count,
                                        const struct sgx535_fs_key *key,
                                        struct sgx535_fs_program *out)
{
    static const struct sgx535_fs_epilogue_key write = {.colormask = 15};
    if (!key || !(key->zero_uniforms | key->one_uniforms) || !ir ||
        count > SGX535_FS_MAX_INSTRUCTIONS)
        return compile_spilling(ir, count, key, out);
    struct sgx535_fs_key unfolded = *key;
    unfolded.zero_uniforms = unfolded.one_uniforms = 0;
    struct sgx535_fs_instruction *folded = malloc((count + 1u) * sizeof(*folded));
    enum sgx535_fs_status status = SGX535_FS_ERR_LIMIT;
    if (folded) {
        sgx535_fs_fold_products(ir, count, key->zero_uniforms, key->one_uniforms, folded);
        status = compile_spilling(folded, count, &unfolded, out);
    }
    free(folded);
    if (status != SGX535_FS_OK)
        return compile_spilling(ir, count, &unfolded, out);
    struct sgx535_fs_program *p = malloc(sizeof(*p));
    struct sgx535_fs_variant *v = malloc(2u * sizeof(*v));
    if (p && v && sgx535_fs_compile_registers(ir, count, &unfolded, p) == SGX535_FS_OK &&
        (!key->reserved || p->constant_count <= out->constant_count) &&
        sgx535_fs_link(p, &write, &v[1]) == SGX535_FS_OK &&
        (sgx535_fs_link(out, &write, &v[0]) != SGX535_FS_OK ||
         v[0].instruction_count > v[1].instruction_count || v[0].primary > v[1].primary))
        *out = *p;
    free(p);
    free(v);
    return status;
}
