// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_use_encode.h"
#include "sgx535_limm_fields.h"
#include <stdbool.h>
#include <string.h>

/* Opcodes in word 1 bits 31:27. */
enum {
    OP_FARITH = 0,
    OP_FSCALAR = 1,
    OP_FDP = 2,
    OP_FMINMAX = 3,
    OP_FGRADIENT = 4,
    OP_MOVC = 5,
    OP_FARITH16 = 6,
};
enum { OP_PCK = 8, OP_TEST = 9, OP_ANDOR = 10, OP_XOR = 11, OP_SOP2 = 16, OP_SOPWM = 18 };
enum { OP_IMAE = 21, OP_SMP = 28, OP_LD = 29, OP_ST = 30, OP_SPECIAL = 31 };
const struct sgx_use_target sgx_use_target[SGX_USE_CORES] = {
    [SGX_USE_SGX535] = {.pc_mask = 0xfffu,
                        .drcs = 4,
                        .sampler_words = 3,
                        .pipes = 2,
                        .cache_bypass = 19,
                        .attributes = {128, 128},
                        .temps_unit = 1,
                        .temps_granule = SGX535_TEMPS_GRANULE,
                        .temps_room = SGX535_TEMPS_ROOM},
    [SGX_USE_SGX545] = {.pc_mask = 0x3ffffu,
                        .drcs = 2,
                        .sampler_words = 4,
                        .pipes = 4,
                        .cache_bypass = 1,
                        .float_steps = true,
                        .sample_zero = true,
                        .phases = true,
                        .attributes = {96, 80},
                        .temps_unit = 4,
                        .temps_granule = 16,
                        .temps_room = 96,
                        .sixteens_wait = true,
                        .stores_bypass = true,
                        .late_sources = true,
                        .level_register = true,
                        .verdict_with_depth = true,
                        .point_reads_in_use = true,
                        .flat_colours = true,
                        .lines_feed_depth = true,
                        .mask_holds_stencil = true,
                        .distances_sized = true,
                        .zabs_packed = true},
};
#define F(field, shift) ((uint32_t)in->field << (shift))
#define W1_OP(op) ((uint32_t)(op) << 27)
#define W1_RCNTSEL (UINT32_C(1) << 21)

struct field {
    uint32_t number, bank, ext;
};

static bool reg_number(const struct sgx535_use_operand *o, uint32_t *number)
{
    switch (o->bank) {
    case SGX535_USE_R:
        *number = o->number;
        return o->number < SGX535_USE_TEMPS;
    case SGX535_USE_O:
    case SGX535_USE_PA:
    case SGX535_USE_SA:
    case SGX535_USE_IMM:
        *number = o->number;
        return o->number < 128u;
    case SGX535_USE_C:
        *number = o->number;
        return o->number < 64u;
    case SGX535_USE_G:
        *number = 0x40u | o->number;
        return o->number < 64u;
    case SGX535_USE_I:
        *number = o->number;
        return o->number < 4u;
    }
    return false;
}

/* src1 and src2: word 0 S1BANK 31:30 and S2BANK 29:28, with S1BEXT and S2BEXT. */
static bool source(const struct sgx535_use_operand *o, struct field *f)
{
    static const uint8_t bank[] = {[SGX535_USE_R] = 0,   [SGX535_USE_O] = 1, [SGX535_USE_PA] = 2,
                                   [SGX535_USE_SA] = 3,  [SGX535_USE_C] = 1, [SGX535_USE_G] = 1,
                                   [SGX535_USE_IMM] = 2, [SGX535_USE_I] = 3};
    if (o->bank > SGX535_USE_I || !reg_number(o, &f->number))
        return false;
    f->bank = bank[o->bank];
    f->ext = o->bank >= SGX535_USE_C;
    return true;
}

/* The destination bank, 1:0, with its extension bit: r, o and pa are standard; sa, special and i
 * extended. */
static bool destination(const struct sgx535_use_operand *o, struct field *f)
{
    if (o->mod || !reg_number(o, &f->number))
        return false;
    switch (o->bank) {
    case SGX535_USE_R:
    case SGX535_USE_O:
    case SGX535_USE_PA:
        f->bank = o->bank, f->ext = 0;
        return true;
    case SGX535_USE_SA:
        f->bank = 0, f->ext = 1;
        return true;
    case SGX535_USE_C:
    case SGX535_USE_G:
        f->bank = 1, f->ext = 1;
        return true;
    case SGX535_USE_I:
        f->bank = 3, f->ext = 1;
        return true;
    }
    return false;
}

/* S0BANK 2: r or pa; with its extension o or sa. */
static bool source0(const struct sgx535_use_operand *o, struct field *f, bool extended)
{
    if (!reg_number(o, &f->number))
        return false;
    switch (o->bank) {
    case SGX535_USE_R:
        f->bank = 0, f->ext = 0;
        return true;
    case SGX535_USE_PA:
        f->bank = 1, f->ext = 0;
        return true;
    case SGX535_USE_O:
        f->bank = 0, f->ext = 1;
        return extended;
    case SGX535_USE_SA:
        f->bank = 1, f->ext = 1;
        return extended;
    }
    return false;
}

static uint32_t low(const struct field *d, const struct field *s1, const struct field *s2)
{
    return s1->bank << 30 | s2->bank << 28 | d->number << 21 | s1->number << 7 | s2->number;
}
static uint32_t high(const struct field *d, const struct field *s1, const struct field *s2)
{
    return d->bank | d->ext << 19 | s1->ext << 17 | s2->ext << 16;
}

