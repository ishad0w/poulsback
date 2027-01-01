// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The pixel epilogue: the colour write, or the visibility test and then the colour write as a
 * second phase (docs/internals/compiler/fragment.md#epilogues). */
#include "poulsback_selfcheck.h"
#include "sgx535_fs.h"
#include <stdbool.h>
#include <string.h>

int sgx535_fs_temps(bool *busy, unsigned limit, uint32_t *high, unsigned n)
{
    for (unsigned t = 0; t + n <= limit; t++) {
        unsigned k = 0;
        while (k < n && !busy[t + k])
            k++;
        if (k < n)
            continue;
        for (k = 0; k < n; k++)
            busy[t + k] = true;
        if (t + n > *high)
            *high = t + n;
        return (int)t;
    }
    return -1;
}
int sgx535_fs_constant(struct sgx535_fs_constant *table, uint32_t *count, uint32_t kind,
                       uint32_t value)
{
    const struct sgx535_fs_constant key = {kind, value};
    uint32_t i = 1;
    if (!*count)
        *count = 1;
    while (i < *count && memcmp(&table[i], &key, sizeof(key)))
        i++;
    if (i == *count) {
        if (*count == SGX535_FS_MAX_CONSTANTS)
            return -1;
        table[(*count)++] = key;
    }
    return (int)i;
}
struct sgx535_fs_iteration sgx535_fs_iterate(enum sgx535_fs_source source, uint32_t pa)
{
    const uint8_t components = source == SGX535_FS_FROM_ZABS ? 3 : 4;
    return (struct sgx535_fs_iteration){.source = (uint8_t)source,
                                        .varying = SGX535_FS_NO_VARYING,
                                        .components = components,
                                        .pa = (uint8_t)pa,
                                        .dwords = components};
}

#define NO_REG 0xffu
/* The selectors of SOP2's colour and alpha halves, and SOPWM's. */
enum { C_ZERO, C_S1, C_S2, C_S1A, C_S2A, C_ASAT };
enum { A_ZERO, A_S1A, A_S2A };
enum { W_ZERO = 0, W_S1 = 2, W_S1A = 3, W_S2 = 6, W_S2A = 7 };
enum { OP_ADD, OP_SUB, OP_MIN, OP_MAX };
/* GL's logic ops, in GL's order. */
enum {
    CLEAR,
    AND,
    AND_REVERSE,
    COPY,
    AND_INVERTED,
    NOOP,
    XOR,
    OR,
    NOR,
    EQUIV,
    INVERT,
    OR_REVERSE,
    COPY_INVERTED,
    OR_INVERTED,
    NAND,
    SET
};

struct linker {
    struct sgx535_fs_variant *out;
    const struct sgx535_fs_program *body;
    bool busy[SGX535_FS_TEMPS];
    bool in_pa0; /* the colour phase: phase 1 left COLOR0 packed in pa0 */
};

static const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0};
static struct sgx535_use_operand reg(uint8_t bank, uint32_t number)
{
    return (struct sgx535_use_operand){bank, (uint8_t)number, 0};
}
#define PA0 reg(SGX535_USE_PA, 0)
#define O0 reg(SGX535_USE_O, 0)
#define ONES reg(SGX535_USE_C, 56) /* all bits set, for COPY_INVERTED: c56 & ~src */

static enum sgx535_fs_status refuse(struct linker *l, const char *reason)
{
    l->out->reason = reason;
    return SGX535_FS_ERR_UNSUPPORTED;
}

static bool put(struct linker *l, struct sgx535_use_instruction in)
{
    const uint32_t capacity = sizeof(l->out->words) / sizeof(l->out->words[0]) / 2u;
    uint32_t *const count = &l->out->instruction_count;
    uint32_t w[6];
    in.core = l->body->core;
    const enum sgx535_use_status status = sgx535_use_append(l->out->words, count, capacity, &in);
    /* the copy of a modified operand to a temporary may take that one for its first step */
    if (status == SGX535_USE_ERR_UNSUPPORTED && in.dst.bank == SGX535_USE_R &&
        *count + 2u <= capacity && sgx535_use_clamp(&in, in.dst.number, w) == 2u) {
        memcpy(l->out->words + 2u * *count, w, 4u * sizeof(w[0]));
        *count += 2u;
        return true;
    }
    return status == SGX535_USE_OK;
}

static int constant(struct linker *l, uint32_t what)
{
    const int sa = sgx535_fs_constant(l->out->constant, &l->out->constant_count,
                                      SGX535_FS_CONSTANT_EPILOGUE, what);
    if (sa < 0)
        l->out->reason = "constants for the epilogue";
    return sa;
}

static int scratch(struct linker *l)
{
    return sgx535_fs_temps(l->busy, SGX535_FS_TEMPS, &l->out->temps, 1);
}

/* Packs take no modifiers, and the second pack reads its sources after the first wrote DST, so a
 * modified source or one in DST (CLOBBERED) goes through a temporary. */
static bool unmodified(struct linker *l, struct sgx535_use_operand *o, bool clobbered)
{
    int t;
    if (!o->mod && !clobbered)
        return true;
    t = scratch(l);
    if (t < 0 ||
        !put(l, (struct sgx535_use_instruction){.opcode = o->mod ? SGX535_USE_FMAX : SGX535_USE_MOV,
                                                .skipinv = 1,
                                                .dst = reg(SGX535_USE_R, (uint32_t)t),
                                                .src = {none, *o, o->mod ? *o : none}}))
        return false;
    *o = reg(SGX535_USE_R, (uint32_t)t);
    return true;
}

/* A body's colour instruction with its destination and END; a move onto itself is dropped. */
static bool word(struct linker *l, struct sgx535_use_instruction in, struct sgx535_use_operand dst,
                 bool end)
{
    if (in.opcode == SGX535_USE_MOV && !end && in.src[1].bank == dst.bank &&
        in.src[1].number == dst.number)
        return true;
    in.skipinv = 1, in.end = end, in.dst = dst;
    return put(l, in);
}

/* As word(), then GL's fog when the body has it: RGB = C f + F (1 - f), or C (1 - f) + F f where the
 * body swaps them, the alpha C's. */
static bool fogged_word(struct linker *l, struct sgx535_use_instruction in,
                        struct sgx535_use_operand dst, bool end)
{
    const struct sgx535_fs_program *p = l->body;
    struct sgx535_use_operand c = in.src[1];
    int t;
    if (!p->fog)
        return word(l, in, dst, end);
    if (in.opcode != SGX535_USE_MOV) {
        if ((t = scratch(l)) < 0 || !word(l, in, reg(SGX535_USE_R, (uint32_t)t), false))
            return false;
        c = reg(SGX535_USE_R, (uint32_t)t);
    }
    /* alpha: C's alpha x 1 + F's x 0 */
    const uint8_t sel[4] = {C_S2A, C_S2A, A_ZERO, A_ZERO},
                  comp[4] = {p->fog_swapped, !p->fog_swapped, 1, 0};
    return word(l, sgx535_fs_sop2(c, p->fog_src, sel, comp, 0, 0), dst, end);
}

