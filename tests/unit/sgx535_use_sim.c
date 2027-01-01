// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* USSE model for host tests (sgx535_use_sim.h). Field positions follow
 * docs/re/findings/usse-instruction-contracts.md. */
#include "sgx535_use_sim.h"
#include "sgx535_f32.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BITS(w, hi, lo) (((w) >> (lo)) & ((1u << ((hi) - (lo) + 1u)) - 1u))

unsigned sgx535_sim_core = 535;

float sgx535_sim_f32(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}
uint32_t sgx535_sim_bits(float value)
{
    uint32_t u;
    memcpy(&u, &value, sizeof(u));
    return u;
}

enum kind { K_R, K_O, K_PA, K_SA, K_SPECIAL, K_IMM, K_I, K_INDEX, K_NONE };
struct operand {
    enum kind kind;
    unsigned number, mod;
};

static struct operand src12(unsigned bank, unsigned ext, unsigned number)
{
    static const enum kind standard[] = {K_R, K_O, K_PA, K_SA};
    static const enum kind extended[] = {K_INDEX, K_SPECIAL, K_IMM, K_I};
    struct operand o = {ext ? extended[bank] : standard[bank], number, 0};
    if (o.kind == K_R && number >= 124)
        o = (struct operand){K_I, number - 124, 0};
    return o;
}
static struct operand src1(uint32_t w0, uint32_t w1)
{
    return src12(BITS(w0, 31, 30), BITS(w1, 17, 17), BITS(w0, 13, 7));
}
static struct operand src2(uint32_t w0, uint32_t w1)
{
    return src12(BITS(w0, 29, 28), BITS(w1, 16, 16), BITS(w0, 6, 0));
}
static struct operand src0(uint32_t w0, uint32_t w1, unsigned ext_bit)
{
    static const enum kind standard[] = {K_R, K_PA}, extended[] = {K_O, K_SA};
    unsigned bank = BITS(w1, 2, 2), ext = ext_bit < 32 ? (w1 >> ext_bit) & 1u : 0;
    struct operand o = {ext ? extended[bank] : standard[bank], BITS(w0, 20, 14), 0};
    if (o.kind == K_R && o.number >= 124)
        o = (struct operand){K_I, o.number - 124, 0};
    return o;
}
static struct operand dst(uint32_t w0, uint32_t w1, bool has_ext)
{
    static const enum kind standard[] = {K_R, K_O, K_PA, K_INDEX};
    static const enum kind extended[] = {K_SA, K_SPECIAL, K_INDEX, K_I};
    unsigned bank = BITS(w1, 1, 0), ext = has_ext ? BITS(w1, 19, 19) : 0;
    struct operand o = {ext ? extended[bank] : standard[bank], BITS(w0, 27, 21), 0};
    if (o.kind == K_R && o.number >= 124)
        o = (struct operand){K_I, o.number - 124, 0};
    return o;
}

/* ---- text ------------------------------------------------------------------ */

struct buffer {
    char *text;
    size_t size, used;
};
static void out(struct buffer *b, const char *format, ...)
{
    va_list args;
    int n;
    if (b->used >= b->size)
        return;
    va_start(args, format);
    n = vsnprintf(b->text + b->used, b->size - b->used, format, args);
    va_end(args);
    if (n > 0)
        b->used += (size_t)n;
}
static void reg_text(struct buffer *b, struct operand o)
{
    switch (o.kind) {
    case K_R:
        out(b, "r%u", o.number);
        break;
    case K_O:
        out(b, "o%u", o.number);
        break;
    case K_PA:
        out(b, "pa%u", o.number);
        break;
    case K_SA:
        out(b, "sa%u", o.number);
        break;
    case K_SPECIAL:
        if (o.number & 0x40)
            out(b, "g%u", o.number & 0x3f);
        else
            out(b, "c%u", o.number);
        break;
    case K_IMM:
        out(b, "#%u", o.number);
        break;
    case K_I:
        out(b, "i%u", o.number);
        break;
    default:
        out(b, "?");
        break;
    }
    if (o.mod & 1)
        out(b, ".neg");
    if (o.mod & 2)
        out(b, ".abs");
}
static const char *const epred[] = {"", "p0 ", "p1 ", "p2 ", "p3 ", "!p0 ", "!p1 ", "Pn "};
static const char *const spred[] = {"", "p0 ", "p1 ", "!p0 "};

static void flags(struct buffer *b, uint32_t w1, bool skipinv, bool syncs, bool end)
{
    if (skipinv && (w1 >> 23 & 1))
        out(b, ".skipinv");
    if (syncs && (w1 >> 20 & 1))
        out(b, ".syncs");
    if (end && (w1 >> 18 & 1))
        out(b, ".end");
}
/* A float word's iterations, 0 for a form not modelled. SGX545's bit 21 steps every source, and is
 * set in every word but FMAD16's, which has other fields there; opcode 1 is SGX535's. */
static unsigned iterations(uint32_t w1)
{
    const unsigned op = w1 >> 27, count = BITS(w1, 13, 12) + 1u;
    if (sgx535_sim_core == 535 || op == 1)
        return (w1 >> 21 & 1) ? BITS(w1, 15, 12) + 1u : 0u;
    if (w1 & 0x0040c100u) /* a format, or a step of one source */
        return 0;
    if (op == 6) /* whole registers, once, and no END */
        return w1 & 0x00643600u ? 0u : 1u;
    return (w1 >> 21 & 1) && !(w1 & 0x00080000u) ? count : 0u;
}
/* src0 of a float word: SGX545 has the magnitude alone, at bit 7. */
static struct operand float_src0(uint32_t w0, uint32_t w1)
{
    struct operand o = src0(w0, w1, 99);
    o.mod = sgx535_sim_core == 535 ? BITS(w1, 8, 7) : BITS(w1, 7, 7) << 1;
    return o;
}
static void repeat(struct buffer *b, uint32_t w1)
{
    if ((w1 >> 21 & 1) && BITS(w1, 15, 12))
        out(b, ".repeat%u", BITS(w1, 15, 12) + 1u);
}

static bool text_float(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const scalar[] = {"frcp", "frsq", "flog", "fexp"};
    unsigned op = w1 >> 27, op2 = BITS(w1, 10, 9);
    struct operand d = dst(w0, w1, op != 2), a, s1 = src1(w0, w1), s2 = src2(w0, w1);
    const char *name;
    s1.mod = BITS(w1, 6, 5), s2.mod = BITS(w1, 4, 3);
    if (op == 0)
        name = op2 == 0 ? "fmad" : op2 == 3 ? "fsubflr" : NULL;
    else if (op == 6)
        name = op2 == 0 ? "fmad16" : NULL;
    else if (op == 1)
        name = scalar[op2];
    else if (op == 2)
        name = op2 == 0 ? "fdp" : NULL;
    else if (op == 3)
        name = op2 == 0 ? "fmin" : op2 == 1 ? "fmax" : NULL;
    else
        name = op2 == 0 ? "fdsx" : op2 == 1 ? "fdsy" : NULL;
    const unsigned count = iterations(w1);
    const bool clamp = op == 3 && sgx535_sim_core == 545;
    if (!name || !count)
        return false;
    if (clamp)
        name = op2 ? "fminmax" : "fmaxmin";
    out(b, "%s%s", epred[BITS(w1, 26, 24)], name);
    flags(b, w1, true, true, true);
    if (count > 1u)
        out(b, ".repeat%u", count);
    out(b, " ");
    reg_text(b, d);
    if (((op == 0 || op == 6) && op2 == 0) || clamp) {
        a = float_src0(w0, w1);
        out(b, ", ");
        reg_text(b, a);
    }
    out(b, ", ");
    reg_text(b, s1);
    if (op != 1) {
        out(b, ", ");
        reg_text(b, s2);
    }
    return true;
}

static bool text_mov(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const condition[] = {"eq0", "ne0", "lt0", "ge0"};
    const unsigned type = BITS(w1, 10, 8);
    if ((type && type != 4) || (!(w1 >> 21 & 1) && BITS(w1, 15, 12) != 1))
        return false;
    out(b, "%smov", epred[BITS(w1, 26, 24)]);
    if (type)
        out(b, "c.f32.%s", condition[(w1 >> 22 & 1) << 1 | (w1 >> 7 & 1)]);
    flags(b, w1, true, false, true);
    repeat(b, w1);
    out(b, " ");
    reg_text(b, dst(w0, w1, true));
    out(b, ", ");
    if (type) {
        reg_text(b, src0(w0, w1, 99));
        out(b, ", ");
    }
    reg_text(b, src1(w0, w1));
    if (type) {
        out(b, ", ");
        reg_text(b, src2(w0, w1));
    }
    return true;
}

static bool text_test(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const f32[16] = {
        [0] = "fadd", [9] = "fmin", [10] = "fmax", [13] = "fmul", [14] = "fsub"};
    static const char *const bitwise[8] = {"and", "or", "xor"};
    const char *alu = BITS(w0, 19, 18) == 0 ? f32[BITS(w0, 17, 14)]
                      : BITS(w0, 19, 18) == 3
                          ? (BITS(w0, 17, 14) < 8 ? bitwise[BITS(w0, 17, 14)] : NULL)
                          : NULL;
    static const char sign[] = {'t', 'n', 'p'}, *zero[] = {"t", "z", "nz"};
    if (!alu || BITS(w1, 11, 10) > 2 || BITS(w1, 9, 8) > 2 || BITS(w1, 6, 4))
        return false;
    out(b, "%s%s", epred[BITS(w1, 26, 24)], alu);
    flags(b, w1, true, false, false);
    out(b, ".test%c%c%s.chan0 ", sign[BITS(w1, 11, 10)], (w1 >> 7 & 1) ? 'a' : 'o',
        zero[BITS(w1, 9, 8)]);
    if (w0 >> 20 & 1)
        reg_text(b, dst(w0, w1, true));
    else
        out(b, "!c%u", BITS(w0, 27, 21));
    out(b, ", p%u, ", BITS(w1, 3, 2));
    reg_text(b, src1(w0, w1));
    out(b, ", ");
    reg_text(b, src2(w0, w1));
    return true;
}

