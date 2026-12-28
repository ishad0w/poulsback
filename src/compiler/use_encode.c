// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_use_encode.h"
#include "sgx535_limm_fields.h"
#include <stdbool.h>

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
enum { OP_SMP = 28, OP_SPECIAL = 31 };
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
static uint32_t common(const struct sgx535_use_instruction *in, unsigned nosched)
{
    return F(pred, 24) | F(skipinv, 23) | F(syncs, 20) | F(end, 18) |
           (uint32_t)in->nosched << nosched | repeat_count(in);
}

static const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0};
static bool unused(const struct sgx535_use_operand *o)
{
    return o->bank == none.bank && !o->number && !o->mod;
}

static enum sgx535_use_status farith(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field d, s0 = {0, 0, 0}, s1, s2 = {0, 0, 0};
    unsigned op, op2, sources;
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
    w[1] = W1_OP(op) | common(in, 11) | high(&d, &s1, &s2) | (uint32_t)op2 << 9 |
           (uint32_t)in->src[1].mod << 5 | (uint32_t)in->src[2].mod << 3;
    if (sources == 3)
        w[1] |= (uint32_t)in->src[0].mod << 7 | s0.bank << 2;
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
    w[1] = W1_OP(OP_MOVC) | common(in, 11) | high(&d, &s1, &s2) | s0.bank << 2 |
           (conditional ? UINT32_C(4) << 8 | cond[in->test] : 0u);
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

/* With no writeback dst is the c0 sink. */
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
    if (!flags_ok(in, 6) || in->end || in->syncs || in->repeat > 1 || in->test > 5 ||
        in->alu > SGX535_USE_ALU_XOR || in->pdst > 3 || in->writeback > 1 || in->src[1].mod ||
        in->src[2].mod || !source(&in->src[1], &s1) || !source(&in->src[2], &s2) ||
        !unused(&in->src[0]))
        return SGX535_USE_ERR_RANGE;
    if (in->writeback ? !destination(&in->dst, &d) : !unused(&in->dst))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2) | F(writeback, 20) | (uint32_t)alu[in->alu][0] << 18 |
           (uint32_t)alu[in->alu][1] << 14;
    w[1] = W1_OP(OP_TEST) | F(pred, 24) | F(skipinv, 23) | F(nosched, 22) | high(&d, &s1, &s2) |
           UINT32_C(1) << 12 | cond[in->test] | F(pdst, 2);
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
    w[1] = W1_OP(OP_PCK) | common(in, 22) | high(&d, &s1, &s2) | srcf << 9 | dstf << 6 | mask << 2;
    return SGX535_USE_OK;
}

/* Write mask 1 with RCNTSEL clear: one destination run. */
static enum sgx535_use_status smp(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    struct field s0, s1, s2;
    if (!flags_ok(in, 6) || in->end || in->repeat > 1 || in->cdim > 2 || in->lodm > 3 ||
        in->drc > 3 || in->src[1].mod || in->src[2].mod || in->dst.mod ||
        (in->dst.bank != SGX535_USE_R && in->dst.bank != SGX535_USE_PA) ||
        in->dst.number >= (in->dst.bank == SGX535_USE_R ? SGX535_USE_TEMPS : 128u) ||
        in->src[0].mod || !source0(&in->src[0], &s0, true) || !source(&in->src[1], &s1) ||
        (in->lodm ? !source(&in->src[2], &s2) : !unused(&in->src[2])))
        return SGX535_USE_ERR_RANGE;
    if (!in->lodm)
        s2 = (struct field){0, 0, 0};
    w[0] = s1.bank << 30 | s2.bank << 28 | (uint32_t)in->dst.number << 21 | s0.number << 14 |
           s1.number << 7 | s2.number;
    w[1] = W1_OP(OP_SMP) | F(pred, 24) | F(skipinv, 23) | F(syncs, 20) | s0.ext << 18 |
           s1.ext << 17 | s2.ext << 16 | UINT32_C(1) << 12 | F(cdim, 10) | F(lodm, 8) |
           (uint32_t)(in->dst.bank == SGX535_USE_PA) << 7 | s0.bank << 2 | in->drc;
    return SGX535_USE_OK;
}