uint32_t sgx535_fs_color_instructions(const struct sgx535_fs_program *p)
{
    const bool chained = p->color_form == SGX535_FS_COLOR_CHAINED_WORD,
               floats =
                   p->color_form == SGX535_FS_COLOR_FLOAT || p->color_form == SGX535_FS_COLOR_F16,
               packs = floats || p->color_form == SGX535_FS_COLOR_PACKED_WORD;
    /* fog takes a moved source itself */
    const bool word = !floats && !(p->fog && p->color_word.opcode == SGX535_USE_MOV);
    return (packs ? 2u : 0u) + (chained ? 1u + p->color_doubles : 0u) + word + p->fog;
}

/* COLOR0 into DST's bytes B, G, R, A: G and R by mask 0110, whose lower byte takes the first
 * source, then B and A by mask 1001. */
static bool pack(struct linker *l, struct sgx535_use_operand dst, bool end)
{
    const struct sgx535_fs_program *p = l->body;
    struct sgx535_use_operand c[4], to = dst;
    struct sgx535_use_instruction in = p->color_word;
    int t;
    /* The pixel task must own a PA destination: a body without iterated inputs has none, and the
     * source of a blend or masked write would read as zero. */
    if (dst.bank == SGX535_USE_PA && l->out->primary <= dst.number)
        l->out->primary = dst.number + 1u;
    if (l->in_pa0) {
        if (dst.bank == SGX535_USE_PA && !dst.number && !end)
            return true;
        return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                                      .skipinv = 1,
                                                      .end = end,
                                                      .dst = dst,
                                                      .src = {none, PA0, none}});
    }
    if (p->color_form == SGX535_FS_COLOR_WORD)
        return fogged_word(l, in, dst, end);
    /* a word without a third source adds the temporary to itself */
    if (p->color_form == SGX535_FS_COLOR_CHAINED_WORD) {
        struct sgx535_use_instruction first = p->color_pre;
        if ((t = scratch(l)) < 0)
            return false;
        first.skipinv = 1, first.dst = reg(SGX535_USE_R, (uint32_t)t);
        if (!put(l, first))
            return false;
        for (unsigned i = 0; i < p->color_doubles; i++) {
            struct sgx535_use_instruction twice = p->color_double[i];
            if ((t = scratch(l)) < 0)
                return false;
            twice.skipinv = 1, twice.src[1] = twice.src[2] = first.dst;
            twice.dst = reg(SGX535_USE_R, (uint32_t)t);
            if (!put(l, twice))
                return false;
            first.dst = twice.dst;
        }
        if (!p->color_third)
            in.src[2] = first.dst;
        in.src[1] = first.dst;
        return fogged_word(l, in, dst, end);
    }
    if (p->color_form == SGX535_FS_COLOR_PACKED_WORD) {
        if ((t = scratch(l)) < 0)
            return false;
        to = reg(SGX535_USE_R, (uint32_t)t);
    }
    memcpy(c, p->color, sizeof(c));
    for (unsigned k = 0; k < 4; k++)
        if (!unmodified(l, &c[k], k >= 2 && c[k].bank == to.bank && c[k].number == to.number))
            return false;
    if (p->color_form == SGX535_FS_COLOR_F16)
        return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_PCKU8F16,
                                                      .skipinv = 1,
                                                      .scale = 1,
                                                      .writemask = 1,
                                                      .mask = 6,
                                                      .lane1 = p->color_lane[1],
                                                      .lane2 = p->color_lane[0],
                                                      .dst = to,
                                                      .src = {none, c[1], c[0]}}) &&
               put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_PCKU8F16,
                                                      .skipinv = 1,
                                                      .scale = 1,
                                                      .writemask = 1,
                                                      .end = end,
                                                      .mask = 9,
                                                      .lane1 = p->color_lane[2],
                                                      .lane2 = p->color_lane[3],
                                                      .dst = to,
                                                      .src = {none, c[2], c[3]}});
    if (!put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_PCKU8F32,
                                                .skipinv = 1,
                                                .scale = 1,
                                                .writemask = 1,
                                                .mask = 6,
                                                .dst = to,
                                                .src = {none, c[1], c[0]}}) ||
        !put(l,
             (struct sgx535_use_instruction){.opcode = SGX535_USE_PCKU8F32,
                                             .skipinv = 1,
                                             .scale = 1,
                                             .writemask = 1,
                                             .end = end && p->color_form == SGX535_FS_COLOR_FLOAT,
                                             .mask = 9,
                                             .dst = to,
                                             .src = {none, c[2], c[3]}}))
        return false;
    if (p->color_form == SGX535_FS_COLOR_FLOAT)
        return true;
    in.src[1] = to;
    return fogged_word(l, in, dst, end);
}

/* A masked write of pa0 into o0 (the maximum of pa0 with itself, factors unused). */
static bool masked(struct linker *l, uint8_t colormask)
{
    /* SOPWM's write mask: A 0, B 1, G 2, R 3. */
    uint8_t mask = (uint8_t)((colormask & 1u) << 3 | (colormask & 2u) << 1 | (colormask & 4u) >> 1 |
                             (colormask & 8u) >> 3);
    return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_SOPWM,
                                                  .skipinv = 1,
                                                  .end = 1,
                                                  .mask = mask,
                                                  .dst = O0,
                                                  .src = {none, PA0, PA0},
                                                  .cop = OP_MAX,
                                                  .aop = OP_MAX});
}

/* ---- blending -------------------------------------------------------------------- */