static bool flags_ok(const struct sgx535_use_instruction *in, unsigned pred_max)
{
    return in->pred <= pred_max && in->skipinv <= 1 && in->syncs <= 1 && in->nosched <= 1 &&
           in->end <= 1 && in->repeat <= 16 && in->scale <= 1 && in->src[0].mod <= 3 &&
           in->src[1].mod <= 3 && in->src[2].mod <= 3 && in->writemask <= 15 &&
           !(in->writemask && in->repeat > 1);
}
/* Bits 15:12 are a repeat count when the count select is set, else a write mask. */
static uint32_t repeat_count(const struct sgx535_use_instruction *in)
{
    if (in->writemask)
        return (uint32_t)in->writemask << 12;
    return W1_RCNTSEL | (uint32_t)(in->repeat ? in->repeat - 1u : 0u) << 12;
}
/* NOSCHED is bit 11 in the float and MOVC words and bit 22 in PCKUNPCK's, whose bit 11 is SRCF's
 * MSB. */
static uint32_t flag_bits(const struct sgx535_use_instruction *in, unsigned nosched)
{
    return F(pred, 24) | F(skipinv, 23) | F(syncs, 20) | F(end, 18) |
           (uint32_t)in->nosched << nosched;
}

static const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0};
static bool unused(const struct sgx535_use_operand *o)
{
    return o->bank == none.bank && !o->number && !o->mod;
}
/* The sources of an instruction whose sources take no modifier. Without S0 it has no src0. */
static bool plain_sources(const struct sgx535_use_instruction *in, struct field *s0,
                          struct field *s1, struct field *s2)
{
    return !(in->src[0].mod | in->src[1].mod | in->src[2].mod) &&
           (s0 ? source0(&in->src[0], s0, true) : unused(&in->src[0])) && source(&in->src[1], s1) &&
           source(&in->src[2], s2);
}

static bool r_or_pa(const struct sgx535_use_operand *o)
{
    return o->bank == SGX535_USE_R || o->bank == SGX535_USE_PA;
}
static bool same(const struct sgx535_use_operand *a, const struct sgx535_use_operand *b)
{
    return a->bank == b->bank && a->number == b->number && a->mod == b->mod;
}
/* FMIN and FMAX of src1 and src2 on a core with float steps, whose opcode 3 is
 * min(max(s0, s1), s2) and max(min(s0, s2), s1). The minimum takes s0 = s1. The maximum takes for
 * s0 the register of s2, or its magnitude under a negation, so that s0 >= s2. A hardware constant
 * against itself, as in a copy with a modifier, takes any s0; an SA word may hold a NaN, for which
 * that s0 would be the result. */
static bool clamp_sources(struct sgx535_use_instruction *in)
{
    const bool min = in->opcode == SGX535_USE_FMIN;
    struct sgx535_use_operand *bounded = &in->src[min ? 1 : 2], *other = &in->src[min ? 2 : 1];
    const uint8_t refused = min ? SGX535_USE_NEG : 0;
    if (!r_or_pa(bounded) || bounded->mod & refused) {
        const struct sgx535_use_operand swapped = *bounded;
        *bounded = *other, *other = swapped;
    }
    if (r_or_pa(bounded) && !(bounded->mod & refused)) {
        in->src[0] = *bounded;
        if (in->src[0].mod & SGX535_USE_NEG)
            in->src[0].mod = SGX535_USE_ABS;
        return true;
    }
    return same(bounded, other) && bounded->bank == SGX535_USE_C;
}
/* The same operation as a core with float steps has it: bits 13:12 count and bit 21 steps every
 * source, where FMAD16 has other fields and so takes one iteration. src0 has no NEG, which a
 * product takes on src1 as well. */
static enum sgx535_use_status float_steps(struct sgx535_use_instruction *in, uint32_t *w1)
{
    const bool half = in->opcode == SGX535_USE_FMAD16;
    if (in->writemask || in->repeat > (half ? 1u : 4u) || (half && in->end) ||
        (in->opcode == SGX535_USE_FDP && in->repeat < 3))
        return SGX535_USE_ERR_UNSUPPORTED;
    *w1 = half ? 0u : repeat_count(in);
    if (in->opcode == SGX535_USE_FMIN || in->opcode == SGX535_USE_FMAX)
        return clamp_sources(in) ? SGX535_USE_OK : SGX535_USE_ERR_UNSUPPORTED;
    if (in->src[0].mod & SGX535_USE_NEG) {
        in->src[0].mod ^= SGX535_USE_NEG;
        in->src[1].mod ^= SGX535_USE_NEG;
    }
    return SGX535_USE_OK;
}