static bool text_pack(struct buffer *b, uint32_t w0, uint32_t w1)
{
    unsigned srcf = BITS(w1, 11, 9), dstf = BITS(w1, 8, 6), mask = BITS(w1, 5, 2);
    struct operand s1 = src1(w0, w1), s2 = src2(w0, w1);
    if (srcf == 6 && dstf == 3) { /* the F32 index's form */
        out(b, "%spcku16f32", epred[BITS(w1, 26, 24)]);
        flags(b, w1, true, false, true);
        out(b, " ");
        reg_text(b, dst(w0, w1, true));
        out(b, ".bytemask%u%u%u%u, ", mask >> 3 & 1, mask >> 2 & 1, mask >> 1 & 1, mask & 1);
    } else if ((srcf == 6 || srcf == 5) && dstf == 0) {
        out(b, "%spcku8%s", epred[BITS(w1, 26, 24)], srcf == 5 ? "f16" : "f32");
        flags(b, w1, true, false, true);
        if (w0 >> 18 & 1)
            out(b, ".scale");
        out(b, " ");
        reg_text(b, dst(w0, w1, true));
        out(b, ".bytemask%u%u%u%u, ", mask >> 3 & 1, mask >> 2 & 1, mask >> 1 & 1, mask & 1);
    } else if (srcf == 0 && dstf == 5 && mask == 15) {
        out(b, "%sunpckf16u8", epred[BITS(w1, 26, 24)]);
        flags(b, w1, true, false, true);
        if (w0 >> 18 & 1)
            out(b, ".scale");
        out(b, " ");
        reg_text(b, dst(w0, w1, true));
        out(b, ", ");
    } else if ((srcf == 0 || (srcf >= 3 && srcf <= 5)) && dstf == 6 && mask == 15) {
        out(b, "%sunpckf32%s", epred[BITS(w1, 26, 24)],
            srcf == 0   ? "u8"
            : srcf == 3 ? "u16"
            : srcf == 4 ? "s16"
                        : "f16");
        flags(b, w1, true, false, true);
        if (w0 >> 18 & 1)
            out(b, ".scale");
        out(b, " ");
        reg_text(b, dst(w0, w1, true));
        out(b, ", ");
    } else
        return false;
    reg_text(b, s1);
    out(b, ".%u, ", BITS(w0, 17, 16));
    if (s2.kind == K_IMM)
        out(b, "#%u.%u", s2.number, BITS(w0, 15, 14));
    else {
        reg_text(b, s2);
        out(b, ".%u", BITS(w0, 15, 14));
    }
    out(b, ", nearest");
    return true;
}

/* The exact forms of an indexed memory read (the vertex backend's words): imae of the low
 * halves, ldad.fetch4; and a local dword: ldld and stld, whose predicate, bpcache, offset
 * and base bank vary so that their contracts can be violated. */
#define IMAE_U32 UINT32_C(0xa8800080) /* src1 a temporary; with S1BEXT, the immediate #4 */
#define IMAE_IMM4 (IMAE_U32 | UINT32_C(0x20000))
#define LDAD_FETCH4 UINT32_C(0xe8833000)
#define LDLD UINT32_C(0xe8a10400)
#define STLD UINT32_C(0xf0a00400)
#define LD_BPCACHE UINT32_C(0x80000) /* SGX535's; SGX545 has bit 1 for it */
#define SKIPINV UINT32_C(0x800000)
/* stad.skipinv.bpcache [base, #0], rN: AMODE absolute, the immediate offset 0; its base (S0) and
 * predicate vary */
#define STAD UINT32_C(0xf0aa0000)
/* A load's or store's word as SGX535 has it: SGX545's cache bits trade places. */
static uint32_t memory_word(uint32_t w1)
{
    const uint32_t fill = w1 >> 19 & 1u, bypass = w1 >> 1 & 1u;
    return sgx535_sim_core == 545 ? (w1 & ~(LD_BPCACHE | 2u)) | bypass << 19 | fill << 1 : w1;
}
static bool absolute_store_word(uint32_t w0, uint32_t w1)
{
    w1 = memory_word(w1);
    return (w1 & ~(UINT32_C(7) << 24 | 0x40000u | 4u)) == STAD && (w0 & 0xf0003f80u) == 0x80000000u;
}
static bool imae_word(uint32_t w0, uint32_t w1)
{
    w1 |= SKIPINV; /* with or without */
    return (w1 == IMAE_IMM4 && (w0 & 0xf0003f80u) == 0xb0000200u) ||
           (w1 == IMAE_U32 && (w0 & 0xf0000000u) == 0x30000000u);
}
static bool fetch4_word(uint32_t w0, uint32_t w1)
{
    return (w1 | SKIPINV) == LDAD_FETCH4 && (w0 & 0xf0003fffu) == 0xa0000000u;
}
static bool local_word(uint32_t w0, uint32_t w1)
{
    const bool load = w1 >> 27 == 29;
    /* a store's bypass is SGX545's */
    const uint32_t vary = UINT32_C(7) << 24 | SKIPINV | 0x40000u | 0x20000u | 4u |
                          (load || sgx535_sim_core == 545 ? LD_BPCACHE : 0u);
    w1 = memory_word(w1);
    /* LD: src2 the #0 range form; ST: src2 the data temporary */
    return (w1 & ~vary) == ((load ? LDLD : STLD) & ~vary) &&
           (w0 & (load ? 0x3000007fu : 0x30000000u)) == (load ? 0x20000000u : 0u);
}
static bool text_memory(struct buffer *b, uint32_t w0, uint32_t w1)
{
    if (imae_word(w0, w1)) {
        const bool imm4 = (w1 | SKIPINV) == IMAE_IMM4;
        out(b, "imae%s.u ", w1 & SKIPINV ? ".skipinv" : "");
        reg_text(b, dst(w0, w1, true));
        out(b, ", ");
        reg_text(b, (struct operand){K_R, BITS(w0, 20, 14), 0});
        out(b, ".low, ");
        reg_text(b, imm4 ? src1(w0, w1) : (struct operand){K_R, BITS(w0, 13, 7), 0});
        out(b, ".low, ");
        reg_text(b, src2(w0, w1));
        out(b, ", u32");
        return true;
    }
    if (fetch4_word(w0, w1)) {
        out(b, "ldad%s.fetch4 ", w1 & SKIPINV ? ".skipinv" : "");
        reg_text(b, dst(w0, w1, true));
        out(b, ", [");
        reg_text(b, (struct operand){K_R, BITS(w0, 20, 14), 0});
        out(b, ",+#0], drc0");
        return true;
    }
    if (absolute_store_word(w0, w1)) {
        out(b, "%sstad.skipinv.bpcache [", epred[BITS(w1, 26, 24)]);
        reg_text(b, src0(w0, w1, 18));
        out(b, ", #0], ");
        reg_text(b, (struct operand){K_R, BITS(w0, 6, 0), 0});
        return true;
    }
    if (local_word(w0, w1)) {
        const bool load = w1 >> 27 == 29;
        struct operand offset = src1(w0, w1);
        if (offset.kind != K_R && offset.kind != K_IMM)
            return false;
        out(b, "%s%s%s%s ", epred[BITS(w1, 26, 24)], load ? "ldld" : "stld",
            w1 & SKIPINV ? ".skipinv" : "", memory_word(w1) & LD_BPCACHE ? ".bpcache" : "");
        if (load) {
            reg_text(b, (struct operand){K_R, BITS(w0, 27, 21), 0});
            out(b, ", ");
        }
        out(b, "[");
        reg_text(b, src0(w0, w1, 18));
        out(b, ",+");
        reg_text(b, offset);
        out(b, "]");
        if (load)
            out(b, ", drc%u", BITS(w1, 0, 0));
        else {
            out(b, ", ");
            reg_text(b, (struct operand){K_R, BITS(w0, 6, 0), 0});
        }
        return true;
    }
    return false;
}

static bool text_smp(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const lodm[] = {"", "bias", "replace", "grad"};
    unsigned cdim = BITS(w1, 11, 10), mode = BITS(w1, 9, 8);
    if (cdim > 2 || BITS(w1, 15, 12) != 1 || (w1 >> 21 & 1) || BITS(w1, 4, 3))
        return false;
    if (sgx535_sim_core == 545 &&
        ((w1 & 2u) || (!mode && (src2(w0, w1).kind != K_IMM || src2(w0, w1).number))))
        return false;
    out(b, "%ssmp%ud%s", epred[BITS(w1, 26, 24)], cdim + 1u, lodm[mode]);
    flags(b, w1, true, true, false);
    out(b, " %s%u, ", (w1 >> 7 & 1) ? "pa" : "r", BITS(w0, 27, 21));
    reg_text(b, src0(w0, w1, 18));
    out(b, ", ");
    reg_text(b, src1(w0, w1));
    if (mode) {
        out(b, ", ");
        reg_text(b, src2(w0, w1));
    }
    out(b, ", drc%u", BITS(w1, 1, 0));
    return true;
}