static bool constant_factor(uint8_t f)
{
    return f >= SGX535_FS_CONSTANT_COLOR && f <= SGX535_FS_ONE_MINUS_CONSTANT_ALPHA;
}
/* GL's factor F as SOP2's selector and complement, the source in s1 (SWAP: in s2). */
static void selector(uint8_t f, bool alpha, bool swap, uint8_t *sel, uint8_t *comp)
{
    uint8_t src = alpha ? (swap ? A_S2A : A_S1A) : (swap ? C_S2 : C_S1);
    uint8_t dst = alpha ? (swap ? A_S1A : A_S2A) : (swap ? C_S1 : C_S2);
    uint8_t src_alpha = alpha ? src : (swap ? C_S2A : C_S1A);
    uint8_t dst_alpha = alpha ? dst : (swap ? C_S1A : C_S2A);
    *comp = 0;
    switch (f) {
    case SGX535_FS_ONE:
        *comp = 1;
        /* fallthrough */
    case SGX535_FS_ZERO:
        *sel = alpha ? A_ZERO : C_ZERO;
        return;
    case SGX535_FS_ONE_MINUS_SRC_COLOR:
        *comp = 1;
        /* fallthrough */
    case SGX535_FS_SRC_COLOR:
        *sel = src;
        return;
    case SGX535_FS_ONE_MINUS_DST_COLOR:
        *comp = 1;
        /* fallthrough */
    case SGX535_FS_DST_COLOR:
        *sel = dst;
        return;
    case SGX535_FS_ONE_MINUS_SRC_ALPHA:
        *comp = 1;
        /* fallthrough */
    case SGX535_FS_SRC_ALPHA:
        *sel = src_alpha;
        return;
    case SGX535_FS_ONE_MINUS_DST_ALPHA:
        *comp = 1;
        /* fallthrough */
    case SGX535_FS_DST_ALPHA:
        *sel = dst_alpha;
        return;
    default: /* SRC_ALPHA_SATURATE: min(As, 1 - Ad) for colour, one for alpha */
        *sel = alpha ? A_ZERO : C_ASAT;
        *comp = alpha;
        return;
    }
}

/* A target without alpha reads destination alpha as one. */
static uint8_t substitute(uint8_t f, uint8_t target)
{
    if (target != SGX535_FS_TARGET_RGB8)
        return f;
    if (f == SGX535_FS_DST_ALPHA)
        return SGX535_FS_ONE;
    if (f == SGX535_FS_ONE_MINUS_DST_ALPHA || f == SGX535_FS_SRC_ALPHA_SATURATE)
        return SGX535_FS_ZERO;
    return f;
}

/* One side times its factor by sop2wm, colour bytes then alpha: the target
 * side as sop2wm T, X, o0, zero, F; the source side as sop2wm pa0, pa0, X, F, zero. X is the
 * operand the factor reads (the blend colour, the source or the target). */
static bool premultiply(struct linker *l, struct sgx535_use_operand dst, bool target_side,
                        const uint8_t factor[2], struct sgx535_use_operand blend_color)
{
    for (unsigned a = 0; a < 2; a++) {
        /* SRC_ALPHA_SATURATE's alpha factor is one */
        uint8_t f = a && factor[a] == SGX535_FS_SRC_ALPHA_SATURATE ? SGX535_FS_ONE : factor[a];
        uint8_t sel = W_ZERO, comp = 0;
        struct sgx535_use_operand x = blend_color;
        bool reads_x = true, alpha;
        switch (f) {
        case SGX535_FS_ZERO:
        case SGX535_FS_ONE:
            comp = f == SGX535_FS_ONE;
            reads_x = false;
            break;
        case SGX535_FS_SRC_ALPHA_SATURATE: /* the source side: min(As, 1 - Ad) */
            x = O0, sel = 1;
            reads_x = false;
            break;
        default:
            comp = f == SGX535_FS_ONE_MINUS_CONSTANT_COLOR ||
                   f == SGX535_FS_ONE_MINUS_CONSTANT_ALPHA || f == SGX535_FS_ONE_MINUS_SRC_COLOR ||
                   f == SGX535_FS_ONE_MINUS_SRC_ALPHA || f == SGX535_FS_ONE_MINUS_DST_COLOR ||
                   f == SGX535_FS_ONE_MINUS_DST_ALPHA;
            alpha = f >= SGX535_FS_CONSTANT_ALPHA ||
                    (f >= SGX535_FS_SRC_ALPHA && f <= SGX535_FS_ONE_MINUS_DST_ALPHA);
            if (f >= SGX535_FS_SRC_COLOR && f <= SGX535_FS_ONE_MINUS_SRC_ALPHA &&
                f != SGX535_FS_DST_COLOR && f != SGX535_FS_ONE_MINUS_DST_COLOR) {
                /* the source: X on the target side, the value itself on the source side */
                x = PA0, reads_x = target_side;
            } else if (f >= SGX535_FS_DST_COLOR && f <= SGX535_FS_ONE_MINUS_DST_ALPHA &&
                       f != SGX535_FS_SRC_ALPHA && f != SGX535_FS_ONE_MINUS_SRC_ALPHA) {
                x = O0, reads_x = !target_side;
            }
            /* s1 is X on the target side and the value on the source side */
            sel = (reads_x == target_side) ? (alpha ? W_S1A : W_S1) : (alpha ? W_S2A : W_S2);
            break;
        }
        if (!put(l, (struct sgx535_use_instruction){
                        .opcode = SGX535_USE_SOPWM,
                        .skipinv = 1,
                        .mask = a ? 1u : 14u,
                        .dst = dst,
                        .src = {none, target_side ? x : PA0, target_side ? O0 : x},
                        .csel1 = target_side ? W_ZERO : sel,
                        .csel2 = target_side ? sel : W_ZERO,
                        .cmod1 = target_side ? 0 : comp,
                        .cmod2 = target_side ? comp : 0}))
            return false;
    }
    return true;
}

/* Subtract in one half and reverse subtract in the other need opposite operand orders, so the
 * colour bytes and the alpha byte take one sop2wm each. */
static bool split(struct linker *l, const uint8_t f[4], const uint8_t eq[2], const uint8_t op[2],
                  struct sgx535_use_operand dst_value, bool partial)
{
    static const uint8_t colour[] = {[C_ZERO] = W_ZERO, [C_S1] = W_S1,   [C_S2] = W_S2,
                                     [C_S1A] = W_S1A,   [C_S2A] = W_S2A, [C_ASAT] = 1};
    static const uint8_t alpha[] = {[A_ZERO] = W_ZERO, [A_S1A] = W_S1A, [A_S2A] = W_S2A};
    for (unsigned a = 0; a < 2; a++) {
        bool swap = eq[a] == SGX535_FS_EQ_REVERSE_SUBTRACT;
        uint8_t sel[2], comp[2];
        selector(f[2u * a + swap], a, swap, &sel[0], &comp[0]);
        selector(f[2u * a + !swap], a, swap, &sel[1], &comp[1]);
        if (!put(l, (struct sgx535_use_instruction){
                        .opcode = SGX535_USE_SOPWM,
                        .skipinv = 1,
                        .end = a && !partial,
                        .mask = a ? 1u : 14u,
                        .dst = partial ? PA0 : O0,
                        .src = {none, swap ? dst_value : PA0, swap ? PA0 : dst_value},
                        .csel1 = a ? alpha[sel[0]] : colour[sel[0]],
                        .csel2 = a ? alpha[sel[1]] : colour[sel[1]],
                        .cmod1 = comp[0],
                        .cmod2 = comp[1],
                        .cop = op[a],
                        .aop = op[a]}))
            return false;
    }
    return true;
}