static enum sgx535_use_status farith(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    const bool steps = sgx_use_target[in->core].float_steps;
    struct sgx535_use_instruction stepped;
    struct field d, s0 = {0, 0, 0}, s1, s2 = {0, 0, 0};
    unsigned op, op2, sources;
    uint32_t count = repeat_count(in);
    switch (in->opcode) {
    case SGX535_USE_FMAD:
        op = OP_FARITH, op2 = 0, sources = 3;
        break;
    case SGX535_USE_FMAD16: /* laid out as FMAD; word 1 bit 22 stays 0 */
        op = OP_FARITH16, op2 = 0, sources = 3;
        break;
    case SGX535_USE_FFRC:
        op = OP_FARITH, op2 = 3, sources = 2;
        break;
    case SGX535_USE_FMIN:
    case SGX535_USE_FMAX:
        op = OP_FMINMAX, op2 = in->opcode == SGX535_USE_FMAX, sources = 2;
        break;
    case SGX535_USE_FDSX:
    case SGX535_USE_FDSY:
        op = OP_FGRADIENT, op2 = in->opcode == SGX535_USE_FDSY, sources = 2;
        break;
    case SGX535_USE_FDP:
        op = OP_FDP, op2 = 0, sources = 2;
        break;
    default: /* FRCP, FRSQ, FLOG, FEXP */
        op = OP_FSCALAR, op2 = (unsigned)(in->opcode - SGX535_USE_FRCP), sources = 1;
        break;
    }
    if (steps && op != OP_FSCALAR) {
        enum sgx535_use_status status;
        if (sources == 2 && !unused(&in->src[0]))
            return SGX535_USE_ERR_UNSUPPORTED;
        stepped = *in;
        status = float_steps(&stepped, &count);
        if (status != SGX535_USE_OK)
            return status;
        in = &stepped;
        if (op == OP_FMINMAX)
            op2 ^= 1u, sources = 3;
    }
    if (!flags_ok(in, 6) || !destination(&in->dst, &d) || !source(&in->src[1], &s1))
        return SGX535_USE_ERR_RANGE;
    if (sources == 3) {
        /* Word 1 bit 18 is END here, so src0 has no bank extension. */
        if (!source0(&in->src[0], &s0, false))
            return SGX535_USE_ERR_RANGE;
    } else if (!unused(&in->src[0]))
        return SGX535_USE_ERR_UNSUPPORTED;
    if (sources >= 2) {
        if (!source(&in->src[2], &s2))
            return SGX535_USE_ERR_RANGE;
    } else if (!unused(&in->src[2]))
        return SGX535_USE_ERR_UNSUPPORTED;
    /* FDOTPRODUCT's word 1 bit 19 is UPDATEI1, not DBEXT. */
    if (op == OP_FDP && d.ext)
        return SGX535_USE_ERR_UNSUPPORTED;
    if (op == OP_FGRADIENT &&
        (in->src[1].bank != in->src[2].bank || in->src[1].number != in->src[2].number ||
         (in->src[1].bank != SGX535_USE_R && in->src[1].bank != SGX535_USE_PA)))
        return SGX535_USE_ERR_UNSUPPORTED;
    w[0] = low(&d, &s1, &s2) | s0.number << 14;
    /* bits 14-17 hold src0 in other forms, the clip enable and the plane in FDP */
    if (in->clip_plane)
        w[0] |= UINT32_C(1) << 14 | (uint32_t)(in->clip_plane - 1u) << 15;
    w[1] = W1_OP(op) | flag_bits(in, 11) | count | high(&d, &s1, &s2) | (uint32_t)op2 << 9 |
           (uint32_t)in->src[1].mod << 5 | (uint32_t)in->src[2].mod << 3;
    if (sources == 3) /* with steps bit 7 is ABS and bit 8 a step */
        w[1] |= (uint32_t)in->src[0].mod >> steps << 7 | s0.bank << 2;
    return SGX535_USE_OK;
}

/* MOVC's conditions: a NaN meets NE alone and a denormal counts as zero (measured on GMA 500 and
 * GMA 600). MOV is the unconditional one, whose src2 is the immediate #0. */
static enum sgx535_use_status mov(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    /* CCEXT 22, CC 7 */
    static const uint32_t cond[] = {[SGX535_USE_TEST_EQ] = 0,
                                    [SGX535_USE_TEST_NE] = 1u << 7,
                                    [SGX535_USE_TEST_LT] = 1u << 22,
                                    [SGX535_USE_TEST_GE] = 1u << 22 | 1u << 7};
    const bool conditional = in->opcode == SGX535_USE_MOVC;
    struct field d, s0 = {0, 0, 0}, s1, s2 = {0, 2, 1};
    if (!flags_ok(in, 6) || in->syncs || in->src[1].mod || !destination(&in->dst, &d) ||
        !source(&in->src[1], &s1))
        return SGX535_USE_ERR_RANGE;
    if (!conditional && (!unused(&in->src[0]) || !unused(&in->src[2])))
        return SGX535_USE_ERR_UNSUPPORTED;
    if (conditional && (in->src[0].mod || in->src[2].mod || in->test > SGX535_USE_TEST_NE ||
                        in->test == SGX535_USE_TEST_GT || in->test == SGX535_USE_TEST_LE ||
                        !source0(&in->src[0], &s0, false) || !source(&in->src[2], &s2)))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2) | s0.number << 14;
    w[1] = W1_OP(OP_MOVC) | flag_bits(in, 11) | repeat_count(in) | high(&d, &s1, &s2) |
           s0.bank << 2 | (conditional ? UINT32_C(4) << 8 | cond[in->test] : 0u);
    return SGX535_USE_OK;
}

static enum sgx535_use_status limm(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    if (!flags_ok(in, 0) || in->syncs || in->repeat > 1 || in->writemask || in->scale ||
        (in->dst.bank != SGX535_USE_R && in->dst.bank != SGX535_USE_O) || in->dst.mod ||
        in->dst.number >= (in->dst.bank == SGX535_USE_R ? SGX535_USE_TEMPS : 128u))
        return SGX535_USE_ERR_RANGE;
    if (!unused(&in->src[0]) || !unused(&in->src[1]) || !unused(&in->src[2]))
        return SGX535_USE_ERR_UNSUPPORTED;
    sgx535_limm_compose_flags(in->dst.bank, in->dst.number, in->immediate, in->end, in->skipinv,
                              in->nosched, w);
    return SGX535_USE_OK;
}

/* With no writeback dst is the c0 sink. TEST has no NOSCHED: word 1 bit 22 is the saturation of its
 * 8-bit integer operations. */
static enum sgx535_use_status test(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    static const uint8_t alu[][2] = {
        [SGX535_USE_ALU_FADD] = {0, 0},  [SGX535_USE_ALU_FSUB] = {0, 14},
        [SGX535_USE_ALU_FMUL] = {0, 13}, [SGX535_USE_ALU_FMIN] = {0, 9},
        [SGX535_USE_ALU_FMAX] = {0, 10}, [SGX535_USE_ALU_AND] = {3, 0},
        [SGX535_USE_ALU_OR] = {3, 1},    [SGX535_USE_ALU_XOR] = {3, 2}};
    /* STST 11:10, ZTST 9:8, CRCOMB_AND 7 */
    static const uint16_t cond[] = {[SGX535_USE_TEST_GT] = 2u << 10 | 2u << 8 | 1u << 7,
                                    [SGX535_USE_TEST_GE] = 2u << 10 | 1u << 8,
                                    [SGX535_USE_TEST_EQ] = 0u << 10 | 1u << 8 | 1u << 7,
                                    [SGX535_USE_TEST_LT] = 1u << 10 | 2u << 8 | 1u << 7,
                                    [SGX535_USE_TEST_LE] = 1u << 10 | 1u << 8,
                                    [SGX535_USE_TEST_NE] = 0u << 10 | 2u << 8 | 1u << 7};
    struct field d = {0, 1, 1}, s1, s2;
    if (!flags_ok(in, 6) || in->end || in->syncs || in->nosched || in->repeat > 1 || in->test > 5 ||
        in->alu > SGX535_USE_ALU_XOR || in->pdst > 3 || in->writeback > 1 ||
        !plain_sources(in, NULL, &s1, &s2))
        return SGX535_USE_ERR_RANGE;
    if (in->writeback ? !destination(&in->dst, &d) : !unused(&in->dst))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2) | F(writeback, 20) | (uint32_t)alu[in->alu][0] << 18 |
           (uint32_t)alu[in->alu][1] << 14;
    w[1] = W1_OP(OP_TEST) | F(pred, 24) | F(skipinv, 23) | high(&d, &s1, &s2) | UINT32_C(1) << 12 |
           cond[in->test] | F(pdst, 2);
    return SGX535_USE_OK;
}