static bool text_bitwise(struct buffer *b, uint32_t w0, uint32_t w1)
{
    unsigned op = w1 >> 27;
    const char *name = op == 11 ? "xor" : (w1 >> 3 & 1) ? "or" : "and";
    if (BITS(w1, 10, 4) || BITS(w1, 2, 2) || (op == 11 && (w1 >> 3 & 1)))
        return false;
    out(b, "%s%s", epred[BITS(w1, 26, 24)], name);
    flags(b, w1, true, false, true);
    repeat(b, w1);
    out(b, " ");
    reg_text(b, dst(w0, w1, true));
    out(b, ", ");
    reg_text(b, src1(w0, w1));
    out(b, ", %s", (w1 >> 11 & 1) ? "~" : "");
    if (src2(w0, w1).kind == K_IMM) /* this immediate is printed as a word */
        out(b, "#0x%08X", src2(w0, w1).number);
    else
        reg_text(b, src2(w0, w1));
    return true;
}

/* SOP2/SOPWM registers: 6 bits, bit 6 the C10 format. */
static void sop_reg(struct buffer *b, struct operand o)
{
    bool c10 =
        (o.kind == K_R || o.kind == K_O || o.kind == K_PA || o.kind == K_SA) && (o.number & 0x40);
    if (c10)
        o.number &= 0x3f;
    if (o.kind == K_R && o.number >= 60 && o.number < 64)
        out(b, "i%u", o.number - 60);
    else
        reg_text(b, o);
    if (c10)
        out(b, ".c10");
}
static const char *const sop_op[] = {"add", "sub", "min", "max"};

static bool text_sop2(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const csel[8] = {"zero", "s1", "s2", "s1a", "s2a", "asat"};
    static const char *const asel[4] = {"zero", "s1a", "s2a"};
    struct operand d = dst(w0, w1, true), s1 = src1(w0, w1), s2 = src2(w0, w1);
    if (BITS(w1, 8, 6) > 5 || BITS(w1, 5, 3) > 5 || BITS(w1, 21, 20) > 2 || BITS(w1, 10, 9) > 2)
        return false;
    if (d.kind == K_I)
        d = (struct operand){K_R, d.number + 124, 0};
    out(b, "%ssop2", spred[BITS(w1, 26, 25)]);
    flags(b, w1, true, false, false);
    if (w1 >> 22 & 1)
        out(b, ".nosched");
    if (w1 >> 18 & 1)
        out(b, ".end");
    if (BITS(w1, 14, 12))
        out(b, ".repeat%u", BITS(w1, 14, 12) + 1u);
    out(b, " ");
    sop_reg(b, d);
    out(b, ", ");
    sop_reg(b, s1);
    out(b, ", ");
    sop_reg(b, s2);
    out(b, ", %s%s%s, %s%s, %s+asop2 %s%s%s, %s%s, %s%s", (w0 >> 20 & 1) ? "comp, " : "",
        csel[BITS(w1, 8, 6)], (w1 >> 24 & 1) ? ".comp" : "", csel[BITS(w1, 5, 3)],
        (w1 >> 15 & 1) ? ".comp" : "", sop_op[BITS(w0, 19, 18)], (w0 >> 15 & 1) ? "comp, " : "",
        asel[BITS(w1, 21, 20)], (w1 >> 11 & 1) ? ".comp" : "", asel[BITS(w1, 10, 9)],
        (w1 >> 2 & 1) ? ".comp" : "", sop_op[BITS(w0, 17, 16)], (w0 >> 14 & 1) ? ", neg" : "");
    return true;
}

static bool text_sopwm(struct buffer *b, uint32_t w0, uint32_t w1)
{
    static const char *const sel[8] = {"zero", "asat", "s1", "s1a", NULL, NULL, "s2", "s2a"};
    unsigned m = BITS(w1, 14, 11);
    struct operand d = dst(w0, w1, true);
    if (!sel[BITS(w1, 8, 6)] || !sel[BITS(w1, 5, 3)] || BITS(w0, 20, 14) || (w1 >> 2 & 1))
        return false;
    out(b, "%ssop2wm", spred[BITS(w1, 26, 25)]);
    flags(b, w1, true, false, false);
    if (w1 >> 22 & 1)
        out(b, ".nosched");
    if (w1 >> 18 & 1)
        out(b, ".end");
    out(b, " ");
    sop_reg(b, d);
    out(b, ".bytemask%u%u%u%u, ", m & 1, m >> 3 & 1, m >> 2 & 1, m >> 1 & 1);
    sop_reg(b, src1(w0, w1));
    out(b, ", ");
    sop_reg(b, src2(w0, w1));
    out(b, ", %s%s, %s%s, %s, %s", sel[BITS(w1, 8, 6)], (w1 >> 24 & 1) ? ".comp" : "",
        sel[BITS(w1, 5, 3)], (w1 >> 15 & 1) ? ".comp" : "", sop_op[BITS(w1, 21, 20)],
        sop_op[BITS(w1, 10, 9)]);
    return true;
}

/* 545's PHASE, with the fields the model knows (bit 13, instances in turn for the next phase, is
 * none of them: no phase behind the first has a branch), and the vertex emits of its two parts. */
static bool phase_word(uint32_t w1)
{
    return sgx535_sim_core == 545 && (w1 & 0xfff7f800u) == 0xfa440000u;
}
static bool vertex_emit(uint32_t w0, uint32_t w1)
{
    return sgx535_sim_core == 545 && ((w0 == 0xa0000000u && (w1 & 0xfffbffffu) == 0xfb23d400u) ||
                                      (w0 == 0xa0200000u && (w1 & 0xfffbffffu) == 0xfb235400u));
}
static bool text_special(struct buffer *b, uint32_t w0, uint32_t w1)
{
    unsigned opcat = BITS(w1, 21, 20);
    if (phase_word(w1)) {
        out(b, "phase%s #0x%X, wait%u, temps%u", (w1 >> 19 & 1) ? ".end" : "", w0, BITS(w1, 10, 8),
            4u * BITS(w1, 7, 0));
        return true;
    }
    if (opcat == 0) { /* flow control */
        unsigned op2 = BITS(w1, 8, 6);
        if (op2 == 5) {
            out(b, "%snop%s", epred[BITS(w1, 26, 24)], (w1 >> 18 & 1) ? ".end" : "");
            return true;
        }
        if (op2 > 1)
            return false;
        out(b, "%s%s%s", epred[BITS(w1, 26, 24)], op2 ? "br" : "ba",
            (w1 >> 23 & 1) ? ".synce" : "");
        const uint32_t pc = sgx535_sim_core == 535 ? 0xfffu : 0x3ffffu;
        if (op2 && (w0 & pc) > pc / 2u)
            out(b, " -#0x%08X", pc + 1u - (w0 & pc));
        else
            out(b, " #0x%08X", w0 & pc);
        return true;
    }
    if (opcat == 2) {
        if (vertex_emit(w0, w1)) {
            out(b, "emitvtx%s%s", (w0 >> 21 & 1) ? ".freep" : ".buffer",
                (w1 >> 18 & 1) ? ".end" : "");
            return true;
        }
        if (BITS(w1, 26, 24) == 1) {
            out(b, "wdf drc%u", BITS(w1, 1, 0));
            return true;
        }
        if (BITS(w1, 26, 24) == 0 && BITS(w1, 15, 14) < 2) { /* ST path, pixel BE */
            out(b, "idf drc%u, %s", BITS(w1, 1, 0), BITS(w1, 15, 14) ? "pixelbe" : "bif");
            return true;
        }
        if (BITS(w1, 26, 24) == 4) { /* LIMM */
            uint32_t value = (w0 & 0x1fffffu) | BITS(w1, 8, 4) << 21 | BITS(w1, 17, 12) << 26;
            out(b, "mov");
            flags(b, w1, true, false, true);
            out(b, " ");
            reg_text(b, dst(w0, w1, false));
            out(b, ", #0x%08X", value);
            return true;
        }
        return false;
    }
    if (opcat == 3) { /* visibility test */
        unsigned op2 = BITS(w1, 26, 24);
        const char *name = op2 == 0 ? "pcoeff" : op2 == 1 ? "atst8" : op2 == 3 ? "depthf" : NULL;
        if (!name)
            return false;
        out(b, "%s%s", op2 ? spred[BITS(w1, 10, 9)] : "", name);
        if (op2) {
            if (w1 >> 23 & 1)
                out(b, ".syncs");
            if (op2 == 1 && (w1 >> 22 & 1))
                out(b, ".c10");
            if (w1 >> 11 & 1)
                out(b, ".nosched");
        }
        if (w1 >> 18 & 1)
            out(b, ".end");
        out(b, " ");
        if (op2 == 1) {
            reg_text(b, dst(w0, w1, false));
            out(b, ", %sp%u, ", (w1 >> 6 & 1) ? "" : "!", BITS(w1, 8, 7));
        }
        reg_text(b, src0(w0, w1, 19));
        out(b, ", ");
        reg_text(b, src1(w0, w1));
        out(b, ", ");
        reg_text(b, src2(w0, w1));
        if (op2) {
            if (w1 >> 5 & 1)
                out(b, ", twosided");
            out(b, ", %s", (w1 >> 4 & 1) ? "optdwd" : (w1 >> 3 & 1) ? "nfb" : "fb");
        }
        return true;
    }
    return false;
}