static bool reads_blend_color(const struct sgx535_fs_epilogue_key *k)
{
    const uint8_t f[4] = {k->rgb_src, k->rgb_dst, k->alpha_src, k->alpha_dst};
    for (unsigned i = 0; i < 4; i++)
        if (constant_factor(substitute(f[i], k->target)))
            return true;
    return false;
}

static enum sgx535_fs_status blend(struct linker *l, const struct sgx535_fs_epilogue_key *k)
{
    uint8_t f[4] = {substitute(k->rgb_src, k->target), substitute(k->rgb_dst, k->target),
                    substitute(k->alpha_src, k->target), substitute(k->alpha_dst, k->target)};
    uint8_t eq[2] = {k->rgb_eq, k->alpha_eq}, op[2], sel[4], comp[4];
    bool swap = eq[0] == SGX535_FS_EQ_REVERSE_SUBTRACT || eq[1] == SGX535_FS_EQ_REVERSE_SUBTRACT;
    bool partial = (k->colormask & 15u) != 15u;
    bool blend_color = reads_blend_color(k);
    struct sgx535_use_operand dst_value = O0;
    int sa = -1;
    for (unsigned c = 0; c < 2; c++) {
        if (eq[c] > SGX535_FS_EQ_MAX)
            return refuse(l, "blend equation");
        /* min and max take no factors; sop2's are ONE then. */
        if (eq[c] >= SGX535_FS_EQ_MIN)
            f[2u * c] = f[2u * c + 1u] = SGX535_FS_ONE;
        op[c] = eq[c] == SGX535_FS_EQ_ADD                ? OP_ADD
                : eq[c] <= SGX535_FS_EQ_REVERSE_SUBTRACT ? OP_SUB
                : eq[c] == SGX535_FS_EQ_MIN              ? OP_MIN
                                                         : OP_MAX;
    }
    /* Reverse subtract swaps the sources of both halves, unless the other half subtracts
     * (split). */
    bool halves = swap && (eq[0] == SGX535_FS_EQ_SUBTRACT || eq[1] == SGX535_FS_EQ_SUBTRACT);
    for (unsigned i = 0; i < 4; i++)
        if (f[i] > SGX535_FS_SRC_ALPHA_SATURATE)
            return refuse(l, "blend factor");
    /* GL 2.1 takes SRC_ALPHA_SATURATE as a source factor only. */
    if (f[1] == SGX535_FS_SRC_ALPHA_SATURATE || f[3] == SGX535_FS_SRC_ALPHA_SATURATE)
        return refuse(l, "SRC_ALPHA_SATURATE as a destination factor (GL 2.1: source only)");
    /* asat is min(s1a, 1 - s2a) with the source in s1, so a colour half with swapped operands has
     * the source premultiplied by it first. */
    /* Two fractional products must each reach UNORM8 before they are combined; a zero or unit
     * factor needs no extra rounding. */
    bool round_terms =
        k->rounding == SGX535_FS_ROUND_TERMS && ((f[0] > SGX535_FS_ONE && f[1] > SGX535_FS_ONE) ||
                                                 (f[2] > SGX535_FS_ONE && f[3] > SGX535_FS_ONE));
    if (round_terms || blend_color ||
        (f[0] == SGX535_FS_SRC_ALPHA_SATURATE &&
         (halves ? eq[0] == SGX535_FS_EQ_REVERSE_SUBTRACT : swap))) {
        /* Both sides times their factors, then ONE and ONE: the target side
         * into a temporary first (it may read the unmultiplied source), then
         * the source in pa0. */
        const uint8_t fd[2] = {f[1], f[3]}, fsrc[2] = {f[0], f[2]};
        int t = scratch(l);
        struct sgx535_use_operand factor = PA0;
        if (blend_color) {
            sa = constant(l, SGX535_FS_BLEND_COLOR);
            if (sa < 0)
                return SGX535_FS_ERR_LIMIT;
            factor = reg(SGX535_USE_SA, (uint32_t)sa);
            /* sop2wm reads SA 0-63 only */
            if (sa >= 64 && !unmodified(l, &factor, true))
                return SGX535_FS_ERR_LIMIT;
        }
        if (t < 0 || !pack(l, PA0, false))
            return SGX535_FS_ERR_LIMIT;
        dst_value = reg(SGX535_USE_R, (uint32_t)t);
        if (!premultiply(l, dst_value, true, fd, factor) ||
            !premultiply(l, PA0, false, fsrc, factor))
            return SGX535_FS_ERR_LIMIT;
        for (unsigned i = 0; i < 4; i++)
            f[i] = SGX535_FS_ONE;
    } else if (!pack(l, PA0, false))
        return SGX535_FS_ERR_LIMIT;
    if (halves)
        return split(l, f, eq, op, dst_value, partial) && (!partial || masked(l, k->colormask))
                   ? SGX535_FS_OK
                   : SGX535_FS_ERR_LIMIT;
    /* CSEL1 is the factor of src1: the source, or the destination when swapped. */
    selector(f[swap ? 1 : 0], false, swap, &sel[0], &comp[0]);
    selector(f[swap ? 0 : 1], false, swap, &sel[1], &comp[1]);
    selector(f[swap ? 3 : 2], true, swap, &sel[2], &comp[2]);
    selector(f[swap ? 2 : 3], true, swap, &sel[3], &comp[3]);
    struct sgx535_use_instruction in =
        sgx535_fs_sop2(swap ? dst_value : PA0, swap ? PA0 : dst_value, sel, comp, op[0], op[1]);
    in.skipinv = 1, in.end = !partial, in.dst = partial ? PA0 : O0;
    if (!put(l, in))
        return SGX535_FS_ERR_LIMIT;
    return !partial || masked(l, k->colormask) ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT;
}

/* ---- logic ops ------------------------------------------------------------------------- */