/* An F16 destination's mask can be 0x3, 0xc or 0xf; only 0xf, whose halves come from src1 then
 * src2, is witnessed. */
static enum sgx535_use_status pack(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d, s1, s2 = {0, 2, 1};
    uint32_t srcf = 6u, dstf = 0u, mask = in->mask, lanes = 0u;
    if (!flags_ok(in, 6) || in->syncs || in->src[1].mod || in->src[2].mod ||
        !destination(&in->dst, &d) || !source(&in->src[1], &s1) || !unused(&in->src[0]))
        return SGX535_USE_ERR_RANGE;
    if (in->opcode == SGX535_USE_UNPCKF32U8) {
        if (in->mask > 3 || !unused(&in->src[2]) ||
            (in->format != 0 && in->format != 1 && in->format != 3 && in->format != 4 &&
             in->format != 5))
            return SGX535_USE_ERR_RANGE;
        srcf = in->format, dstf = 6u, mask = 15u, lanes = (uint32_t)in->mask << 16;
    } else if (in->opcode == SGX535_USE_UNPCKF16U8) {
        if (in->mask != 15u || in->lane1 > 3u || in->lane2 > 3u || !source(&in->src[2], &s2))
            return SGX535_USE_ERR_RANGE;
        srcf = 0u, dstf = 5u, lanes = (uint32_t)in->lane1 << 16 | (uint32_t)in->lane2 << 14;
    } else if (in->opcode == SGX535_USE_PCKU16F32) {
        if (in->mask != 3u || !unused(&in->src[2]))
            return SGX535_USE_ERR_RANGE;
        dstf = 3u;
    } else {
        /* Three-byte masks have no established meaning. */
        if (!in->mask || in->mask > 15 || in->mask == 7 || in->mask == 11 || in->mask == 13 ||
            in->mask == 14 || !source(&in->src[2], &s2))
            return SGX535_USE_ERR_RANGE;
        if (in->opcode == SGX535_USE_PCKU8F16) {
            if ((in->lane1 != 0u && in->lane1 != 2u) || (in->lane2 != 0u && in->lane2 != 2u))
                return SGX535_USE_ERR_RANGE;
            srcf = 5u, lanes = (uint32_t)in->lane1 << 16 | (uint32_t)in->lane2 << 14;
        }
    }
    w[0] = low(&d, &s1, &s2) | F(scale, 18) | lanes;
    w[1] = W1_OP(OP_PCK) | flag_bits(in, 22) | repeat_count(in) | high(&d, &s1, &s2) | srcf << 9 |
           dstf << 6 | mask << 2;
    return SGX535_USE_OK;
}

/* Write mask 1 with RCNTSEL clear: one destination run. */
static enum sgx535_use_status smp(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    const struct sgx_use_target *const target = &sgx_use_target[in->core];
    struct field s0, s1, s2;
    if (!flags_ok(in, 6) || in->end || in->repeat > 1 || in->cdim > 2 || in->lodm > 3 ||
        in->drc >= target->drcs || in->dst.mod ||
        (in->dst.bank != SGX535_USE_R && in->dst.bank != SGX535_USE_PA) ||
        in->dst.number >= (in->dst.bank == SGX535_USE_R ? SGX535_USE_TEMPS : 128u) ||
        !plain_sources(in, &s0, &s1, &s2) || (!in->lodm && !unused(&in->src[2])))
        return SGX535_USE_ERR_RANGE;
    if (in->lodm && in->cdim == 2 && target->level_register && s2.ext)
        return SGX535_USE_ERR_UNSUPPORTED;
    if (!in->lodm && target->sample_zero)
        s2 = (struct field){0, 2, 1};
    w[0] = s1.bank << 30 | s2.bank << 28 | (uint32_t)in->dst.number << 21 | s0.number << 14 |
           s1.number << 7 | s2.number;
    w[1] = W1_OP(OP_SMP) | F(pred, 24) | F(skipinv, 23) | F(syncs, 20) | s0.ext << 18 |
           s1.ext << 17 | s2.ext << 16 | UINT32_C(1) << 12 | F(cdim, 10) | F(lodm, 8) |
           (uint32_t)(in->dst.bank == SGX535_USE_PA) << 7 | s0.bank << 2 | in->drc;
    return SGX535_USE_OK;
}

/* The .u form with a u32 src2, whose 7-bit immediate would be signed. */
static enum sgx535_use_status imae(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d, s0, s1, s2;
    if (!flags_ok(in, 0) || in->syncs || in->nosched || in->end || in->repeat > 1 ||
        in->writemask || in->src[2].bank == SGX535_USE_IMM || !destination(&in->dst, &d) ||
        !plain_sources(in, &s0, &s1, &s2) || s0.ext)
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2) | s0.number << 14;
    w[1] = W1_OP(OP_IMAE) | F(skipinv, 23) | high(&d, &s1, &s2) | UINT32_C(2) << 6 | s0.bank << 2;
    return SGX535_USE_OK;
}