bool sgx535_sim_text(uint32_t w0, uint32_t w1, char *text, size_t size)
{
    struct buffer b = {text, size, 0};
    bool ok;
    if (!text || !size)
        return false;
    text[0] = 0;
    switch (w1 >> 27) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 6:
        ok = text_float(&b, w0, w1);
        break;
    case 5:
        ok = text_mov(&b, w0, w1);
        break;
    case 8:
        ok = text_pack(&b, w0, w1);
        break;
    case 9:
        ok = text_test(&b, w0, w1);
        break;
    case 10:
    case 11:
        ok = text_bitwise(&b, w0, w1);
        break;
    case 16:
        ok = text_sop2(&b, w0, w1);
        break;
    case 18:
        ok = text_sopwm(&b, w0, w1);
        break;
    case 21:
    case 29:
    case 30:
        ok = text_memory(&b, w0, w1);
        break;
    case 28:
        ok = text_smp(&b, w0, w1);
        break;
    case 31:
        ok = text_special(&b, w0, w1);
        break;
    default:
        ok = false;
    }
    return ok && b.used < size;
}

/* ---- integer blend: SOP2 and SOPWM on B8G8R8A8 bytes ----------------------------- */

static float byte_of(uint32_t w, unsigned b)
{
    return (float)(w >> (8u * b) & 0xffu) / 255.0f;
}
static uint32_t to_byte(float x)
{
    x = x != x ? 0.0f : x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x;
    return (uint32_t)lrintf(x * 255.0f);
}
/* SOP2's colour selectors zero s1 s2 s1a s2a asat; alpha zero s1a s2a. */
static float sop2_factor(unsigned sel, bool alpha, uint32_t a, uint32_t b, unsigned byte)
{
    if (alpha)
        return sel == 1 ? byte_of(a, 3) : sel == 2 ? byte_of(b, 3) : 0.0f;
    switch (sel) {
    case 1:
        return byte_of(a, byte);
    case 2:
        return byte_of(b, byte);
    case 3:
        return byte_of(a, 3);
    case 4:
        return byte_of(b, 3);
    case 5:
        return fminf(byte_of(a, 3), 1.0f - byte_of(b, 3));
    default:
        return 0.0f;
    }
}
/* SOPWM's selectors zero 0, asat 1, s1 2, s1a 3, s2 6, s2a 7. ASAT is GL's
 * SRC_ALPHA_SATURATE: min(As, 1 - Ad) on colour bytes, 1 on the alpha byte (GL ES 2.0
 * table 4.1; measured on the Dell and the LOOX: every asat row's alpha byte is
 * the other term plus src's alpha times one). */
static float sopwm_factor(unsigned sel, uint32_t a, uint32_t b, unsigned byte)
{
    switch (sel) {
    case 1:
        if (byte == 3)
            return 1.0f;
        return fminf(byte_of(a, 3), 1.0f - byte_of(b, 3));
    case 2:
        return byte_of(a, byte);
    case 3:
        return byte_of(a, 3);
    case 6:
        return byte_of(b, byte);
    case 7:
        return byte_of(b, 3);
    default:
        return 0.0f;
    }
}
/* min and max take no factors. */
static float blend_op(unsigned op, float x, float fx, float y, float fy)
{
    return op == 0   ? x * fx + y * fy
           : op == 1 ? x * fx - y * fy
           : op == 2 ? fminf(x, y)
                     : fmaxf(x, y);
}

/* ---- execution ---------------------------------------------------------------- */

struct machine {
    struct sgx535_sim *sim;
    bool ok;
};

static void error(struct sgx535_sim *sim, const char *format, ...)
{
    va_list args;
    if (sim->error[0])
        return;
    va_start(args, format);
    vsnprintf(sim->error, sizeof(sim->error), format, args);
    va_end(args);
}

/* Between a sample's issue and the wdf nothing else reads or writes its result: when the texel
 * lands is not known. */
static void not_landing(struct sgx535_sim *sim, unsigned pixel, struct operand o)
{
    for (unsigned k = 0; k < sim->samples; k++)
        if (sim->landing[k].active[pixel] && o.kind == (sim->landing[k].pa ? K_PA : K_R) &&
            o.number == sim->landing[k].reg)
            error(sim, "%s%u is used while a sample lands in it", o.kind == K_PA ? "pa" : "r",
                  o.number);
}

static uint32_t *location(struct sgx535_sim *sim, unsigned pixel, struct operand o)
{
    struct sgx535_sim_pixel *p = &sim->pixel[pixel];
    not_landing(sim, pixel, o);
    switch (o.kind) {
    case K_R:
        return o.number < 128 ? &p->r[o.number] : NULL;
    case K_I:
        return &p->r[124 + o.number];
    case K_O:
        return &p->o[o.number];
    case K_PA:
        return &p->pa[o.number];
    case K_SA:
        return &sim->sa[o.number];
    default:
        return NULL;
    }
}

static uint32_t read(struct sgx535_sim *sim, unsigned pixel, struct operand o)
{
    uint32_t *at, v;
    if (o.kind == K_IMM)
        v = o.number;
    else if (o.kind == K_SPECIAL) {
        if (o.number == (0x40u | 16u))
            v = sim->pixel[pixel].g16;
        else if (o.number == (0x40u | 17u))
            v = sim->pipe;
        else if (o.number == 48)
            v = 0;
        else if (o.number == 52)
            v = 0x3f800000u;
        else if (o.number == 15)
            v = 0x3e800000u; /* 0.25 */
        else if (o.number == 56)
            v = 0xffffffffu; /* all ones (EMGD's COPY_INVERTED) */
        else {
            error(sim, "special register %u not modelled", o.number);
            v = 0;
        }
    } else if ((at = location(sim, pixel, o)))
        v = *at;
    else {
        error(sim, "operand bank not modelled");
        v = 0;
    }
    if (o.mod & 2)
        v &= 0x7fffffffu;
    if (o.mod & 1)
        v ^= 0x80000000u;
    return v;
}
/* F32 operands: a denormal reads as zero of its sign (Dell and LOOX: fmin
 * and fmax of -denormals give -0, fadd/fsub/flog/fmad treat them as zero). */
static float flush(float f)
{
    return fpclassify(f) == FP_SUBNORMAL ? copysignf(0.0f, f) : f;
}
static float readf(struct sgx535_sim *sim, unsigned pixel, struct operand o)
{
    return flush(sgx535_sim_f32(read(sim, pixel, o)));
}
static void write(struct sgx535_sim *sim, unsigned pixel, struct operand o, uint32_t v)
{
    uint32_t *at = location(sim, pixel, o);
    if (!at) {
        error(sim, "destination bank not modelled");
        return;
    }
    if (o.kind == K_R && sim->late[o.number])
        error(sim, "r%u is written while a sample reads it", o.number);
    *at = v;
}
static void writef(struct sgx535_sim *sim, unsigned pixel, struct operand o, float v)
{
    write(sim, pixel, o, sgx535_sim_bits(v));
}

static bool predicate(struct sgx535_sim *sim, unsigned pixel, unsigned pred, bool short_form)
{
    const bool *p = sim->pixel[pixel].p;
    if (sim->skip && sim->invalid[pixel])
        return false;
    if (short_form) {
        static const int map[] = {-1, 0, 1, -2};
        int m = map[pred];
        return m == -1 ? true : m == -2 ? !p[0] : p[m];
    }
    switch (pred) {
    case 0:
        return true;
    case 1:
    case 2:
    case 3:
    case 4:
        return p[pred - 1];
    case 5:
        return !p[0];
    case 6:
        return !p[1];
    default:
        error(sim, "predicate Pn not modelled");
        return false;
    }
}

static struct operand step(struct operand o, unsigned k)
{
    if (o.kind != K_SPECIAL && o.kind != K_IMM)
        o.number += k;
    return o;
}

/* TEST's sign (STST) and zero (ZTST) tests. An infinity counts by its sign and is no zero
 * (measured on GMA 500 and GMA 600). A float ALU's NaN result is neither negative,
 * positive nor zero, as an IEEE comparison with zero (only "non-zero" holds): both chips
 * read GT and GE false for every NaN of
 * fadd/fsub/fmul/fmin/fmax, NE true; its zero is either zero (unverified: a float test compares as
 * f == 0.0f). A bitwise ALU's word is tested by its bits (a NaN pattern with the
 * sign clear tests positive there), and its zero is the whole word (unverified: a
 * bitwise test reads the signed word: EQ word == 0, GE word >= 0, GE encoded as
 * zero OR positive like the float tests), so 0x80000000 is negative and non-zero there. */
static bool test_result(uint32_t result, unsigned stst, unsigned ztst, bool and_, bool float_alu)
{
    bool nan = float_alu && (result & 0x7f800000u) == 0x7f800000u && (result & 0x007fffffu);
    bool sign = result >> 31 & 1, zero = (result & (float_alu ? 0x7fffffffu : ~0u)) == 0;
    bool s = stst == 0 ? and_ : nan ? false : stst == 1 ? sign : !sign;
    bool z = ztst == 0 ? and_ : ztst == 1 ? zero : !zero;
    return and_ ? (s && z) : (s || z);
}

/* One gradient per quad (coarse): fdsx = top right - top left, fdsy = bottom left - top
 * left, for all four pixels (the comparison compiler's gradient definition; a Dell
 * run wrote the left column's fdsy to both columns). */
static float gradient(struct sgx535_sim *sim, unsigned pixel, struct operand o, bool y)
{
    (void)pixel;
    return readf(sim, y ? 2u : 1u, o) - readf(sim, 0u, o);
}

/* An IEEE half's F32 word: infinities and NaNs keep their sign and payload (mantissa << 13;
 * measured on the LOOX: 0xfe0f -> 0xffc1e000, not the host's default NaN). */
static uint32_t f16_word(uint32_t h)
{
    unsigned exponent = h >> 10 & 31u, mantissa = h & 1023u;
    float v;
    if (exponent == 31)
        return (h & 0x8000u) << 16 | 0x7f800000u | mantissa << 13;
    v = exponent == 0 ? ldexpf((float)mantissa, -24)
                      : ldexpf((float)(mantissa | 1024u), (int)exponent - 25);
    return sgx535_sim_bits(h & 0x8000u ? -v : v);
}