/* Flow control is category 0, idf and wdf are category 2; idf's path is ST. */
static enum sgx535_use_status special(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    if (!unused(&in->dst) || !unused(&in->src[0]) || !unused(&in->src[1]) || !unused(&in->src[2]))
        return SGX535_USE_ERR_UNSUPPORTED;
    switch (in->opcode) {
    case SGX535_USE_IDF:
    case SGX535_USE_WDF:
        if (in->drc > 3 || in->pred || in->end)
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
    default: /* BR relative (-2048..2047), BA absolute (0..4095); syncs is SYNCEND */
        if (in->pred > 6 || in->end || in->syncs > 1 || in->immediate > 0xfffu)
            return SGX535_USE_ERR_RANGE;
        w[0] = in->immediate;
        w[1] = W1_OP(OP_SPECIAL) | F(pred, 24) | F(syncs, 23) |
               (uint32_t)(in->opcode == SGX535_USE_BR) << 6;
        return SGX535_USE_OK;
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
        in->skipinv || (in->src[0].mod | in->src[1].mod | in->src[2].mod) ||
        !source0(&in->src[0], &s0, true) || !source(&in->src[1], &s1) || !source(&in->src[2], &s2))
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
        in->nosched || in->src[1].mod || in->src[2].mod || !unused(&in->src[0]) ||
        !destination(&in->dst, &d) || !source(&in->src[1], &s1) || !source(&in->src[2], &s2))
        return SGX535_USE_ERR_RANGE;
    w[0] = low(&d, &s1, &s2);
    w[1] = W1_OP(in->opcode == SGX535_USE_XOR ? OP_XOR : OP_ANDOR) | F(pred, 24) | F(skipinv, 23) |
           F(end, 18) | repeat_count(in) | high(&d, &s1, &s2) | F(invert, 11) |
           (uint32_t)(in->opcode == SGX535_USE_OR) << 3;
    return SGX535_USE_OK;
}

enum sgx535_use_status sgx535_use_encode(const struct sgx535_use_instruction *in, uint32_t w[2])
{
    uint32_t out[2];
    enum sgx535_use_status status;
    if (!in || !w)
        return SGX535_USE_ERR_ARGUMENT;
    if (in->clip_plane && in->opcode != SGX535_USE_FDP)
        return SGX535_USE_ERR_UNSUPPORTED;
    if (in->clip_plane > 8u || (in->clip_plane && in->repeat < 2u))
        return SGX535_USE_ERR_RANGE;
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
        status = farith(in, out);
        break;
    case SGX535_USE_MOV:
    case SGX535_USE_MOVC:
        status = mov(in, out);
        break;
    case SGX535_USE_LIMM:
        status = limm(in, out);
        break;
    case SGX535_USE_TEST:
        status = test(in, out);
        break;
    case SGX535_USE_PCKU8F32:
    case SGX535_USE_UNPCKF32U8:
    case SGX535_USE_PCKU8F16:
    case SGX535_USE_UNPCKF16U8:
        status = pack(in, out);
        break;
    case SGX535_USE_SMP:
        status = smp(in, out);
        break;
    case SGX535_USE_IDF:
    case SGX535_USE_WDF:
    case SGX535_USE_BR:
    case SGX535_USE_BA:
    case SGX535_USE_NOP:
        status = special(in, out);
        break;
    case SGX535_USE_SOP2:
    case SGX535_USE_SOPWM:
        status = sop(in, out);
        break;
    case SGX535_USE_ATST8:
    case SGX535_USE_DEPTHF:
    case SGX535_USE_PCOEFF:
        status = vistest(in, out);
        break;
    case SGX535_USE_AND:
    case SGX535_USE_OR:
    case SGX535_USE_XOR:
        status = bitwise(in, out);
        break;
    default:
        return SGX535_USE_ERR_UNSUPPORTED;
    }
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

/* imae.u rDST, rSRC0.low, #4.low or rSRC1.low, saSA, u32. */
static void imae(uint32_t *w, uint32_t dst, uint32_t src0, bool src1_imm4, uint32_t src1,
                 uint32_t sa, bool skipinv)
{
    w[0] = UINT32_C(0x30000000) | dst << 21 | src0 << 14 | sa |
           (src1_imm4 ? UINT32_C(0x80000200) : src1 << 7);
    w[1] = (src1_imm4 ? UINT32_C(0xa8020080) : UINT32_C(0xa8000080)) | (uint32_t)skipinv << 23;
}

/* and rDST, S1, S2. */
static enum sgx535_use_status and_temp(uint32_t *words, uint32_t dst, struct sgx535_use_operand s1,
                                       struct sgx535_use_operand s2, bool skipinv)
{
    const struct sgx535_use_instruction in = {.opcode = SGX535_USE_AND,
                                              .skipinv = skipinv,
                                              .dst = {SGX535_USE_R, (uint8_t)dst, 0},
                                              .src = {{0}, s1, s2}};
    return sgx535_use_encode(&in, words);
}