/* Dwords, the address not written back. Without a range check a load's src2 is the immediate #0; a
 * store's is its data. */
static enum sgx535_use_status memory(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    const bool load = in->opcode == SGX535_USE_LD;
    struct field d = {0, 0, 0}, s0, s1, s2;
    if (!flags_ok(in, 6) || in->syncs || in->nosched || in->end || in->writemask ||
        (in->local | in->bpcache | in->drc) > 1 || in->fetch > load ||
        !plain_sources(in, &s0, &s1, &s2))
        return SGX535_USE_ERR_RANGE;
    if (load ? in->dst.bank != SGX535_USE_R || !destination(&in->dst, &d) || !unused(&in->src[2])
             : in->drc || !unused(&in->dst))
        return SGX535_USE_ERR_RANGE;
    if (load)
        s2 = (struct field){0, 2, 1};
    else if (sgx_use_target[in->core].stores_bypass && !in->bpcache)
        return SGX535_USE_ERR_UNSUPPORTED;
    w[0] = low(&d, &s1, &s2) | s0.number << 14;
    w[1] = W1_OP(load ? OP_LD : OP_ST) | F(pred, 24) | F(skipinv, 23) |
           F(bpcache, sgx_use_target[in->core].cache_bypass) | s0.ext << 18 | high(&d, &s1, &s2) |
           F(local, 10) | s0.bank << 2 | in->drc;
    w[1] |= in->fetch ? repeat_count(in) & ~W1_RCNTSEL : repeat_count(in);
    return SGX535_USE_OK;
}

/* Flow control is category 0, idf, wdf and the emits are category 2; idf's path is ST. */
static enum sgx535_use_status special(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    const struct sgx_use_target *const target = &sgx_use_target[in->core];
    if (!unused(&in->dst) || !unused(&in->src[0]) || !unused(&in->src[1]) || !unused(&in->src[2]))
        return SGX535_USE_ERR_UNSUPPORTED;
    switch (in->opcode) {
    case SGX535_USE_IDF:
    case SGX535_USE_WDF:
        if (in->drc >= target->drcs || in->pred || in->end)
            return SGX535_USE_ERR_RANGE;
        w[0] = 0;
        w[1] = W1_OP(OP_SPECIAL) | (uint32_t)(in->opcode == SGX535_USE_WDF) << 24 |
               UINT32_C(2) << 20 | in->drc;
        return SGX535_USE_OK;
    case SGX535_USE_NOP:
        if (in->pred > 6 || in->end > 1)
            return SGX535_USE_ERR_RANGE;
        w[0] = 0;
        w[1] = W1_OP(OP_SPECIAL) | F(pred, 24) | F(end, 18) | 5u << 6;
        return SGX535_USE_OK;
    case SGX535_USE_EMITST:
    case SGX535_USE_EMITVTX:
    case SGX535_USE_EMITST_BUFFER:
    case SGX535_USE_EMITVTX_BUFFER: {
        /* sources r0, the dwords and #0; .freep is word 0 bit 21, the target in 15:14 (1 the MTE, 3
         * the vertex buffer), and bit 10 a vertex that goes out in two parts */
        const bool buffer = in->opcode >= SGX535_USE_EMITST_BUFFER,
                   vertex =
                       in->opcode == SGX535_USE_EMITVTX || in->opcode == SGX535_USE_EMITVTX_BUFFER;
        if (buffer && !target->phases)
            return SGX535_USE_ERR_UNSUPPORTED;
        if (in->pred || in->end > 1 || in->immediate > (vertex || target->phases ? 0u : 127u))
            return SGX535_USE_ERR_RANGE;
        w[0] = 2u << 30 | 2u << 28 | (uint32_t)!buffer << 21 | in->immediate << 7;
        w[1] = W1_OP(OP_SPECIAL) | 3u << 24 | 2u << 20 | F(end, 18) | 3u << 16 |
               (buffer ? 3u : 1u) << 14 | (uint32_t)vertex << 12 |
               (uint32_t)(vertex && target->phases) << 10;
        return SGX535_USE_OK;
    }
    case SGX535_USE_NEXT_OUTPUTS:
        if (!target->phases)
            return SGX535_USE_ERR_UNSUPPORTED;
        w[0] = 0;
        w[1] = W1_OP(OP_SPECIAL) | 7u << 24 | 2u << 20;
        return SGX535_USE_OK;
    case SGX535_USE_PHASE: {
        /* bit 18: the fields are in the word; the temporaries count in fours */
        const bool last = in->wait == SGX535_USE_WAIT_LAST;
        if (!target->phases)
            return SGX535_USE_ERR_UNSUPPORTED;
        if ((!last && in->wait > SGX535_USE_WAIT_VERTEX) || in->end > last ||
            in->immediate > (last ? 0u : target->pc_mask) ||
            in->temps > (last ? 0u : SGX535_USE_TEMPS))
            return SGX535_USE_ERR_RANGE;
        w[0] = in->immediate;
        w[1] = W1_OP(OP_SPECIAL) | 2u << 24 | 1u << 22 | F(end, 19) | 1u << 18 | F(wait, 8) |
               (in->temps + 3u) / 4u;
        return SGX535_USE_OK;
    }
    case SGX535_USE_BR: /* relative, in two's complement; BA absolute; syncs is SYNCEND */
    case SGX535_USE_BA:
        if (in->pred > 6 || in->end || in->syncs > 1 || in->immediate > target->pc_mask)
            return SGX535_USE_ERR_RANGE;
        w[0] = in->immediate;
        w[1] = W1_OP(OP_SPECIAL) | F(pred, 24) | F(syncs, 23) |
               (uint32_t)(in->opcode == SGX535_USE_BR) << 6;
        return SGX535_USE_OK;
    default:
        return SGX535_USE_ERR_UNSUPPORTED;
    }
}