static float f16_float(uint32_t h)
{
    return sgx535_sim_f32(f16_word(h & 0xffffu));
}
/* Binary32 to binary16, nearest even: the model's choice for FMAD16 and UNPCKF16U8 (no source
 * states their rounding; PCK's scaled conversions are nearest). */
static uint32_t f16_bits(float x)
{
    const uint32_t sign = signbit(x) ? 0x8000u : 0u;
    const float a = fabsf(x);
    int e;
    if (a != a)
        return sign | 0x7e00u;
    if (a >= 65520.0f)
        return sign | 0x7c00u;
    if (a < 0x1p-14f) /* subnormal, in units of 2^-24 (1024 is the smallest normal's bits) */
        return sign | (uint32_t)nearbyintf(ldexpf(a, 24));
    frexpf(a, &e); /* a = m 2^e, m in [0.5, 1) */
    uint32_t m = (uint32_t)nearbyintf(ldexpf(a, 11 - e));
    if (m == 2048u)
        m = 1024u, e++;
    return sign | (uint32_t)(e + 14) << 10 | (m - 1024u);
}
static float f16_mod(float v, unsigned mod)
{
    if (mod & 2u)
        v = fabsf(v);
    return mod & 1u ? -v : v;
}

/* An F32 arithmetic result's word: every NaN the USSE computes is 0x7fffffff, whatever
 * the operands' payloads or signs (Dell and LOOX:
 * frsq and flog of negatives, frcp/frsq/flog/fexp/fmad/ffrc of NaNs, inf x 0). The host's
 * default NaN is 0xffc00000. MIN and MAX select an operand and are not arithmetic. */
static uint32_t arithmetic_bits(float r)
{
    return r != r ? 0x7fffffffu : sgx535_sim_bits(flush(r));
}
float sgx535_sim_multiply_add(float a, float b, float c)
{
    a = flush(a), b = flush(b), c = flush(c);
    const uint32_t x = sgx535_sim_bits(a), y = sgx535_sim_bits(b), z = sgx535_sim_bits(c);
    if (!sgx535_f32_plain(x) || !sgx535_f32_plain(y) || !sgx535_f32_plain(z))
        return (float)(a * b) + c;
    const float product = flush(sgx535_sim_f32(sgx535_f32_product(x, y)));
    return isinf(product) ? product
                          : flush(sgx535_sim_f32(sgx535_f32_sum(sgx535_sim_bits(product), z)));
}
/* MIN and MAX select an operand: a NaN one yields the other, two NaNs the second (src2)
 * unchanged; denormals read as signed zeros. Measured on GMA 500 and GMA 600, in both orders. */
static float select_min_max(float a, float b, bool max)
{
    if (b != b)
        return a != a ? b : a;
    if (a != a)
        return b;
    if (a == b) /* zeros: -0 is below +0 (fmin(+0, -0) = -0, fmax(-0, +0) = +0) */
        return (signbit(a) != 0) == max ? b : a;
    return max ? (b > a ? b : a) : (b < a ? b : a);
}

/* ldld and stld, AMODE local: one dword at base + (offset >> 16) x instance + (offset & 0xffff).
 * A load is never predicated (an erratum of the core) and bypasses the cache; the offset is
 * a register (an immediate one is another); the stores of earlier instructions are fenced
 * first (idf, then wdf). */
static void local_access(struct sgx535_sim *sim, uint32_t w0, uint32_t w1)
{
    const bool load = w1 >> 27 == 29;
    const struct operand base = src0(w0, w1, 18), offset = src1(w0, w1);
    uint32_t staged[4], index[4];
    bool active[4];
    if (load && BITS(w1, 26, 24)) {
        error(sim, "predicated ldld");
        return;
    }
    if ((load || sgx535_sim_core == 545) && !(memory_word(w1) & LD_BPCACHE)) {
        error(sim, "%s without bpcache", load ? "ldld" : "stld");
        return;
    }
    if (offset.kind != K_R) {
        error(sim, "local access offset is not a register");
        return;
    }
    if (load && sim->store_state) {
        error(sim, "ldld while a local store is not fenced by idf and wdf");
        return;
    }
    if (load && sim->loads == sizeof(sim->load) / sizeof(sim->load[0])) {
        error(sim, "more than four local loads in flight");
        return;
    }
    for (unsigned pixel = 0; pixel < 4; pixel++) {
        const uint32_t o = read(sim, pixel, offset);
        const uint32_t address =
            read(sim, pixel, base) + (o >> 16) * sim->instance[pixel] + (o & 0xffffu);
        active[pixel] = predicate(sim, pixel, BITS(w1, 26, 24), false);
        index[pixel] = (address - sim->local_base) / 4u;
        /* an address below the base wraps to an index past any area */
        if (active[pixel] && ((address & 3u) || index[pixel] >= sim->local_words)) {
            error(sim, "local access at %08x outside the %u dwords at %08x", address,
                  sim->local_words, sim->local_base);
            return;
        }
        if (active[pixel])
            staged[pixel] = load ? sim->local[index[pixel]]
                                 : read(sim, pixel, (struct operand){K_R, BITS(w0, 6, 0), 0});
    }
    if (load) { /* the value arrives at the wdf */
        sim->load[sim->loads].reg = (uint8_t)BITS(w0, 27, 21);
        for (unsigned pixel = 0; pixel < 4; pixel++) {
            sim->load[sim->loads].active[pixel] = active[pixel];
            sim->load[sim->loads].value[pixel] = staged[pixel];
            if (active[pixel])
                write(sim, pixel, (struct operand){K_R, BITS(w0, 27, 21), 0},
                      SGX535_SIM_LOCAL_LOAD_MARKER);
        }
        sim->loads++;
        return;
    }
    for (unsigned pixel = 0; pixel < 4; pixel++)
        if (active[pixel])
            sim->local[index[pixel]] = staged[pixel];
    sim->store_state = 1;
}
/* stad: one dword at the base's address, every active pixel's to the same one (the witness);
 * fenced before the end like a local store. */
static void absolute_store(struct sgx535_sim *sim, uint32_t w0, uint32_t w1)
{
    for (unsigned pixel = 0; pixel < 4; pixel++) {
        if (!predicate(sim, pixel, BITS(w1, 26, 24), false))
            continue;
        const uint32_t address = read(sim, pixel, src0(w0, w1, 18)),
                       index = (address - sim->store_base) / 4u;
        if ((address & 3u) || index >= sim->store_words) {
            error(sim, "stad at %08x outside the %u dwords at %08x", address, sim->store_words,
                  sim->store_base);
            return;
        }
        sim->store[index] = read(sim, pixel, (struct operand){K_R, BITS(w0, 6, 0), 0});
    }
    sim->store_state = 1;
}
/* wdf: the local loads in flight have returned. */
static void loads_arrive(struct sgx535_sim *sim)
{
    for (unsigned k = 0; k < sim->loads; k++)
        for (unsigned pixel = 0; pixel < 4; pixel++)
            if (sim->load[k].active[pixel])
                write(sim, pixel, (struct operand){K_R, sim->load[k].reg, 0},
                      sim->load[k].value[pixel]);
    sim->loads = 0;
}
/* wdf: the fetches in flight have returned. */
static void fetches_arrive(struct sgx535_sim *sim)
{
    for (unsigned k = 0; k < sim->fetches; k++)
        for (unsigned pixel = 0; pixel < 4; pixel++)
            for (unsigned c = 0; c < 4 && sim->fetch[k].active[pixel]; c++)
                write(sim, pixel,
                      (struct operand){sim->fetch[k].pa ? K_PA : K_R, sim->fetch[k].reg + c, 0},
                      sim->fetch[k].value[pixel][c]);
    sim->fetches = 0;
}
/* wdf: the samples in flight have landed. */
static void samples_arrive(struct sgx535_sim *sim)
{
    memset(sim->late, 0, sizeof(sim->late));
    const unsigned samples = sim->samples;
    sim->reads = sim->samples = 0;
    for (unsigned k = 0; k < samples; k++)
        for (unsigned pixel = 0; pixel < 4; pixel++)
            if (sim->landing[k].active[pixel])
                write(sim, pixel,
                      (struct operand){sim->landing[k].pa ? K_PA : K_R, sim->landing[k].reg, 0},
                      sim->landing[k].value[pixel]);
}