static enum sgx535_fs_status logic(struct linker *l, const struct sgx535_fs_epilogue_key *k)
{
    /* RESULT = src1 op src2 per GL op, CLEAR to SET. The op: and, or, xor. The sources: s pa0 then
     * o0, d o0 then pa0, 1 c56's ones then o0, z zero then pa0. Then 1: src2 inverted, 2: ones and
     * pa0 inverted. Then 1: the result inverted by a second step. COPY and NOOP never get here. */
    static const char form[16][5] = {"az00", "as00", "as10", "",     "ad10", "",
                                     "xs00", "os00", "os01", "xs01", "a110", "os10",
                                     "a120", "od10", "as01", "o100"};
    static const uint8_t opcode[] = {
        ['a'] = SGX535_USE_AND, ['o'] = SGX535_USE_OR, ['x'] = SGX535_USE_XOR};
    bool partial = (k->colormask & 15u) != 15u;
    struct sgx535_use_operand src1, src2;
    const char *f;
    if (k->logic_op > SET || !form[k->logic_op][0])
        return refuse(l, "logic op");
    f = form[k->logic_op];
    if (!pack(l, PA0, false))
        return SGX535_FS_ERR_LIMIT;
    switch (f[1]) {
    case 's':
        src1 = PA0, src2 = O0;
        break;
    case 'd':
        src1 = O0, src2 = PA0;
        break;
    case '1':
        src1 = ONES, src2 = f[2] == '2' ? PA0 : O0;
        break;
    default:
        src1 = reg(SGX535_USE_C, SGX535_USE_C_ZERO), src2 = PA0;
        break;
    }
    if (f[3] == '1') {
        /* ~(s op d): op into pa0, then c56 & ~pa0 */
        if (!put(l, (struct sgx535_use_instruction){.opcode = opcode[(unsigned char)f[0]],
                                                    .skipinv = 1,
                                                    .dst = PA0,
                                                    .src = {none, src1, src2}}))
            return SGX535_FS_ERR_LIMIT;
        src1 = ONES, src2 = PA0;
        if (!put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_AND,
                                                    .skipinv = 1,
                                                    .end = !partial,
                                                    .invert = 1,
                                                    .dst = partial ? PA0 : O0,
                                                    .src = {none, src1, src2}}))
            return SGX535_FS_ERR_LIMIT;
    } else if (!put(l, (struct sgx535_use_instruction){.opcode = opcode[(unsigned char)f[0]],
                                                       .skipinv = 1,
                                                       .end = !partial,
                                                       .invert = f[2] != '0',
                                                       .dst = partial ? PA0 : O0,
                                                       .src = {none, src1, src2}}))
        return SGX535_FS_ERR_LIMIT;
    return !partial || masked(l, k->colormask) ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT;
}

/* ---- the colour write ------------------------------------------------------------------- */

/* A colour mask alone stays opaque: its sop2wm goes beside ISPB UPASSCTL
 * (docs/re/findings/fragment-state-and-textures.md#isp-state-and-epilogues). */
static bool translucent(const struct sgx535_fs_epilogue_key *k)
{
    return k->blend || k->logic;
}

static enum sgx535_fs_status colour(struct linker *l, const struct sgx535_fs_epilogue_key *k)
{
    /* UPASSCTL keeps the destination bytes whatever the program writes. The stencil punch-through
     * object is translucent, so its second phase is the masked write of mask 0, which leaves o0 as
     * the pass loaded it. */
    if (!l->out->colormask)
        return (k->stencil_pt ? pack(l, PA0, false) && masked(l, 0) : pack(l, O0, true))
                   ? SGX535_FS_OK
                   : SGX535_FS_ERR_LIMIT;
    if (k->logic)
        return logic(l, k);
    if (k->blend)
        return blend(l, k);
    if ((k->colormask & 15u) != 15u)
        return pack(l, PA0, false) && masked(l, k->colormask) ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT;
    return pack(l, O0, true) ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT;
}

/* ---- punch-through and depth output ------------------------------------------------- */

/* Phase 2 at the next even instruction (a nop between): the colour, which
 * phase 1 left packed in pa0. A core with phases has it
 * named by the program's first instruction, with temporaries of its own. */
static enum sgx535_fs_status second_phase(struct linker *l, const struct sgx535_fs_epilogue_key *k)
{
    struct sgx535_fs_variant *v = l->out;
    const uint32_t temps = v->temps;
    enum sgx535_fs_status status = SGX535_FS_OK;
    if ((v->instruction_count & 1u) &&
        !put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_NOP}))
        return SGX535_FS_ERR_LIMIT;
    v->phase2 = v->instruction_count;
    l->in_pa0 = true;
    if (!sgx_use_target[l->body->core].phases)
        return colour(l, k);
    if (!put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_PHASE,
                                                .wait = SGX535_USE_WAIT_LAST,
                                                .end = !v->colormask}))
        return SGX535_FS_ERR_LIMIT;
    memset(l->busy, 0, sizeof(l->busy));
    v->temps = 0;
    if (v->colormask)
        status = colour(l, k);
    const struct sgx535_use_instruction first = {.core = l->body->core,
                                                 .opcode = SGX535_USE_PHASE,
                                                 .immediate = v->phase2,
                                                 .temps = (uint8_t)v->temps,
                                                 .wait = SGX535_USE_WAIT_PIXEL};
    if (status == SGX535_FS_OK && sgx535_use_encode(&first, v->words) != SGX535_USE_OK)
        status = SGX535_FS_ERR_LIMIT;
    if (v->temps < temps)
        v->temps = temps;
    return status;
}

/* atst8 over pa0 under the short predicate PRED; the ISP state it feeds back is in S1 and S2. */
static bool atst8(struct linker *l, uint8_t pred, bool end, bool twosided,
                  struct sgx535_use_operand s1, struct sgx535_use_operand s2)
{
    return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_ATST8,
                                                  .pred = pred,
                                                  .end = end,
                                                  .twosided = twosided,
                                                  .dst = PA0,
                                                  .src = {PA0, s1, s2}});
}

/* discard: p1 = (kill == 0), and the feedback instruction runs only there;
 * the body may have tested p1 itself. *PRED becomes p1 in the short predicate field. */
static bool keep(struct linker *l, uint8_t *pred)
{
    const struct sgx535_fs_program *p = l->body;
    if (p->kill_pred)
        *pred = 2;
    if (p->kill == NO_REG)
        return true;
    *pred = 2;
    return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_TEST,
                                                  .skipinv = 1,
                                                  .alu = SGX535_USE_ALU_FSUB,
                                                  .test = SGX535_USE_TEST_EQ,
                                                  .pdst = 1,
                                                  .src = {none, reg(SGX535_USE_R, p->kill),
                                                          reg(SGX535_USE_C, SGX535_USE_C_ZERO)}});
}

/* The alpha test's verdict into p1 only: atst8 without feedback. F0 and F1 are the SA words of the
 * function and reference. */
static bool verdict(struct linker *l, uint8_t pred, int f0, int f1)
{
    return put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_ATST8,
                                                  .pred = pred,
                                                  .nofeedback = 1,
                                                  .pdsten = 1,
                                                  .pdst = 1,
                                                  .dst = PA0,
                                                  .src = {PA0, reg(SGX535_USE_SA, (uint32_t)f0),
                                                          reg(SGX535_USE_SA, (uint32_t)f1)}});
}

/* One phase, without pcoeff or ZABS. A failing pixel's pa0 takes o0, which holds the target in a
 * translucent pass, so the colour write stores the target back. */