/* Registers 0-63 only: bit 6 selects the C10 format. */
static bool sop_field(const struct sgx535_use_operand *o, struct field *f, bool dst)
{
    if (o->mod || (dst ? !destination(o, f) : !source(o, f)))
        return false;
    return o->bank == SGX535_USE_C || o->bank == SGX535_USE_G || o->bank == SGX535_USE_IMM ||
           o->bank == SGX535_USE_I || f->number < 64u;
}

/* The checks OR fields together only where the limit is 2^k - 1. */
static enum sgx535_use_status sop(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d, s1, s2;
    if ((in->skipinv | in->nosched | in->end | in->cmod1 | in->cmod2) > 1 ||
        (in->pred | in->cop | in->aop) > 3 || in->repeat > 8 || !unused(&in->src[0]) ||
        !sop_field(&in->dst, &d, true) || !sop_field(&in->src[1], &s1, false) ||
        !sop_field(&in->src[2], &s2, false))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2);
    w[1] = high(&d, &s1, &s2) | F(pred, 25) | F(skipinv, 23) | F(nosched, 22) | F(end, 18);
    w[1] |= (uint32_t)(in->repeat ? in->repeat - 1u : 0u) << 12 | F(cmod1, 24) | F(cmod2, 15);
    if (in->opcode == SGX535_USE_SOP2) {
        /* colour selectors: zero s1 s2 s1a s2a asat; alpha: zero s1a s2a */
        if (in->csel1 > 5 || in->csel2 > 5 || in->asel1 > 2 || in->asel2 > 2 ||
            (in->amod1 | in->amod2 | in->src1mod | in->asrc1mod | in->adstmod) > 1)
            return SGX535_USE_ERR_RANGE;
        w[0] |= F(src1mod, 20) | F(cop, 18) | F(aop, 16);
        w[0] |= F(asrc1mod, 15) | F(adstmod, 14);
        w[1] |= W1_OP(OP_SOP2) | F(asel1, 20) | F(amod1, 11) | F(asel2, 9);
        w[1] |= F(csel1, 6) | F(csel2, 3) | F(amod2, 2);
        return SGX535_USE_OK;
    }
    /* SOPWM selectors: zero 0, asat 1, s1 2, s1a 3, s2 6, s2a 7. */
    if (in->repeat > 1 || (in->csel1 | in->csel2) > 7 || in->mask > 15 || (in->csel1 & 6) == 4 ||
        (in->csel2 & 6) == 4)
        return SGX535_USE_ERR_RANGE;
    w[1] |= W1_OP(OP_SOPWM) | F(cop, 20) | F(mask, 11) | F(aop, 9) | F(csel1, 6) | F(csel2, 3);
    return SGX535_USE_OK;
}

/* SPECIAL OPCAT VISTEST. src0 is the colour or depth, src1 and src2 the ISP feedback words. */
static enum sgx535_use_status vistest(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d = {0, 0, 0}, s0, s1, s2;
    unsigned op2 = in->opcode == SGX535_USE_PCOEFF ? 0u : in->opcode == SGX535_USE_ATST8 ? 1u : 3u;
    uint8_t flags = in->syncs | in->nosched | in->twosided | in->optdwd | in->nofeedback;
    if ((flags | in->end | in->pdsten | in->repeat) > 1 || (in->pred | in->pdst) > 3 ||
        in->skipinv || !plain_sources(in, &s0, &s1, &s2))
        return SGX535_USE_ERR_RANGE;
    if (op2 == 1 ? !destination(&in->dst, &d) || d.ext : !unused(&in->dst))
        return SGX535_USE_ERR_RANGE;
    /* Only atst8 writes a predicate, and pcoeff has no options. */
    if ((op2 != 1 && (in->pdst | in->pdsten)) || (op2 == 0 && (flags | in->pred)))
        return SGX535_USE_ERR_UNSUPPORTED;
    uint32_t options = F(pdst, 7) | F(pdsten, 6) | F(twosided, 5) | F(optdwd, 4) | F(nofeedback, 3);
    w[0] = low(&d, &s1, &s2) | s0.number << 14;
    w[1] = W1_OP(OP_SPECIAL) | (uint32_t)op2 << 24 | UINT32_C(3) << 20 | s0.bank << 2 | d.bank;
    w[1] |= s0.ext << 19 | s1.ext << 17 | s2.ext << 16 | F(end, 18) | F(syncs, 23);
    w[1] |= options | F(nosched, 11) | F(pred, 9);
    return SGX535_USE_OK;
}

/* ANDOR's OP2 is bit 3: and 0, or 1. */
static enum sgx535_use_status bitwise(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d, s1, s2;
    if (in->pred > 6 || (in->skipinv | in->end | in->invert) > 1 || in->repeat > 16 || in->syncs ||
        in->nosched || !destination(&in->dst, &d) || !plain_sources(in, NULL, &s1, &s2))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2);
    w[1] = W1_OP(in->opcode == SGX535_USE_XOR ? OP_XOR : OP_ANDOR) | F(pred, 24) | F(skipinv, 23) |
           F(end, 18) | repeat_count(in) | high(&d, &s1, &s2) | F(invert, 11) |
           (uint32_t)(in->opcode == SGX535_USE_OR) << 3;
    return SGX535_USE_OK;
}