static void execute(struct sgx535_sim *sim, uint32_t w0, uint32_t w1, int32_t *branch)
{
    unsigned op = w1 >> 27, pixel;
    uint32_t staged[4][16];
    bool active[4];
    *branch = 0;
    switch (op) {
    case 0:
    case 1:
    case 3:
    case 4: { /* float: compute all pixels, then write (gradients read neighbours) */
        unsigned op2 = BITS(w1, 10, 9), count = iterations(w1);
        struct operand d = dst(w0, w1, true), a = float_src0(w0, w1), b = src1(w0, w1),
                       c = src2(w0, w1);
        b.mod = BITS(w1, 6, 5), c.mod = BITS(w1, 4, 3);
        if (!count) {
            error(sim, "write-mask form not modelled");
            return;
        }
        if (op == 4 && d.kind == b.kind && d.number < b.number + count &&
            b.number < d.number + count) {
            error(sim, "a gradient writes its own source");
            return;
        }
        for (pixel = 0; pixel < 4; pixel++) {
            active[pixel] = predicate(sim, pixel, BITS(w1, 26, 24), false);
            for (unsigned k = 0; k < count; k++) {
                const bool unary = op == 1 || op == 4; /* src2 is not read */
                float x = readf(sim, pixel, step(b, k)),
                      y = unary ? 0.0f : readf(sim, pixel, step(c, k)), r;
                if (op == 0 && op2 == 0)
                    r = sgx535_sim_multiply_add(readf(sim, pixel, step(a, k)), x, y);
                else if (op == 0 && op2 == 3)
                    /* x - floor(y) rounded as FMAD rounds a sum: it gives all 564 fractions read on
                     * GMA 500 and GMA 600, not as the only rule; the nearest F32 does not */
                    r = sgx535_sim_multiply_add(x, 1.0f, -floorf(y));
                else if (op == 1)
                    r = op2 == 0   ? 1.0f / x
                        : op2 == 1 ? 1.0f / sqrtf(x)
                        : op2 == 2 ? log2f(x)
                                   : exp2f(x);
                else if (op == 3 && sgx535_sim_core == 545) {
                    /* fmaxmin: max(min(a, y), x); fminmax: min(max(a, x), y) */
                    const float z = readf(sim, pixel, step(a, k));
                    r = op2 ? select_min_max(select_min_max(z, x, true), y, false)
                            : select_min_max(select_min_max(z, y, false), x, true);
                } else if (op == 3)
                    r = select_min_max(x, y, op2 != 0);
                else
                    r = gradient(sim, pixel, step(b, k), op2 == 1);
                staged[pixel][k] = op == 3 ? sgx535_sim_bits(r) : arithmetic_bits(r);
            }
        }
        for (pixel = 0; pixel < 4; pixel++)
            for (unsigned k = 0; k < count && active[pixel]; k++)
                write(sim, pixel, step(d, k), staged[pixel][k]);
        return;
    }
    case 2: { /* fdp: the sum over the repeat of src1[k] x src2[k] (the comparison compiler's
               * IFDP_RPT: two sources per iteration), written once, to the last iteration's
               * destination dst + repeat - 1 (Dell and LOOX: r3 of a repeat3
               * to r1; r1 and r2 keep their words) */
        unsigned count = iterations(w1);
        struct operand d = dst(w0, w1, true), b = src1(w0, w1), c = src2(w0, w1);
        b.mod = BITS(w1, 6, 5), c.mod = BITS(w1, 4, 3);
        if (!count || BITS(w1, 10, 9)) {
            error(sim, "fdp form not modelled");
            return;
        }
        for (pixel = 0; pixel < 4; pixel++) {
            float sum = 0.0f;
            active[pixel] = predicate(sim, pixel, BITS(w1, 26, 24), false);
            for (unsigned k = 0; k < count; k++)
                sum = flush(sum +
                            flush(readf(sim, pixel, step(b, k)) * readf(sim, pixel, step(c, k))));
            staged[pixel][0] = arithmetic_bits(sum);
        }
        for (pixel = 0; pixel < 4; pixel++)
            if (active[pixel])
                write(sim, pixel, step(d, count - 1u), staged[pixel][0]);
        return;
    }
    case 5: /* mov, movc: the condition of readf(), whose denormals are zeros; a NaN meets ne0 alone */
        for (pixel = 0; pixel < 4; pixel++) {
            bool first = true;
            if (BITS(w1, 10, 8)) {
                const float x = readf(sim, pixel, src0(w0, w1, 99));
                first = w1 >> 22 & 1 ? (w1 >> 7 & 1 ? x >= 0.0f : x < 0.0f)
                                     : (w1 >> 7 & 1 ? x != 0.0f : x == 0.0f);
            }
            staged[pixel][0] = read(sim, pixel, first ? src1(w0, w1) : src2(w0, w1));
        }
        for (pixel = 0; pixel < 4; pixel++)
            if (predicate(sim, pixel, BITS(w1, 26, 24), false))
                write(sim, pixel, dst(w0, w1, true), staged[pixel][0]);
        return;
    case 6: { /* fmad16: per F16 half, the product rounded to F16, then the sum (the model's choice;
               * fusion and rounding are not in the sources) */
        unsigned count = iterations(w1);
        struct operand d = dst(w0, w1, true), a = float_src0(w0, w1), b = src1(w0, w1),
                       c = src2(w0, w1);
        b.mod = BITS(w1, 6, 5), c.mod = BITS(w1, 4, 3);
        if (!count || BITS(w1, 10, 9)) {
            error(sim, "fmad16 form not modelled");
            return;
        }
        for (pixel = 0; pixel < 4; pixel++) {
            active[pixel] = predicate(sim, pixel, BITS(w1, 26, 24), false);
            for (unsigned k = 0; k < count; k++) {
                const uint32_t x = read(sim, pixel, step(a, k)), y = read(sim, pixel, step(b, k)),
                               z = read(sim, pixel, step(c, k));
                staged[pixel][k] = 0;
                for (unsigned half = 0; half < 32u; half += 16u) {
                    const float p = f16_float(f16_bits(f16_mod(f16_float(x >> half), a.mod) *
                                                       f16_mod(f16_float(y >> half), b.mod)));
                    staged[pixel][k] |= f16_bits(p + f16_mod(f16_float(z >> half), c.mod)) << half;
                }
            }
        }
        for (pixel = 0; pixel < 4; pixel++)
            for (unsigned k = 0; k < count && active[pixel]; k++)
                write(sim, pixel, step(d, k), staged[pixel][k]);
        return;
    }
    case 8: { /* pck / unpck */
        unsigned srcf = BITS(w1, 11, 9), dstf = BITS(w1, 8, 6), mask = BITS(w1, 5, 2),
                 lane = BITS(w0, 17, 16), lane2 = BITS(w0, 15, 14);
        for (pixel = 0; pixel < 4; pixel++) {
            struct operand d = dst(w0, w1, true);
            uint32_t v;
            if (!predicate(sim, pixel, BITS(w1, 26, 24), false))
                continue;
            if (srcf == 6 && dstf == 3) { /* F32 -> U16, saturated, the low half */
                float f = readf(sim, pixel, src1(w0, w1));
                uint32_t *at = location(sim, pixel, d);
                v = f != f || f < 0.0f ? 0u : f > 65535.0f ? 65535u : (uint32_t)lrintf(f);
                if (!at || mask != 3) {
                    error(sim, "pack mask %u not modelled", mask);
                    return;
                }
                *at = (*at & 0xffff0000u) | v;
                continue;
            }
            if (srcf == 0 && dstf == 5) { /* U8 lanes -> F16 halves [0, 1]: src1 low, src2 high */
                if (mask != 15u) {
                    error(sim, "unpckf16u8 mask %u not modelled", mask);
                    return;
                }
                const uint32_t lo = read(sim, pixel, src1(w0, w1)) >> (8u * lane) & 0xffu,
                               hi = read(sim, pixel, src2(w0, w1)) >> (8u * lane2) & 0xffu;
                write(sim, pixel, d,
                      f16_bits((float)lo / 255.0f) | f16_bits((float)hi / 255.0f) << 16);
                continue;
            }
            if (srcf == 0) { /* U8 lane -> F32 [0, 1] */
                v = read(sim, pixel, src1(w0, w1)) >> (8u * lane) & 0xffu;
                writef(sim, pixel, d, (float)v / 255.0f);
                continue;
            }
            if (dstf == 6 && srcf >= 3 && srcf <= 5) { /* the 16 bits from byte LANE: U16, with
                                                         * SCALE [0, 1], S16 or F16 */
                v = read(sim, pixel, src1(w0, w1)) >> (8u * lane) & 0xffffu;
                if (srcf == 3)
                    writef(sim, pixel, d, w0 >> 18 & 1 ? (float)v / 65535.0f : (float)v);
                else if (srcf == 4)
                    writef(sim, pixel, d, (float)(int16_t)v);
                else
                    write(sim, pixel, d, f16_word(v));
                continue;
            }
            /* The written bytes take src1 and src2 in turn from the lowest: one or two bytes
             * src1 into the lower, src2 into the higher; all four src1, src2, src1, src2
             * (Dell and LOOX: bytemask1111 of 0.2 and 0.6 wrote 0x99339933).
             * Both sources are read before the destination is written (as
             * every instruction here stages its results): the epilogue packs
             * COLOR0's R from pa0 into pa0 itself (fs_epilogue.c pack). */
            {
                uint32_t *at = location(sim, pixel, d);
                const bool two = (mask & (mask - 1u)) != 0;
                /* F16: the half at byte offset lane (0 or 2) of each source */
                const bool f16 = srcf == 5;
                const uint32_t w[2] = {read(sim, pixel, src1(w0, w1)),
                                       two ? read(sim, pixel, src2(w0, w1)) : 0u};
                const float in[2] = {
                    f16 ? f16_float(w[0] >> (8u * lane)) : flush(sgx535_sim_f32(w[0])),
                    f16 ? f16_float(w[1] >> (8u * lane2)) : flush(sgx535_sim_f32(w[1]))};
                unsigned n = 0;
                if (!at || mask == 0 || mask == 7 || mask == 11 || mask == 13 || mask == 14) {
                    error(sim, "pack mask %u not modelled", mask);
                    return;
                }
                for (unsigned byte = 0; byte < 4; byte++) {
                    float f, c;
                    if (!(mask >> byte & 1u))
                        continue;
                    f = in[n++ & 1u];
                    c = f != f ? 0.0f : f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
                    /* the exact product rounded to nearest (never a tie for an F32 c): the
                     * Dell and the LOOX pack (k + 0.5)/255's nearest floats to the
                     * byte nearer c x 255, not to the F32 product's even neighbour */
                    v = (uint32_t)lrint((double)c * 255.0);
                    *at = (*at & ~(0xffu << (8u * byte))) | v << (8u * byte);
                }
            }
        }
        return;
    }
    case 9: { /* test */
        unsigned sel = BITS(w0, 19, 18), alu = BITS(w0, 17, 14);
        for (pixel = 0; pixel < 4; pixel++) {
            uint32_t x = read(sim, pixel, src1(w0, w1)), y = read(sim, pixel, src2(w0, w1)), r;
            if (!predicate(sim, pixel, BITS(w1, 26, 24), false))
                continue;
            if (sel == 0) {
                float a = flush(sgx535_sim_f32(x)), b = flush(sgx535_sim_f32(y));
                r = alu == 0    ? arithmetic_bits(a + b)
                    : alu == 14 ? arithmetic_bits(a - b)
                    : alu == 13 ? arithmetic_bits(a * b + 0.0f) /* a zero product is +0 */
                                : sgx535_sim_bits(select_min_max(a, b, alu != 9));
            } else
                r = alu == 0 ? x & y : alu == 1 ? x | y : x ^ y;
            sim->pixel[pixel].p[BITS(w1, 3, 2)] =
                test_result(r, BITS(w1, 11, 10), BITS(w1, 9, 8), w1 >> 7 & 1, sel == 0);
            if (w0 >> 20 & 1)
                write(sim, pixel, dst(w0, w1, true), r);
        }
        return;
    }
    case 10:
    case 11: /* and, or, xor; SRC2INV */
        for (pixel = 0; pixel < 4; pixel++) {
            uint32_t x = read(sim, pixel, src1(w0, w1)), y = read(sim, pixel, src2(w0, w1));
            if (w1 >> 11 & 1)
                y = ~y;
            if (predicate(sim, pixel, BITS(w1, 26, 24), false))
                write(sim, pixel, dst(w0, w1, true),
                      op == 11        ? x ^ y
                      : (w1 >> 3 & 1) ? x | y
                                      : x & y);
        }
        return;
    case 16:
    case 18: { /* sop2 (colour bytes by CSEL, alpha by ASEL), sopwm (written bytes) */
        for (pixel = 0; pixel < 4; pixel++) {
            uint32_t a = read(sim, pixel, src1(w0, w1)), b = read(sim, pixel, src2(w0, w1));
            uint32_t *at = location(sim, pixel, dst(w0, w1, true)), r;
            if (!predicate(sim, pixel, BITS(w1, 26, 25), true))
                continue;
            if (!at) {
                error(sim, "sop2 destination");
                return;
            }
            if (op == 16 && BITS(w0, 20, 20) | BITS(w0, 15, 14)) {
                error(sim, "sop2 source modifiers not modelled");
                return;
            }
            r = *at;
            for (unsigned byte = 0; byte < 4; byte++) {
                bool alpha = byte == 3;
                float f1, f2, v;
                unsigned cop;
                if (op == 16) {
                    unsigned s1sel = alpha ? BITS(w1, 21, 20) : BITS(w1, 8, 6);
                    unsigned s2sel = alpha ? BITS(w1, 10, 9) : BITS(w1, 5, 3);
                    unsigned m1 = alpha ? BITS(w1, 11, 11) : BITS(w1, 24, 24);
                    unsigned m2 = alpha ? BITS(w1, 2, 2) : BITS(w1, 15, 15);
                    f1 = sop2_factor(s1sel, alpha, a, b, byte);
                    f2 = sop2_factor(s2sel, alpha, a, b, byte);
                    f1 = m1 ? 1.0f - f1 : f1;
                    f2 = m2 ? 1.0f - f2 : f2;
                    cop = alpha ? BITS(w0, 17, 16) : BITS(w0, 19, 18);
                } else {
                    /* WRITEMASK 14:11: A 11, B 12, G 13, R 14 */
                    static const unsigned bit[4] = {12, 13, 14, 11};
                    if (!(w1 >> bit[byte] & 1u))
                        continue;
                    f1 = sopwm_factor(BITS(w1, 8, 6), a, b, byte);
                    f2 = sopwm_factor(BITS(w1, 5, 3), a, b, byte);
                    f1 = (w1 >> 24 & 1) ? 1.0f - f1 : f1;
                    f2 = (w1 >> 15 & 1) ? 1.0f - f2 : f2;
                    cop = alpha ? BITS(w1, 10, 9) : BITS(w1, 21, 20);
                }
                v = blend_op(cop, byte_of(a, byte), f1, byte_of(b, byte), f2);
                r = (r & ~(0xffu << (8u * byte))) | to_byte(v) << (8u * byte);
            }
            *at = r;
        }
        return;
    }
    case 21: /* imae: the low half of src0 times that of src1 (#4 or a temporary), plus an SA word */
        for (pixel = 0; pixel < 4; pixel++) {
            const struct operand factor = (w1 | SKIPINV) == IMAE_IMM4
                                              ? src1(w0, w1)
                                              : (struct operand){K_R, BITS(w0, 13, 7), 0};
            if (sim->skip && sim->invalid[pixel])
                continue;
            write(sim, pixel, dst(w0, w1, true),
                  (read(sim, pixel, (struct operand){K_R, BITS(w0, 20, 14), 0}) & 0xffffu) *
                          (read(sim, pixel, factor) & 0xffffu) +
                      read(sim, pixel, src2(w0, w1)));
        }
        return;
    case 29: /* ldad.fetch4: four dwords from one past the address, which arrive at the wdf; else
              * ldld */
        if ((w1 | SKIPINV) != LDAD_FETCH4) {
            local_access(sim, w0, w1);
            return;
        }
        if (sim->fetches == sizeof(sim->fetch) / sizeof(sim->fetch[0])) {
            error(sim, "more than %u fetches in flight", sim->fetches);
            return;
        }
        for (pixel = 0; pixel < 4; pixel++) {
            sim->fetch[sim->fetches].active[pixel] = false;
            if (sim->skip && sim->invalid[pixel])
                continue;
            const uint32_t address = read(sim, pixel, (struct operand){K_R, BITS(w0, 20, 14), 0});
            const uint32_t at = (address - sim->memory_base) / 4u + 1u;
            struct operand d = dst(w0, w1, true);
            if ((address & 3u) || address < sim->memory_base || at + 4u > sim->memory_words) {
                error(sim, "ldad at %08x outside the %u dwords at %08x", address, sim->memory_words,
                      sim->memory_base);
                return;
            }
            if (d.kind != K_R && d.kind != K_PA) {
                error(sim, "ldad into another bank than r and pa");
                return;
            }
            sim->fetch[sim->fetches].reg = (uint8_t)d.number;
            sim->fetch[sim->fetches].pa = d.kind == K_PA;
            sim->fetch[sim->fetches].active[pixel] = true;
            for (unsigned k = 0; k < 4; k++) {
                sim->fetch[sim->fetches].value[pixel][k] = sim->memory[at + k];
                write(sim, pixel, step(d, k), SGX535_SIM_FETCH_MARKER);
            }
        }
        sim->fetches++;
        return;
    case 30:
        if (absolute_store_word(w0, w1))
            absolute_store(sim, w0, w1);
        else
            local_access(sim, w0, w1);
        return;
    case 28: { /* smp: the result words hold the marker until the wdf (on drc0, up to seven reads
                * in flight) */
        unsigned dim = BITS(w1, 11, 10) + 1u, first = sim->samples;
        struct operand coord = src0(w0, w1, 18), state = src1(w0, w1);
        if (sim->reads == 7) {
            error(sim, "an eighth read in flight on the DRC");
            return;
        }
        sim->reads++;
        memset(&sim->landing[first], 0, 2u * sizeof(sim->landing[0]));
        for (pixel = 0; pixel < 4; pixel++) {
            float c[3] = {0, 0, 0};
            uint32_t word;
            if (!predicate(sim, pixel, BITS(w1, 26, 24), false))
                continue;
            for (unsigned k = 0; k < dim; k++)
                c[k] = readf(sim, pixel, step(coord, k));
            /* The host tests mark texture state words as 0x7e000000 | sampler << 4 |
             * plane << 2 | word, with bit 16 for a gamma read's two result words. */
            word = read(sim, pixel, state);
            for (unsigned k = 1; k < (sgx535_sim_core == 535 ? 3u : 4u); k++)
                if (read(sim, pixel, step(state, k)) != (word | k)) {
                    error(sim, "smp state is not one texture's words in order");
                    return;
                }
            if ((word & 0xff000000u) != 0x7e000000u) {
                error(sim, "smp state is not a test texture");
                return;
            }
            for (unsigned k = 1; k < 3; k++)
                not_landing(sim, pixel, step(state, k));
            if (sgx535_sim_core == 545 && dim == 3 && BITS(w1, 9, 8) && w1 >> 16 & 1u) {
                error(sim, "a LOD beside three coordinates that is in no register");
                return;
            }
            sim->smp_pixel = pixel, sim->smp_lodm = BITS(w1, 9, 8);
            sim->smp_lod = sim->smp_lodm ? readf(sim, pixel, src2(w0, w1)) : 0.0f;
            for (unsigned k = 0; sim->smp_lodm == 3u && k < 4u; k++)
                sim->smp_grad[k] = readf(sim, pixel, step(src2(w0, w1), k));
            for (unsigned k = 0; k <= (word >> 16 & 1u); k++) {
                write(sim, pixel,
                      (struct operand){w1 >> 7 & 1 ? K_PA : K_R, BITS(w0, 27, 21) + k, 0},
                      SGX535_SIM_SAMPLE_MARKER);
                sim->landing[first + k].reg = (uint8_t)(BITS(w0, 27, 21) + k);
                sim->landing[first + k].pa = w1 >> 7 & 1;
                sim->landing[first + k].active[pixel] = true;
                sim->landing[first + k].value[pixel] = sim->sample(
                    sim->sample_data, (word >> 4) & 0x3fu, ((word >> 2) & 3u) + k, c, dim);
                if (first + k + 1u > sim->samples)
                    sim->samples = first + k + 1u;
            }
        }
        for (unsigned k = 0; sgx535_sim_core == 545 && k < 8; k++) {
            const unsigned lodm = BITS(w1, 9, 8);
            const struct operand from = step(k < 4 ? state : src2(w0, w1), k % 4u);
            if (from.kind != K_R || (k >= 4 && lodm != 3 && (k > 4 || !lodm || dim < 3)))
                continue;
            sim->late[from.number] = true;
            if (!(w1 >> 7 & 1) && from.number == BITS(w0, 27, 21))
                error(sim, "a sample writes r%u, which it reads until its result", from.number);
        }
        return;
    }
    case 31: {
        unsigned opcat = BITS(w1, 21, 20);
        if (phase_word(w1)) {
            sim->next.at = w0, sim->next.temps = 4u * BITS(w1, 7, 0);
            sim->next.wait = (uint8_t)BITS(w1, 10, 8);
            return;
        }
        if (opcat == 0) {
            unsigned op2 = BITS(w1, 8, 6), pred = BITS(w1, 26, 24);
            bool taken[4];
            if (op2 == 5)
                return;
            if (sim->reads) {
                error(sim, "a branch with a read in flight");
                return;
            }
            for (pixel = 0; pixel < 4; pixel++)
                taken[pixel] = predicate(sim, pixel, pred, false);
            if (taken[0] != taken[1] || taken[0] != taken[2] || taken[0] != taken[3]) {
                error(sim, "branch predicate differs between pixels");
                return;
            }
            const uint32_t pc = sgx535_sim_core == 535 ? 0xfffu : 0x3ffffu;
            if (op2 == 1 && taken[0])
                *branch = (int32_t)(w0 & pc) - ((w0 & pc) > pc / 2u ? (int32_t)pc + 1 : 0);
            else if (op2 != 1) {
                error(sim, "flow control not modelled");
            }
            return;
        }
        if (opcat == 2 && vertex_emit(w0, w1)) {
            const bool mte = w0 >> 21 & 1;
            if (mte ? !sim->buffered || sim->sent : sim->buffered)
                error(sim, "the outputs go to the vertex buffer once and then to the MTE once");
            sim->buffered = true, sim->sent = mte;
            return;
        }
        if (opcat == 2 && BITS(w1, 26, 24) == 1) { /* wdf: samples, loads and fetches arrive */
            sim->store_state = sim->store_state == 2 ? 0 : sim->store_state;
            loads_arrive(sim);
            fetches_arrive(sim);
            samples_arrive(sim);
            return;
        }
        if (opcat == 2 && BITS(w1, 26, 24) == 0) { /* idf: the stores reach memory, then wdf */
            if (BITS(w1, 15, 14))
                error(sim, "idf path %u not modelled", BITS(w1, 15, 14));
            else
                sim->store_state = sim->store_state == 1 ? 2 : sim->store_state;
            return;
        }
        if (opcat == 3) { /* pcoeff: nothing modelled; atst8: alpha test; depthf: depth */
            unsigned op2 = BITS(w1, 26, 24);
            for (pixel = 0; pixel < 4 && op2; pixel++) {
                struct sgx535_sim_pixel *px = &sim->pixel[pixel];
                uint32_t colour = read(sim, pixel, src0(w0, w1, 19));
                uint32_t state1 = read(sim, pixel, src2(w0, w1));
                if (!predicate(sim, pixel, BITS(w1, 10, 9), true)) {
                    px->discarded = true; /* a punch-through pixel without its test */
                    continue;
                }
                if (op2 == 3) {
                    px->depth = sgx535_sim_f32(colour);
                    continue;
                }
                {
                    unsigned alpha = colour >> 24, ref = state1 >> 24, func = BITS(state1, 15, 13);
                    bool pass = func == 0   ? false
                                : func == 1 ? alpha < ref
                                : func == 2 ? alpha == ref
                                : func == 3 ? alpha <= ref
                                : func == 4 ? alpha > ref
                                : func == 5 ? alpha != ref
                                : func == 6 ? alpha >= ref
                                            : true;
                    /* without feedback (bit 3) the verdict goes only to the predicate the
                     * test writes (enable bit 6, number 8:7) */
                    if (!BITS(w1, 3, 3))
                        px->discarded |= !pass;
                    if (BITS(w1, 6, 6))
                        px->p[BITS(w1, 8, 7)] = pass;
                    write(sim, pixel, dst(w0, w1, false), colour);
                }
            }
            return;
        }
        if (opcat == 2 && BITS(w1, 26, 24) == 4) {
            uint32_t value = (w0 & 0x1fffffu) | BITS(w1, 8, 4) << 21 | BITS(w1, 17, 12) << 26;
            for (pixel = 0; pixel < 4; pixel++)
                write(sim, pixel, dst(w0, w1, false), value);
            return;
        }
        error(sim, "special %08x %08x not modelled", w0, w1);
        return;
    }
    default:
        error(sim, "opcode %u not modelled", op);
    }
}