static enum sgx535_fs_status alpha_translucent(struct linker *l,
                                               const struct sgx535_fs_epilogue_key *k)
{
    const int f0 = constant(l, SGX535_FS_FEEDBACK0), f1 = constant(l, SGX535_FS_FEEDBACK1);
    if (f0 < 0 || f1 < 0 || !pack(l, PA0, false) || !verdict(l, 0, f0, f1) ||
        !put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                                .pred = 6, /* !p1 */
                                                .skipinv = 1,
                                                .dst = PA0,
                                                .src = {none, O0, none}}))
        return SGX535_FS_ERR_LIMIT;
    l->out->pass_type = 1;
    l->in_pa0 = true;
    return colour(l, k);
}

/* BR or BA: SPECIAL, the flow category, opcode 0 or 1. */
static bool branch_word(const uint32_t *w)
{
    return w[1] >> 27 == 31u && (w[1] >> 20 & 3u) == 0 && (w[1] >> 6 & 7u) <= 1u;
}
/* Whether two adjacent branches are in different instruction pairs, the first at an odd index. */
static bool straddled_branches(const uint32_t *words, uint32_t count)
{
    for (uint32_t i = 1; i + 1 < count; i += 2)
        if (branch_word(&words[2u * i]) && branch_word(&words[2u * i + 2u]))
            return true;
    return false;
}

bool sgx535_fs_zabs_fits(const struct sgx535_fs_program *program)
{
    uint32_t reads = 0;
    for (uint32_t i = 0; i < program->iteration_count; i++)
        reads += program->iteration[i].texture;
    return sgx535_fs_issues_fit(program->iteration_count + 1u, reads);
}

/* The PA of the pixel's own depth, z of the position that the body iterates or this adds; NO_REG
 * without room for the issue. */
static uint8_t position_depth(struct sgx535_fs_variant *v, const struct sgx535_fs_program *p)
{
    for (uint32_t i = 0; i < p->iteration_count; i++)
        if (p->iteration[i].source == SGX535_FS_FROM_POSITION)
            return (uint8_t)(p->iteration[i].pa + 2u);
    if (!sgx535_fs_zabs_fits(p))
        return NO_REG;
    v->iteration[v->iteration_count++] = sgx535_fs_iterate(SGX535_FS_FROM_POSITION, v->primary);
    v->primary += 4u;
    return (uint8_t)(v->primary - 2u);
}

bool sgx535_fs_visibility(const struct sgx535_fs_program *program,
                          const struct sgx535_fs_epilogue_key *key)
{
    return key->alpha_test || program->kill != NO_REG || program->kill_pred ||
           program->writes_depth;
}

static enum sgx535_fs_status visibility(struct linker *l, const struct sgx535_fs_epilogue_key *k)
{
    const struct sgx535_fs_program *p = l->body;
    struct sgx535_fs_variant *v = l->out;
    const struct sgx_use_target *const target = &sgx_use_target[p->core];
    const uint32_t start = target->phases; /* behind the PHASE */
    int f0 = constant(l, SGX535_FS_FEEDBACK0), f1 = constant(l, SGX535_FS_FEEDBACK1);
    int f2 = k->two_face ? constant(l, SGX535_FS_FEEDBACK2) : 0;
    int f3 = k->two_face ? constant(l, SGX535_FS_FEEDBACK3) : 0;
    uint8_t pred = 0;
    int pair = 0; /* the first of two temporaries holding the face's words */
    if (f0 < 0 || f1 < 0 || f2 < 0 || f3 < 0)
        return SGX535_FS_ERR_LIMIT;
    if (p->writes_depth || (k->not_triangle && target->lines_feed_depth)) {
        /* depthf.end DEPTH, STATE0, STATE1; DEPTH, cut to 0..1 by the body (fs_nir.c cut_depth), a
         * temporary or PA */
        struct sgx535_use_operand depth = p->depth;
        if (!p->writes_depth) {
            const uint8_t z = position_depth(v, p);
            if (z == NO_REG) {
                v->reason = "iterations";
                return SGX535_FS_ERR_LIMIT;
            }
            depth = reg(SGX535_USE_PA, z);
        }
        /* the packs write pa0 before DEPTHF reads it */
        if (depth.mod || (depth.bank != SGX535_USE_R && depth.bank != SGX535_USE_PA) ||
            (depth.bank == SGX535_USE_PA && !depth.number)) {
            int t = scratch(l);
            struct sgx535_use_instruction copy = {.opcode =
                                                      depth.mod ? SGX535_USE_FMAX : SGX535_USE_MOV,
                                                  .skipinv = 1,
                                                  .writemask = depth.mod ? 0 : 1,
                                                  .dst = reg(SGX535_USE_R, (uint32_t)t),
                                                  .src = {none, depth, depth.mod ? depth : none}};
            if (t < 0 || !put(l, copy))
                return SGX535_FS_ERR_LIMIT;
            depth = reg(SGX535_USE_R, (uint32_t)t);
        }
        if (!keep(l, &pred) || !pack(l, PA0, false))
            return SGX535_FS_ERR_LIMIT;
        /* The alpha test's verdict goes to p1, not to the ISP: an atst8 without feedback
         * (under the keep predicate, so a discarded pixel stays false), then depthf
         * predicated on it. */
        if (k->alpha_test) {
            if (!verdict(l, pred, f0, f1))
                return SGX535_FS_ERR_LIMIT;
            pred = 2;
        }
        /* Pass type 5 is the only depth-output type, blended or not: the blend, logic op or
         * mask runs in the colour phase. A false
         * predicate on depthf kills the pixel, as on atst8. */
        v->pass_type = 5;
        if (!put(l, (struct sgx535_use_instruction){.opcode = SGX535_USE_DEPTHF,
                                                    .pred = pred,
                                                    .end = 1,
                                                    .twosided = k->two_sided,
                                                    .src = {depth, reg(SGX535_USE_SA, (uint32_t)f0),
                                                            reg(SGX535_USE_SA, (uint32_t)f1)}}))
            return SGX535_FS_ERR_LIMIT;
        return second_phase(l, k);
    }
    /* Pass type 4: ZABS iterated last, pcoeff first in the program. Unless zabs_packed, pcoeff reads
     * the coefficients A, B, C at ZABS..ZABS+2 by role: src1 is the PA after A
     * and src0 the one before it, so some PA must
     * precede ZABS. The issues land one after another from pa0 and ZABS takes
     * the next PA, odd or even: a program with no iterated input gets a POSITION issue
     * first, a gl_FragCoord program's layout. */
    if (!sgx535_fs_zabs_fits(p)) {
        v->reason = "iterations";
        return SGX535_FS_ERR_LIMIT;
    }
    {
        uint32_t zabs;
        if (!v->primary) {
            v->iteration[v->iteration_count++] = sgx535_fs_iterate(SGX535_FS_FROM_POSITION, 0);
            v->primary = 4u;
        }
        zabs = v->primary;
        v->iteration[v->iteration_count++] = sgx535_fs_iterate(SGX535_FS_FROM_ZABS, zabs);
        v->primary = zabs + (target->zabs_packed ? 3u : 4u);
        /* pcoeff shifts the body by one, so two branches in different pairs could come to share
         * one; a nop after it keeps the body's parity */
        const uint32_t shift = 1u + straddled_branches(v->words, v->instruction_count);
        memmove(&v->words[2u * (start + shift)], &v->words[2u * start],
                2u * (v->instruction_count - start) * sizeof(uint32_t));
        v->instruction_count += shift;
        if (shift == 2u &&
            sgx535_use_encode(
                &(struct sgx535_use_instruction){.core = l->body->core, .opcode = SGX535_USE_NOP},
                &v->words[2u * (start + 1u)]) != SGX535_USE_OK)
            return SGX535_FS_ERR_LIMIT;
        if (sgx535_use_encode(
                &(struct sgx535_use_instruction){
                    .core = l->body->core,
                    .opcode = SGX535_USE_PCOEFF,
                    .src = {reg(SGX535_USE_PA, zabs - !target->zabs_packed),
                            reg(SGX535_USE_PA, zabs + 1u), reg(SGX535_USE_SA, (uint32_t)f1)}},
                &v->words[2u * start]) != SGX535_USE_OK)
            return SGX535_FS_ERR_LIMIT;
    }
    if (!keep(l, &pred) || !pack(l, PA0, false))
        return SGX535_FS_ERR_LIMIT;
    /* p0 is the face ISPA describes: g16 bit 0 clear, a clockwise triangle in the window, whichever
     * of them GL calls front. It takes FEEDBACK0 and 1, the other face FEEDBACK2 and 3. */
    if (k->two_face) {
        const int words[4] = {f0, f1, f2, f3};
        pair = sgx535_fs_temps(l->busy, SGX535_FS_TEMPS, &v->temps, 2);
        if (pair < 0 || !put(l, (struct sgx535_use_instruction){
                                    .opcode = SGX535_USE_TEST,
                                    .skipinv = 1,
                                    .alu = SGX535_USE_ALU_AND,
                                    .test = SGX535_USE_TEST_EQ,
                                    .pdst = 0,
                                    .src = {none, reg(SGX535_USE_G, SGX535_USE_G_FACING),
                                            reg(SGX535_USE_IMM, 1)}}))
            return SGX535_FS_ERR_LIMIT;
        for (unsigned i = 0; i < 4; i++)
            if (!put(l, (struct sgx535_use_instruction){
                            .opcode = SGX535_USE_MOV,
                            .pred = i < 2 ? 1 : 5, /* p0, !p0 */
                            .skipinv = 1,
                            .dst = reg(SGX535_USE_R, (uint32_t)pair + (i & 1u)),
                            .src = {none, reg(SGX535_USE_SA, (uint32_t)words[i]), none}}))
                return SGX535_FS_ERR_LIMIT;
    }
    /* pcoeff and atst8 are kept apart: a move between */
    if (v->instruction_count == start + 1u &&
        !put(l, (struct sgx535_use_instruction){
                    .opcode = SGX535_USE_MOV, .skipinv = 1, .dst = PA0, .src = {none, PA0, none}}))
        return SGX535_FS_ERR_LIMIT;
    /* A stencil punch-through object that writes no colour is translucent: its second phase
     * leaves o0 as the pass loaded it. */
    v->pass_type = translucent(k) || (k->stencil_pt && !v->colormask) ? 2 : 4;
    /* Without the two-sided option both faces take the first one's operation from the words, with it
     * each its own; measured for a pixel that passes. The stencil punch-through has the option on
     * every draw, a program's own test where the faces differ. */
    if (k->two_face ? !atst8(l, 0, true, true, reg(SGX535_USE_R, (uint32_t)pair),
                             reg(SGX535_USE_R, (uint32_t)pair + 1u))
                    : !atst8(l, pred, true, k->two_sided, reg(SGX535_USE_SA, (uint32_t)f0),
                             reg(SGX535_USE_SA, (uint32_t)f1)))
        return SGX535_FS_ERR_LIMIT;
    return second_phase(l, k);
}