static enum sgx535_use_status encode(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    switch (in->opcode) {
    case SGX535_USE_FMAD:
    case SGX535_USE_FMAD16:
    case SGX535_USE_FFRC:
    case SGX535_USE_FMIN:
    case SGX535_USE_FMAX:
    case SGX535_USE_FRCP:
    case SGX535_USE_FRSQ:
    case SGX535_USE_FLOG:
    case SGX535_USE_FEXP:
    case SGX535_USE_FDSX:
    case SGX535_USE_FDSY:
    case SGX535_USE_FDP:
        return farith(in, w);
    case SGX535_USE_MOV:
    case SGX535_USE_MOVC:
        return mov(in, w);
    case SGX535_USE_LIMM:
        return limm(in, w);
    case SGX535_USE_TEST:
        return test(in, w);
    case SGX535_USE_PCKU8F32:
    case SGX535_USE_PCKU16F32:
    case SGX535_USE_UNPCKF32U8:
    case SGX535_USE_PCKU8F16:
    case SGX535_USE_UNPCKF16U8:
        return pack(in, w);
    case SGX535_USE_SMP:
        return smp(in, w);
    case SGX535_USE_LD:
    case SGX535_USE_ST:
        return memory(in, w);
    case SGX535_USE_SOP2:
    case SGX535_USE_SOPWM:
        return sop(in, w);
    case SGX535_USE_ATST8:
    case SGX535_USE_DEPTHF:
    case SGX535_USE_PCOEFF:
        return vistest(in, w);
    case SGX535_USE_AND:
    case SGX535_USE_OR:
    case SGX535_USE_XOR:
        return bitwise(in, w);
    case SGX535_USE_IMAE:
        return imae(in, w);
    default:
        return special(in, w);
    }
}

/* A refusal leaves W unchanged. */
enum sgx535_use_status sgx535_use_encode(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    uint32_t out[2];
    enum sgx535_use_status status;
    if (!in || !w || in->core >= SGX_USE_CORES)
        return SGX535_USE_ERR_ARGUMENT;
    if (in->clip_plane && in->opcode != SGX535_USE_FDP)
        return SGX535_USE_ERR_UNSUPPORTED;
    if (in->clip_plane > 8u || (in->clip_plane && in->repeat < 2u))
        return SGX535_USE_ERR_RANGE;
    status = encode(in, out);
    if (status == SGX535_USE_OK)
        w[0] = out[0], w[1] = out[1];
    return status;
}

enum sgx535_use_status sgx535_use_append(uint32_t *words, uint32_t *count, uint32_t capacity,
                                         const struct sgx535_use_instruction *in)
{
    enum sgx535_use_status status;
    if (!words || !count)
        return SGX535_USE_ERR_ARGUMENT;
    if (*count >= capacity)
        return SGX535_USE_ERR_RANGE;
    status = sgx535_use_encode(in, &words[2u * *count]);
    if (status == SGX535_USE_OK)
        (*count)++;
    return status;
}
unsigned sgx535_use_clamp(const struct sgx535_use_instruction *in, uint8_t temp, uint32_t words[6])
{
    if (!in || !words || in->core >= SGX_USE_CORES || !sgx_use_target[in->core].float_steps ||
        (in->opcode != SGX535_USE_FMIN && in->opcode != SGX535_USE_FMAX))
        return 0;
    struct sgx535_use_instruction last = *in;
    struct sgx535_use_operand *const a = &last.src[1], *const b = &last.src[2];
    const bool equal = same(a, b), min = in->opcode == SGX535_USE_FMIN && !equal;
    struct sgx535_use_operand *const moved = min && a->mod & SGX535_USE_NEG ? b : a;
    uint32_t count = 0;
    struct sgx535_use_instruction lead = {.core = in->core,
                                          .skipinv = in->skipinv,
                                          .opcode = SGX535_USE_MOV,
                                          .dst = {SGX535_USE_R, temp, 0},
                                          .src = {{0}, {moved->bank, moved->number, 0}}};
    if (sgx535_use_append(words, &count, 3, &lead) != SGX535_USE_OK)
        return 0;
    *moved = (struct sgx535_use_operand){SGX535_USE_R, temp, moved->mod};
    if (equal) {
        last.opcode = SGX535_USE_FMAX;
        *b = *a;
    } else if (min && moved->mod & SGX535_USE_NEG) {
        /* the minimum of two negations: s0 has none, so TEMP takes the negated value */
        lead.opcode = SGX535_USE_FMAX;
        lead.src[1] = lead.src[2] = *moved;
        if (sgx535_use_append(words, &count, 3, &lead) != SGX535_USE_OK)
            return 0;
        moved->mod = 0;
    }
    return sgx535_use_append(words, &count, 3, &last) == SGX535_USE_OK ? count : 0;
}

enum sgx535_use_status sgx535_use_append_emit(uint32_t *words, uint8_t core, uint32_t *count,
                                              uint32_t capacity)
{
    const struct sgx535_use_instruction emit = {
        .core = core, .opcode = SGX535_USE_EMITVTX, .end = 1};
    if (core >= SGX_USE_CORES)
        return SGX535_USE_ERR_ARGUMENT;
    if (!sgx_use_target[core].phases)
        return sgx535_use_append(words, count, capacity, &emit);
    const struct sgx535_use_instruction buffer = {.core = core,
                                                  .opcode = SGX535_USE_EMITVTX_BUFFER,
                                                  .end = 1},
                                        last = {.core = core,
                                                .opcode = SGX535_USE_PHASE,
                                                .wait = SGX535_USE_WAIT_LAST},
                                        first = {.core = core,
                                                 .opcode = SGX535_USE_PHASE,
                                                 .immediate = *count + 1u,
                                                 .wait = SGX535_USE_WAIT_VERTEX};
    enum sgx535_use_status status = sgx535_use_append(words, count, capacity, &buffer);
    if (status == SGX535_USE_OK)
        status = sgx535_use_append(words, count, capacity, &last);
    if (status == SGX535_USE_OK)
        status = sgx535_use_append(words, count, capacity, &emit);
    return status == SGX535_USE_OK ? sgx535_use_encode(&first, words) : status;
}

#define MAX_SEQUENCE 5u
/* The COUNT instructions of IN for CORE at WORDS, which a refusal leaves unchanged. */
static enum sgx535_use_status sequence(uint32_t *words, uint8_t core,
                                       const struct sgx535_use_instruction *in, uint32_t count)
{
    uint32_t out[2u * MAX_SEQUENCE];
    for (uint32_t i = 0; i < count; i++) {
        struct sgx535_use_instruction one = in[i];
        one.core = core;
        const enum sgx535_use_status status = sgx535_use_encode(&one, out + 2u * i);
        if (status != SGX535_USE_OK)
            return status;
    }
    memcpy(words, out, count * 2u * sizeof(*out));
    return SGX535_USE_OK;
}
#define INSTRUCTION(op, skip, ...)                                                                 \
    (struct sgx535_use_instruction)                                                                \
    {                                                                                              \
        .opcode = SGX535_USE_##op, .skipinv = (skip), __VA_ARGS__                                  \
    }