bool sgx535_sim_run(struct sgx535_sim *sim, const uint32_t *words, uint32_t count)
{
    uint32_t pc = 0;
    unsigned limit = sim->max_steps ? sim->max_steps : 100000u;
    sim->error[0] = 0;
    sim->steps = 0;
    sim->store_state = 0;
    sim->loads = 0;
    sim->reads = sim->samples = 0;
    while (pc < count) {
        uint32_t w0 = words[2 * pc], w1 = words[2 * pc + 1];
        int32_t branch;
        bool end;
        char text[160];
        if (++sim->steps > limit) {
            error(sim, "more than %u steps", limit);
            return false;
        }
        if (!sgx535_sim_text(w0, w1, text, sizeof(text))) {
            error(sim, "word %u (%08x %08x) not decoded", pc, w0, w1);
            return false;
        }
        sim->skip = (w1 & SKIPINV) && (w1 >> 27) != 31;
        execute(sim, w0, w1, &branch);
        if (sim->error[0])
            return false;
        /* END: bit 18 where the family has it (not smp, test, the loads and stores or vistest
         * src0). */
        end = (w1 >> 18 & 1) && (w1 >> 27) != 28 && (w1 >> 27) != 9 && (w1 >> 27) != 29 &&
              (w1 >> 27) != 30 &&
              !((w1 >> 27) == 31 && BITS(w1, 21, 20) == 0 && BITS(w1, 8, 6) != 5);
        if (phase_word(w1))
            end = w1 >> 19 & 1;
        if (end && sim->store_state) {
            error(sim, "the program ends with a local store not fenced by idf and wdf");
            return false;
        }
        if (end && sim->loads) {
            error(sim, "the program ends with local loads not waited for");
            return false;
        }
        if (end && sim->fetches) {
            error(sim, "the program ends with a fetch not waited for");
            return false;
        }
        if (end && sim->reads) {
            error(sim, "the program ends with a read in flight");
            return false;
        }
        if (end)
            return true;
        pc = branch ? (uint32_t)((int32_t)pc + branch) : pc + 1u;
    }
    error(sim, "ran off the end at %u", pc);
    return false;
}