bool sgx535_fs_epilogue_no_color(const struct sgx535_fs_epilogue_key *k)
{
    bool zero_one = k->blend && k->rgb_src == SGX535_FS_ZERO && k->rgb_dst == SGX535_FS_ONE &&
                    k->alpha_src == SGX535_FS_ZERO && k->alpha_dst == SGX535_FS_ONE &&
                    k->rgb_eq == SGX535_FS_EQ_ADD && k->alpha_eq == SGX535_FS_EQ_ADD;
    return !(k->colormask & 15u) || (k->logic && k->logic_op == NOOP) || zero_one;
}
bool sgx535_fs_alpha_dead(const struct sgx535_fs_epilogue_key *k)
{
    /* the factors of the colour channels that take the source's alpha */
    const uint32_t reads = 1u << SGX535_FS_SRC_ALPHA | 1u << SGX535_FS_ONE_MINUS_SRC_ALPHA |
                           1u << SGX535_FS_SRC_ALPHA_SATURATE;
    return !k->alpha_test && !k->logic && !k->stencil_pt &&
           !(k->blend && (reads >> k->rgb_src & 1u || reads >> k->rgb_dst & 1u)) &&
           (k->target == SGX535_FS_TARGET_RGB8 || !(k->colormask & 8u));
}

static bool opaque_blend(const struct sgx535_fs_epilogue_key *k)
{
    return k->rgb_src == SGX535_FS_ONE && k->rgb_dst == SGX535_FS_ZERO &&
           k->alpha_src == SGX535_FS_ONE && k->alpha_dst == SGX535_FS_ZERO &&
           k->rgb_eq == SGX535_FS_EQ_ADD && k->alpha_eq == SGX535_FS_EQ_ADD;
}

static uint32_t blocks(const struct sgx_use_target *target, uint32_t n)
{
    return sgx_use_task_blocks(n, target->temps_granule, target->temps_room);
}
/* The temporaries that OUT's task declares, which has BODY and needs OUT's: the number at which the
 * pixels of a block wait least for each other's registers, among the next few that keep the blocks
 * (docs/hardware/shaders.md#declared-temporaries). */