#define REG(b, n) {SGX535_USE_##b, (uint8_t)(n), 0}

void sgx535_use_skip_tail(uint32_t *words, uint32_t count)
{
    for (; count; count--) {
        const uint32_t op = words[2u * count - 1u] >> 27;
        if (op == OP_SMP || op == OP_FGRADIENT)
            return;
        if (op != OP_SPECIAL)
            words[2u * count - 1u] |= UINT32_C(1) << 23;
    }
}

/* The first two of a read's instructions: the PCK writes the low half, the only one IMAE uses. */
static bool index_pair(struct sgx535_use_instruction in[2], uint32_t addr, uint32_t index_bank,
                       uint32_t index, uint32_t mask, bool skipinv)
{
    if (addr >= SGX535_USE_TEMPS || index_bank > SGX535_USE_SA || index >= 128u || mask >= 128u)
        return false;
    in[0] = INSTRUCTION(PCKU16F32, skipinv, .writemask = 1, .mask = 3, .dst = REG(R, addr),
                        .src = {{0}, {(uint8_t)index_bank, (uint8_t)index, 0}});
    in[1] =
        INSTRUCTION(AND, skipinv, .dst = REG(R, addr), .src = {{0}, REG(R, addr), REG(SA, mask)});
    return true;
}

enum sgx535_use_status sgx535_use_index(uint32_t *words, uint8_t core, uint32_t addr,
                                        uint32_t index_bank, uint32_t index, uint32_t mask,
                                        bool skipinv)
{
    struct sgx535_use_instruction in[2];
    return index_pair(in, addr, index_bank, index, mask, skipinv) ? sequence(words, core, in, 2)
                                                                  : SGX535_USE_ERR_RANGE;
}

enum sgx535_use_status sgx535_use_fetch4(uint32_t *words, uint8_t core, uint32_t dst, uint32_t addr,
                                         uint32_t index_bank, uint32_t index, uint32_t mask,
                                         bool skipinv)
{
    struct sgx535_use_instruction in[5];
    if (dst >= SGX535_USE_TEMPS || !index_pair(in, addr, index_bank, index, mask, skipinv))
        return SGX535_USE_ERR_RANGE;
    in[2] = INSTRUCTION(IMAE, skipinv, .dst = REG(R, addr),
                        .src = {REG(R, addr), REG(IMM, 4), REG(SA, 0)});
    in[3] = INSTRUCTION(LD, skipinv, .repeat = 4, .fetch = 1, .dst = REG(R, dst),
                        .src = {REG(R, addr), REG(IMM, 0)});
    in[4] = (struct sgx535_use_instruction){.opcode = SGX535_USE_WDF};
    return sequence(words, core, in, 5);
}

enum sgx535_use_status sgx535_use_local(uint32_t *words, uint8_t core,
                                        const struct sgx535_use_local *x, bool skipinv)
{
    const struct sgx535_use_operand offset = REG(R, x->offset), reg = REG(R, x->reg);
    if (x->base.bank != SGX535_USE_R && x->base.bank != SGX535_USE_SA)
        return SGX535_USE_ERR_RANGE;
    if (core >= SGX_USE_CORES)
        return SGX535_USE_ERR_ARGUMENT;
    const struct sgx535_use_instruction in[2] = {
        INSTRUCTION(IMAE, skipinv, .dst = offset,
                    .src = {REG(R, x->index), REG(IMM, 4), REG(SA, x->constant)}),
        x->store
            ? INSTRUCTION(ST, skipinv, .local = 1, .bpcache = sgx_use_target[core].stores_bypass,
                          .src = {x->base, offset, reg})
            : INSTRUCTION(LD, skipinv, .local = 1, .bpcache = 1, .dst = reg,
                          .src = {x->base, offset})};
    return sequence(words, core, in, 2);
}

enum sgx535_use_status sgx535_use_store_word(uint32_t *words, uint8_t core, uint32_t base,
                                             uint32_t data)
{
    if (base >= 128u || data >= SGX535_USE_TEMPS)
        return SGX535_USE_ERR_RANGE;
    return sgx535_use_encode(&INSTRUCTION(ST, 1, .core = core, .bpcache = 1,
                                          .src = {REG(SA, base), REG(IMM, 0), REG(R, data)}),
                             words);
}

enum sgx535_use_status sgx535_use_pipe_base(uint32_t *words, uint8_t core, uint32_t dst,
                                            uint32_t scale_temp, uint32_t pipe_temp, uint32_t base,
                                            uint32_t scale, bool skipinv)
{
    if (dst >= SGX535_USE_TEMPS || scale_temp >= SGX535_USE_TEMPS ||
        pipe_temp >= SGX535_USE_TEMPS || base >= 128u || scale > 0xffffu)
        return SGX535_USE_ERR_RANGE;
    if (core >= SGX_USE_CORES)
        return SGX535_USE_ERR_ARGUMENT;
    const struct sgx535_use_instruction in[3] = {
        INSTRUCTION(LIMM, skipinv, .dst = REG(R, scale_temp), .immediate = scale),
        INSTRUCTION(
            AND, skipinv, .dst = REG(R, pipe_temp),
            .src = {{0}, REG(G, SGX535_USE_G_PIPE), REG(IMM, sgx_use_target[core].pipes - 1u)}),
        INSTRUCTION(IMAE, skipinv, .dst = REG(R, dst),
                    .src = {REG(R, scale_temp), REG(R, pipe_temp), REG(SA, base)})};
    return sequence(words, core, in, 3);
}