bool sgx535_sim_run_phases(struct sgx535_sim *sim, const uint32_t *words, uint32_t count,
                           uint32_t temps, unsigned *phases)
{
    uint32_t at = 0;
    unsigned n = 0, steps = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t w0 = words[2 * i], w1 = words[2 * i + 1];
        const bool opens = phase_word(w1);
        if (opens ? w0 && (i || BITS(w1, 10, 8) == 7)
                  : w1 >> 27 == 31 && !BITS(w1, 21, 20) && !BITS(w1, 8, 6)) {
            sim->error[0] = 0;
            error(sim, "a place in the program at %u", i);
            return false;
        }
    }
    for (;;) {
        char text[160] = "";
        if (n == 3 || at >= count ||
            !sgx535_sim_text(words[2 * at], words[2 * at + 1], text, 160) ||
            strncmp(text, "phase", 5)) {
            sim->error[0] = 0;
            error(sim, "no phase opens at %u", at);
            return false;
        }
        for (unsigned p = 0; p < 4 && n; p++) {
            for (unsigned r = 0; r < 128; r++)
                sim->pixel[p].r[r] = SGX535_SIM_SAMPLE_MARKER;
            memset(sim->pixel[p].p, 0, sizeof(sim->pixel[p].p));
        }
        for (uint32_t i = at; i < count; i++) {
            const char *r = sgx535_sim_text(words[2 * i], words[2 * i + 1], text, 160) ? text : "";
            const char *pa = r;
            bool wrong = n && strstr(r, "br ");
            if (i > at && !strncmp(text, "phase", 5))
                break;
            while ((r = strstr(r, " r")) != NULL)
                wrong |= (r += 2)[0] >= '0' && r[0] <= '9' && strtoul(r, NULL, 10) >= temps;
            while ((pa = strstr(pa, " pa")) != NULL)
                wrong |= strtoul(pa += 3, NULL, 10) >= 96;
            if (wrong) {
                sim->error[0] = 0;
                error(sim, "%s in phase %u with %u temporaries, at %u", text, n, temps, i);
                return false;
            }
        }
        const bool run = sgx535_sim_run(sim, words + 2 * at, count - at);
        sim->steps = steps += sim->steps;
        if (!run)
            return false;
        n++;
        if (phases)
            *phases = n;
        if (sim->next.wait == 7)
            return true;
        if (sim->next.wait != (sim->buffered ? 2u : 1u)) {
            error(sim, "phase %u waits for the wrong answer", n);
            return false;
        }
        at = sim->next.at, temps = sim->next.temps;
    }
}