enum sgx535_use_status sgx535_use_index(uint32_t *words, uint32_t addr, uint32_t index_bank,
                                        uint32_t index, uint32_t mask, bool skipinv)
{
    const struct sgx535_use_operand place = {SGX535_USE_R, (uint8_t)addr, 0},
                                    last = {SGX535_USE_SA, (uint8_t)mask, 0};
    if (addr >= SGX535_USE_TEMPS || index_bank > SGX535_USE_SA ||
        index >= (index_bank == SGX535_USE_R ? SGX535_USE_TEMPS : 128u) || mask >= 128u)
        return SGX535_USE_ERR_RANGE;
    /* PCK U16 into the low half, the only one IMAE uses. */
    words[0] = UINT32_C(0x20000000) | addr << 21 | index << 7 | index_bank << 30;
    words[1] = UINT32_C(0x40011ccc) | (uint32_t)skipinv << 23;
    return and_temp(words + 2, addr, place, last, skipinv);
}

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

enum sgx535_use_status sgx535_use_fetch4(uint32_t *words, uint32_t dst, uint32_t addr,
                                         uint32_t index_bank, uint32_t index, uint32_t mask,
                                         bool skipinv)
{
    enum sgx535_use_status status = sgx535_use_index(words, addr, index_bank, index, mask, skipinv);
    const struct sgx535_use_instruction wait = {.opcode = SGX535_USE_WDF};
    imae(words + 4, addr, addr, true, 0, 0, skipinv);
    words[6] = UINT32_C(0xa0000000) | dst << 21 | addr << 14,
    words[7] = UINT32_C(0xe8033000) | (uint32_t)skipinv << 23;
    return status != SGX535_USE_OK ? status : sgx535_use_encode(&wait, words + 8);
}

enum sgx535_use_status sgx535_use_local(uint32_t *words, const struct sgx535_use_local *x,
                                        bool skipinv)
{
    struct field base;
    if (x->reg >= SGX535_USE_TEMPS || x->offset >= SGX535_USE_TEMPS ||
        x->index >= SGX535_USE_TEMPS || x->constant >= 128u || x->base.mod ||
        (x->base.bank != SGX535_USE_R && x->base.bank != SGX535_USE_SA) ||
        !source0(&x->base, &base, true))
        return SGX535_USE_ERR_RANGE;
    imae(words, x->offset, x->index, true, 0, x->constant, skipinv);
    /* LDLD and STLD: AMODE local, MOEEXPAND; BPCACHE on the load only. The load's S2 is
     * the captured #0 range form, the store's its data. */
    if (x->store) {
        words[2] = base.number << 14 | (uint32_t)x->offset << 7 | x->reg;
        words[3] = UINT32_C(0xf0200400);
    } else {
        words[2] = UINT32_C(0x20000000) | (uint32_t)x->reg << 21 | base.number << 14 |
                   (uint32_t)x->offset << 7;
        words[3] = UINT32_C(0xe8290400);
    }
    words[3] |= (uint32_t)skipinv << 23 | base.ext << 18 | base.bank << 2;
    return SGX535_USE_OK;
}

enum sgx535_use_status sgx535_use_store_word(uint32_t *words, uint32_t base, uint32_t data)
{
    if (base >= 128u || data >= SGX535_USE_TEMPS)
        return SGX535_USE_ERR_RANGE;
    /* S1 is the immediate #0 (bank 2 with S1BEXT), S0 the SA base, S2 the data; SKIPINV, MOEEXPAND,
     * BPCACHE. */
    words[0] = UINT32_C(0x80000000) | base << 14 | data;
    words[1] = UINT32_C(0xf0ae0004);
    return SGX535_USE_OK;
}

enum sgx535_use_status sgx535_use_pipe_base(uint32_t *words, uint32_t dst, uint32_t scale_temp,
                                            uint32_t pipe_temp, uint32_t base, uint32_t scale,
                                            bool skipinv)
{
    const struct sgx535_use_instruction scale_in = {.opcode = SGX535_USE_LIMM,
                                                    .skipinv = skipinv,
                                                    .dst = {SGX535_USE_R, (uint8_t)scale_temp, 0},
                                                    .immediate = scale};
    const struct sgx535_use_operand pipe = {SGX535_USE_G, SGX535_USE_G_PIPE, 0},
                                    one = {SGX535_USE_IMM, 1, 0};
    enum sgx535_use_status status;
    if (dst >= SGX535_USE_TEMPS || scale_temp >= SGX535_USE_TEMPS ||
        pipe_temp >= SGX535_USE_TEMPS || base >= 128u || scale > 0xffffu)
        return SGX535_USE_ERR_RANGE;
    status = sgx535_use_encode(&scale_in, words);
    if (status == SGX535_USE_OK)
        status = and_temp(words + 2, pipe_temp, pipe, one, skipinv);
    imae(words + 4, dst, scale_temp, false, pipe_temp, base, skipinv);
    return status;
}