static uint32_t declared_temps(const struct sgx535_fs_program *body,
                               const struct sgx535_fs_variant *out)
{
    enum { BANKS = 16, WINDOW = 8 };
    const struct sgx_use_target *target = &sgx_use_target[body->core];
    const uint32_t unit = target->temps_unit, first = (out->temps + unit - 1u) & ~(unit - 1u);
    uint32_t best = first, least = UINT32_MAX;
    bool wait = target->sixteens_wait;
    for (unsigned k = 0; k < BANKS; k++)
        wait |= body->distance[k] != 0;
    if (!first || body->per_instance || !wait) /* pixels in turn never do */
        return first;
    for (uint32_t n = first; n < first + WINDOW && n <= SGX535_FS_TEMPS; n += unit) {
        /* in cycles of a block; at a multiple of 16 every instruction may wait for four */
        uint32_t waits = n % BANKS ? 0 : out->instruction_count * 4u;
        if (first % BANKS && blocks(target, n) != blocks(target, first))
            break;
        for (unsigned pixel = 0; pixel < 4u; pixel++)
            waits += body->distance[pixel * n % BANKS];
        if (waits < least)
            least = waits, best = n;
    }
    return best;
}

enum sgx535_fs_status sgx535_fs_link(const struct sgx535_fs_program *body,
                                     const struct sgx535_fs_epilogue_key *key,
                                     struct sgx535_fs_variant *out)
{
    struct linker l;
    struct sgx535_fs_epilogue_key k;
    enum sgx535_fs_status status;
    bool visible, quiet, translucent_test;
    if (!body || !key || !out || body->instruction_count > SGX535_FS_MAX_WORDS / 2u)
        return SGX535_FS_ERR_ARGUMENT;
    k = *key;
    if (POULSBACK_SELFCHECK &&
        (k.target > SGX535_FS_TARGET_RGB8 || k.colormask > 15u || k.blend > 1 || k.logic > 1 ||
         k.alpha_test > 1 || k.rounding > SGX535_FS_ROUND_TERMS || k.keep_tag > 1 ||
         k.stencil_pt > 1 || k.two_face > 1 || k.two_sided > 1 || k.alpha_translucent > 1 ||
         k.not_triangle > 1))
        return SGX535_FS_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->core = body->core;
    memcpy(out->words, body->words, 2u * body->instruction_count * sizeof(uint32_t));
    out->instruction_count = body->instruction_count;
    out->temps = body->temps;
    out->primary = body->primary;
    out->iteration_count = body->iteration_count;
    memcpy(out->iteration, body->iteration, body->iteration_count * sizeof(body->iteration[0]));
    out->constant_count = body->constant_count;
    out->colormask = k.colormask;
    memcpy(out->constant, body->constant, body->constant_count * sizeof(body->constant[0]));
    l = (struct linker){out, body, {false}, false};
    for (unsigned c = 0; c < 4; c++)
        if (body->color[c].bank == SGX535_USE_R)
            l.busy[body->color[c].number] = true;
    for (unsigned t = 0; t < SGX535_FS_TEMPS; t++)
        l.busy[t] |= body->color_temps >> t & 1u;
    if (body->writes_depth && body->depth.bank == SGX535_USE_R)
        l.busy[body->depth.number] = true;
    if (body->kill != NO_REG)
        l.busy[body->kill] = true;
    if (body->fog && body->fog_src.bank == SGX535_USE_R)
        l.busy[body->fog_src.number] = true;
    if (k.logic && k.logic_op == COPY)
        k.logic = 0;
    if (k.blend && opaque_blend(&k))
        k.blend = 0;
    visible = sgx535_fs_visibility(body, &k);
    /* A body with a visibility path is the stencil workaround already. */
    if (visible || sgx_use_target[body->core].mask_holds_stencil)
        k.stencil_pt = 0;
    k.two_face &= k.stencil_pt;
    k.two_sided |= k.stencil_pt;
    out->stencil_pt = k.stencil_pt;
    out->two_face = k.two_face;
    visible = visible || k.stencil_pt;
    if (body->outer_guard && visible) {
        out->reason = "a second phase behind a guard round per-pixel loops";
        return SGX535_FS_ERR_UNSUPPORTED;
    }
    translucent_test = k.alpha_translucent && k.alpha_test && body->kill == NO_REG &&
                       !body->kill_pred && !body->writes_depth && !k.blend && !k.logic &&
                       !k.stencil_pt && !k.keep_tag;
    quiet = sgx535_fs_epilogue_no_color(&k);
    if (quiet) {
        out->colormask = 0;
        /* translucent_test: no depth, stencil or query, so a test without colour does nothing */
        if ((!visible || translucent_test) && !k.keep_tag) {
            out->no_color = 1;
            out->instruction_count = 0;
            return SGX535_FS_OK;
        }
    }
    if (translucent_test && !sgx_use_target[body->core].verdict_with_depth) {
        status = alpha_translucent(&l, &k);
    } else if (visible) {
        /* SOPWM reads the blend colour from SA 0-63 only, the visibility test its words from SA
         * 0-127, so the blend colour takes its word first. */
        if (out->colormask && !k.logic && k.blend && reads_blend_color(&k) &&
            constant(&l, SGX535_FS_BLEND_COLOR) < 0)
            return SGX535_FS_ERR_LIMIT;
        status = visibility(&l, &k);
    } else if (quiet && k.keep_tag) {
        /* A query does not count a NO_TAG_WRITE object, so an opaque one that writes nothing keeps
         * its tag (docs/internals/compiler/fragment.md#suppressed-colour-and-occlusion-queries).
         * colour() would store all of o0. */
        out->pass_type = 0;
        status = pack(&l, PA0, false) && masked(&l, 0) ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT;
    } else {
        out->pass_type = translucent(&k) ? 1 : 0;
        status = colour(&l, &k);
    }
    out->punchthrough = out->phase2 != 0;
    out->per_instance = body->per_instance;
    out->temps = declared_temps(body, out);
    if (status == SGX535_FS_OK &&
        out->primary > sgx_use_target[body->core].attributes[out->constant_count > 64u]) {
        out->reason = "primary attributes";
        return SGX535_FS_ERR_LIMIT;
    }
    return status;
}

void sgx535_fs_feedback_words(const struct sgx535_fs_feedback *f, uint32_t w[2])
{
    /* Each value's low bit AT in STATE1:STATE0 and its width in BITS. */
    const uint8_t value[] = {
        f->depth_func,   !f->depth_write, f->stencil_zpass, f->stencil_zfail,     f->stencil_fail,
        f->stencil_func, f->stencil_ref,  f->stencil_mask,  f->back_zpass,        f->back_zfail,
        f->back_fail,    f->back_func,    f->alpha_func,    f->stencil_writemask, f->alpha_ref};
    static const uint8_t at[] = {0, 3, 4, 7, 10, 13, 16, 24, 32, 35, 38, 41, 45, 48, 56};
    static const uint8_t bits[] = {3, 1, 3, 3, 3, 3, 8, 8, 3, 3, 3, 3, 3, 8, 8};
    uint64_t both = 0;
    for (unsigned i = 0; i < sizeof(value); i++)
        both |= (uint64_t)(value[i] & ((1u << bits[i]) - 1u)) << at[i];
    w[0] = (uint32_t)both, w[1] = (uint32_t)(both >> 32);
}
