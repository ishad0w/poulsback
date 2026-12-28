// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Vertex program, vertex PDS and SECONDARY PDS words (docs/internals/compiler/vertex.md). */
#include "poulsback_selfcheck.h"
#include "sgx535_vertex_dma.h"
#include "sgx535_vertex_nir.h"
#include "sgx535_vertex_use.h"
#include "sgx535_use_encode.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum bank { TEMP, OUTPUT, PRIMARY, SECONDARY };
static const struct {
    uint8_t use, sources;
} opcode[] = {
    [SGX535_VERTEX_MAD] = {SGX535_USE_FMAD, 3}, [SGX535_VERTEX_MIN] = {SGX535_USE_FMIN, 2},
    [SGX535_VERTEX_MAX] = {SGX535_USE_FMAX, 2}, [SGX535_VERTEX_RCP] = {SGX535_USE_FRCP, 1},
    [SGX535_VERTEX_RSQ] = {SGX535_USE_FRSQ, 1}, [SGX535_VERTEX_LOG] = {SGX535_USE_FLOG, 1},
    [SGX535_VERTEX_EXP] = {SGX535_USE_FEXP, 1}, [SGX535_VERTEX_MOV] = {SGX535_USE_MOV, 1},
    [SGX535_VERTEX_FRC] = {SGX535_USE_FFRC, 2}};
static bool unpack_op(unsigned op)
{
    return op >= SGX535_VERTEX_UNPACK && op < SGX535_VERTEX_SELECT;
}
/* unpack_dword()'s kinds */
static bool dword_unpack(unsigned op)
{
    return unpack_op(op) && op >= SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S16_16, 0u);
}
/* unpckf32u8.scale, whose result is in [0, 1] (HW-SHADER-014) */
static bool unorm8_unpack(unsigned op)
{
    return unpack_op(op) && (op - SGX535_VERTEX_UNPACK) / 4u == SGX535_VERTEX_U8_UNORM;
}
static bool sample_op(unsigned op)
{
    return op == SGX535_VERTEX_SAMPLE || op == SGX535_VERTEX_SAMPLE_CUBE;
}
/* A texel (a texture read's dword) is read by the unpacks, and by a move of an F32 plane's dword;
 * of the other values an unpack reads only a fetched dword. */
static bool texel_reader(unsigned definer, unsigned reader)
{
    const bool unpacks = unpack_op(reader) || reader == SGX535_VERTEX_UNPACK_F16;
    return sample_op(definer) ? unpacks || reader == SGX535_VERTEX_MOV
                              : !unpacks || definer == SGX535_VERTEX_LOAD_LANE;
}
/* The LOD is the source after the coordinates. */
static unsigned sample_coordinates(unsigned op)
{
    return op == SGX535_VERTEX_SAMPLE_CUBE ? 3u : 2u;
}
/* The sources past these are zero and name nothing, though a zero source's kind reads as a
 * value. */
static unsigned sources(unsigned op)
{
    return unpack_op(op)                        ? 1u
           : op == SGX535_VERTEX_LOAD_LANE      ? 1u
           : op == SGX535_VERTEX_LOAD4          ? 2u
           : op == SGX535_VERTEX_SELECT         ? 3u
           : op == SGX535_VERTEX_TEST           ? 2u /* use_encode.c's words, as BR's */
           : op == SGX535_VERTEX_LOCAL_AREA     ? 1u
           : op == SGX535_VERTEX_LOCAL_INDEX    ? 2u
           : op == SGX535_VERTEX_LOCAL_LOAD     ? 2u
           : op == SGX535_VERTEX_LOCAL_STORE    ? 3u
           : op == SGX535_VERTEX_CLIP           ? 1u
           : op == SGX535_VERTEX_SAMPLE         ? 3u
           : op == SGX535_VERTEX_SAMPLE_CUBE    ? 4u
           : op == SGX535_VERTEX_SAMPLE_COMPARE ? 4u
           : op == SGX535_VERTEX_CHANNEL        ? 1u
           : op == SGX535_VERTEX_UNPACK_F16     ? 1u
           : op == SGX535_VERTEX_BR || op == SGX535_VERTEX_INDEX ? 0u
                                                                 : opcode[op].sources;
}
unsigned sgx535_vertex_source_count(unsigned op)
{
    return sources(op);
}
static bool local_access(unsigned op)
{
    return op == SGX535_VERTEX_LOCAL_LOAD || op == SGX535_VERTEX_LOCAL_STORE;
}
#define EMIT_LOW UINT32_C(0xa0200000)
#define EMIT_HIGH UINT32_C(0xfb275000) /* emitvtx.end.freep */

struct operand {
    unsigned bank, number, negate, absolute;
};
struct encoder {
    bool busy[SGX535_VERTEX_TEMPS];
    unsigned limit;      /* of them */
    uint32_t code_limit; /* instructions */
    bool temp_pressure;
    bool skipinv;            /* the current instruction's words carry .skipinv */
    bool any_store, pending; /* local stores: some; possibly unfenced where encoding is */
    uint32_t sampling;       /* 1 + the SAMPLE whose texel has not been waited for, else 0 */
    unsigned local_base;     /* the temporary holding the instance's area base */
    /* Not cleared: set for the program's instructions alone. */
    int8_t temp[SGX535_VERTEX_MAX_INSTRUCTIONS]; /* each value's temporary */
    uint32_t last[SGX535_VERTEX_MAX_INSTRUCTIONS];
    uint16_t at[SGX535_VERTEX_MAX_INSTRUCTIONS + 1]; /* each one's first word, then the end */
    bool target[SGX535_VERTEX_MAX_INSTRUCTIONS + 1]; /* a branch continues here */
    struct sgx535_vertex_code code;
};

static int temp_get_span(struct encoder *e, unsigned count)
{
    unsigned available = 0;
    for (unsigned t = 0; t < e->limit; t++) {
        available = e->busy[t] ? 0 : available + 1u;
        if (available < count)
            continue;
        for (unsigned k = 0; k < count; k++)
            e->busy[t - k] = true;
        if (t + 1u > e->code.temps)
            e->code.temps = t + 1u;
        return (int)(t + 1u - count);
    }
    e->temp_pressure = true;
    return -1;
}
static int temp_get(struct encoder *e)
{
    return temp_get_span(e, 1);
}
static unsigned value_span(unsigned op)
{
    return op == SGX535_VERTEX_LOAD4 ? 4u : 1u;
}
static void value_release(struct encoder *e, unsigned at, unsigned op)
{
    for (unsigned k = 0; k < value_span(op); k++)
        e->busy[(unsigned)e->temp[at] + k] = false;
}
static bool put(struct encoder *e, uint32_t low, uint32_t high)
{
    if (e->code.instruction_count >= e->code_limit)
        return false;
    e->code.words[2u * e->code.instruction_count] = low;
    e->code.words[2u * e->code.instruction_count + 1u] = high;
    e->code.instruction_count++;
    return true;
}
static struct operand operand(const struct encoder *e, const struct sgx535_vertex_source *s)
{
    struct operand o = {TEMP, s->index, s->negate, s->absolute};
    if (s->kind == SGX535_VERTEX_ATTRIBUTE)
        o.bank = PRIMARY;
    else if (s->kind == SGX535_VERTEX_CONSTANT)
        o.bank = SECONDARY;
    else if (s->kind == SGX535_VERTEX_VALUE)
        o.number = (unsigned)e->temp[s->index];
    return o;
}
static const uint8_t use_bank[] = {[TEMP] = SGX535_USE_R,
                                   [OUTPUT] = SGX535_USE_O,
                                   [PRIMARY] = SGX535_USE_PA,
                                   [SECONDARY] = SGX535_USE_SA};
static struct sgx535_use_operand use_operand(struct operand s)
{
    return (struct sgx535_use_operand){
        use_bank[s.bank], (uint8_t)s.number,
        (uint8_t)((s.negate ? SGX535_USE_NEG : 0u) | (s.absolute ? SGX535_USE_ABS : 0u))};
}
static struct sgx535_use_operand use_register(unsigned bank, unsigned number)
{
    return (struct sgx535_use_operand){use_bank[bank], (uint8_t)number, 0};
}
/* use_encode.c writes every instruction but the emit. */
static bool use(struct encoder *e, struct sgx535_use_instruction in)
{
    uint32_t w[2];
    in.skipinv = e->skipinv;
    return sgx535_use_encode(&in, w) == SGX535_USE_OK && put(e, w[0], w[1]);
}
/* S's modifiers are left to its reader. */
static bool mov(struct encoder *e, unsigned dst_bank, unsigned dst, struct operand s)
{
    s.negate = s.absolute = 0;
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                                  .dst = use_register(dst_bank, dst),
                                                  .src = {{0}, use_operand(s)}});
}
static const uint8_t unpack_format[] = {
    [SGX535_VERTEX_U8_UNORM] = 0, [SGX535_VERTEX_S8] = 1, [SGX535_VERTEX_U16_UNORM] = 3,
    [SGX535_VERTEX_S16] = 4,      [SGX535_VERTEX_U8] = 0, [SGX535_VERTEX_U16] = 3,
};

static unsigned unpack_kind(bool wide, bool sign, bool raw)
{
    if (sign)
        return wide ? SGX535_VERTEX_S16 : SGX535_VERTEX_S8;
    if (raw)
        return wide ? SGX535_VERTEX_U16 : SGX535_VERTEX_U8;
    return wide ? SGX535_VERTEX_U16_UNORM : SGX535_VERTEX_U8_UNORM;
}

static bool fixed_layout(unsigned layout)
{
    return (layout & ~7u) == SGX535_VERTEX_FIXED;
}
static bool half_layout(unsigned layout)
{
    return (layout & ~7u) == SGX535_VERTEX_HALF;
}
static bool word_layout(unsigned layout)
{
    return (layout & SGX535_VERTEX_WORD32) == SGX535_VERTEX_WORD32;
}

static struct sgx535_vertex_instruction unpack_element(unsigned layout, unsigned input, unsigned c)
{
    bool wide = layout & SGX535_VERTEX_SHORT;
    unsigned kind = unpack_kind(wide, layout & SGX535_VERTEX_SIGNED, layout & SGX535_VERTEX_RAW);
    unsigned lane = wide ? 2u * (c % 2u) : (layout & SGX535_VERTEX_BGRA) && c < 3u ? 2u - c : c;
    unsigned word = wide ? c / 2u : 0u;
    if (half_layout(layout))
        return (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_UNPACK_F16,
            .output = -1,
            .condition = (uint8_t)(c % 2u),
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u * input + word)}},
        };
    if (fixed_layout(layout)) {
        kind = SGX535_VERTEX_S16_16;
        lane = 0;
        word = c;
    } else if (word_layout(layout)) {
        bool sign = layout & SGX535_VERTEX_SIGNED;
        kind = layout & SGX535_VERTEX_WORD32_NORMALIZED
                   ? sign ? SGX535_VERTEX_S32_SNORM : SGX535_VERTEX_U32_UNORM
               : sign ? SGX535_VERTEX_S32
                      : SGX535_VERTEX_U32;
        lane = 0;
        word = c;
    }
    return (struct sgx535_vertex_instruction){
        .opcode = SGX535_VERTEX_UNPACK_OP(kind, lane),
        .output = -1,
        .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4u * input + word)}},
    };
}

/* The part of S starting at byte LANE as an F32 (HW-SHADER-014). SNORM needs arithmetic of its
 * own. */
static bool unpack(struct encoder *e, unsigned dst_bank, unsigned dst, struct operand s,
                   unsigned kind, unsigned lane)
{
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_UNPCKF32U8,
                                                  .mask = (uint8_t)lane,
                                                  .scale = kind == SGX535_VERTEX_U8_UNORM ||
                                                           kind == SGX535_VERTEX_U16_UNORM,
                                                  .format = unpack_format[kind],
                                                  .dst = use_register(dst_bank, dst),
                                                  .src = {{0}, use_operand(s)}});
}
/* The F16 half HALF (0 low, 1 high) of S as an F32: format 5 without scale. */
static bool unpack_f16(struct encoder *e, unsigned dst_bank, unsigned dst, struct operand s,
                       unsigned half)
{
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_UNPCKF32U8,
                                                  .mask = (uint8_t)(2u * half),
                                                  .format = 5,
                                                  .dst = use_register(dst_bank, dst),
                                                  .src = {{0}, use_operand(s)}});
}
/* Three sources go in src0-src2, two in src1-src2, one in src1. */
static bool arithmetic(struct encoder *e, unsigned op, unsigned dst_bank, unsigned dst,
                       const struct operand *s)
{
    const unsigned n = opcode[op].sources;
    struct sgx535_use_instruction in = {.opcode = opcode[op].use,
                                        .dst = use_register(dst_bank, dst)};
    for (unsigned k = 0; k < n; k++)
        in.src[n == 3 ? k : k + 1u] = use_operand(s[k]);
    return use(e, in);
}

/* CLIP: the distance S as MTE clip dword OUTPUT and the flag of PLANE. FDPC is a dot product of two
 * iterations, S x 1.0 + 0 x 1.0, over the temporaries T and T + 1. The destination steps with the
 * repeat, so the instruction names the dword before OUTPUT. */
static bool clip(struct encoder *e, unsigned output, unsigned plane, struct operand s)
{
    int t = temp_get_span(e, 2);
    bool ok;
    if (t < 0)
        return false;
    const struct sgx535_use_instruction zero = {.opcode = SGX535_USE_MOV,
                                                .dst = use_register(TEMP, (unsigned)t + 1u),
                                                .src = {{0}, {SGX535_USE_C, SGX535_USE_C_ZERO, 0}}};
    const struct sgx535_use_instruction dot = {
        .opcode = SGX535_USE_FDP,
        .repeat = 2,
        .clip_plane = (uint8_t)(plane + 1u),
        .dst = use_register(OUTPUT, output - 1u),
        .src = {{0}, use_register(TEMP, (unsigned)t), {SGX535_USE_C, SGX535_USE_C_ONE, 0}}};
    if (s.negate || s.absolute)
        ok = arithmetic(e, SGX535_VERTEX_MAX, TEMP, (unsigned)t, (struct operand[]){s, s});
    else
        ok = (s.bank == TEMP && s.number == (unsigned)t) || mov(e, TEMP, (unsigned)t, s);
    ok = ok && use(e, zero) && use(e, dot);
    e->busy[t] = e->busy[t + 1] = false;
    return ok;
}

/* FIXED is low * 2^-16 + high (HW-SHADER-014). An integer's halfwords are exact floats and so is
 * the high one times 2^16, so one FMAD rounds the integer once; the normalization factor is a power
 * of two, as GL's maximum converts to F32. Immediates keep the shader's SA words unchanged. */
static bool unpack_dword(struct encoder *e, unsigned dst_bank, unsigned dst, struct operand s,
                         unsigned kind)
{
    bool fixed = kind == SGX535_VERTEX_S16_16;
    bool sign = fixed || kind == SGX535_VERTEX_S32 || kind == SGX535_VERTEX_S32_SNORM;
    bool normalized = kind == SGX535_VERTEX_U32_UNORM || kind == SGX535_VERTEX_S32_SNORM;
    int high = temp_get(e);
    if (high < 0)
        return false;
    int low = dst_bank == TEMP ? (int)dst : temp_get(e);
    if (low < 0)
        return false;
    int factor = fixed ? 0 : temp_get(e);
    if (factor < 0)
        return false;
    struct sgx535_use_instruction immediate = {.opcode = SGX535_USE_LIMM,
                                               .skipinv = e->skipinv,
                                               .dst = {SGX535_USE_R, (uint8_t)factor, 0},
                                               .immediate = UINT32_C(0x47800000)};
    struct sgx535_use_instruction mad = {
        .opcode = SGX535_USE_FMAD,
        .skipinv = e->skipinv,
        .dst = {normalized ? SGX535_USE_R : use_bank[dst_bank],
                (uint8_t)(normalized ? (unsigned)low : dst), 0},
        .src = {{SGX535_USE_R, (uint8_t)(fixed ? low : high), 0},
                {fixed ? SGX535_USE_C : SGX535_USE_R,
                 (uint8_t)(fixed ? SGX535_USE_C_ONE_OVER_65536 : (unsigned)factor), 0},
                {SGX535_USE_R, (uint8_t)(fixed ? high : low), 0}}};
    uint32_t words[2];
    bool ok = unpack(e, TEMP, (unsigned)high, s, sign ? SGX535_VERTEX_S16 : SGX535_VERTEX_U16, 2) &&
              unpack(e, TEMP, (unsigned)low, s, SGX535_VERTEX_U16, 0) &&
              (fixed || (sgx535_use_encode(&immediate, words) == SGX535_USE_OK &&
                         put(e, words[0], words[1]))) &&
              sgx535_use_encode(&mad, words) == SGX535_USE_OK && put(e, words[0], words[1]);
    if (ok && normalized) {
        immediate.immediate = sign ? UINT32_C(0x30000000) : UINT32_C(0x2f800000);
        mad.dst = (struct sgx535_use_operand){use_bank[dst_bank], (uint8_t)dst, 0};
        mad.src[0].number = (uint8_t)low;
        mad.src[2] = (struct sgx535_use_operand){SGX535_USE_C, SGX535_USE_C_ZERO, 0};
        ok = sgx535_use_encode(&immediate, words) == SGX535_USE_OK && put(e, words[0], words[1]) &&
             sgx535_use_encode(&mad, words) == SGX535_USE_OK && put(e, words[0], words[1]);
    }
    e->busy[high] = false;
    if (!fixed)
        e->busy[factor] = false;
    if (dst_bank != TEMP)
        e->busy[low] = false;
    return ok;
}

static bool index_value(struct encoder *e, unsigned dst, unsigned n)
{
    const float value = (float)n;
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_LIMM,
                                                  .dst = use_register(TEMP, dst),
                                                  .immediate = bits});
}
/* FETCH starts one dword past the computed address. The draw's mask keeps any index inside the
 * padded copy, which has a dword before the data and more after the last masked index. */
static bool load4(struct encoder *e, unsigned dst, const struct operand *s)
{
    int scratch = temp_get(e);
    if (scratch < 0)
        return false;
    unsigned addr = (unsigned)scratch;
    uint32_t words[10];
    bool ok = sgx535_use_fetch4(words, dst, addr, s[0].bank, s[0].number, s[1].number,
                                e->skipinv) == SGX535_USE_OK;
    for (unsigned k = 0; ok && k < 5; k++)
        ok = put(e, words[2u * k], words[2u * k + 1u]);
    e->busy[addr] = false;
    return ok;
}
static bool put_pair(struct encoder *e, const uint32_t *w, unsigned pairs)
{
    for (unsigned k = 0; k < pairs; k++)
        if (!put(e, w[2u * k], w[2u * k + 1u]))
            return false;
    return true;
}
/* The most local loads a wdf waits for; the USE allows seven (HW-SHADER-H002). Not measured: more
 * than four in flight. */
#define LOCAL_GROUP 4u
/* The loads and the sample in flight have returned. */
static bool wait_loads(struct encoder *e)
{
    uint32_t w[2];
    const struct sgx535_use_instruction wdf = {.opcode = SGX535_USE_WDF};
    e->sampling = 0;
    return sgx535_use_encode(&wdf, w) == SGX535_USE_OK && put(e, w[0], w[1]);
}
/* idf (the ST path), then wdf: the earlier local stores have reached memory. */
static bool fence(struct encoder *e)
{
    uint32_t w[2];
    const struct sgx535_use_instruction idf = {.opcode = SGX535_USE_IDF};
    e->pending = false;
    return sgx535_use_encode(&idf, w) == SGX535_USE_OK && put(e, w[0], w[1]) && wait_loads(e);
}
/* What the words FROM to TO take, in ordinary instructions: a load, a store, an idf or a wdf waits
 * about as long as three run. */
static uint32_t weight(const struct sgx535_vertex_code *code, uint32_t from, uint32_t to)
{
    uint32_t sum = to - from;
    for (uint32_t i = from; i < to; i++) {
        const uint32_t high = code->words[2u * i + 1u], op = high >> 27;
        if (op == 29u || op == 30u || (high & UINT32_C(0xfef00000)) == UINT32_C(0xf8200000))
            sum += 2u;
    }
    return sum;
}
/* The base of the instance's area, in a temporary kept through the program: the SA word BASE plus
 * the pipe's SGX535_USE_LOCAL_PIPE_INSTANCES strides (instances are numbered from zero on each
 * pipe). */
static bool local_prologue(struct encoder *e, unsigned base, unsigned stride)
{
    uint32_t w[6];
    int scale = temp_get(e), pipe_temp = temp_get(e);
    bool ok =
        scale >= 0 && pipe_temp >= 0 &&
        sgx535_use_pipe_base(w, e->local_base, (unsigned)scale, (unsigned)pipe_temp, base,
                             SGX535_USE_LOCAL_PIPE_INSTANCES * stride, true) == SGX535_USE_OK &&
        put_pair(e, w, 3);
    if (scale >= 0)
        e->busy[scale] = false;
    if (pipe_temp >= 0)
        e->busy[pipe_temp] = false;
    return ok;
}
static bool local_index(struct encoder *e, unsigned dst, const struct operand *s)
{
    uint32_t w[4];
    return sgx535_use_index(w, dst, use_bank[s[0].bank], s[0].number, s[1].number, e->skipinv) ==
               SGX535_USE_OK &&
           put_pair(e, w, 2);
}
/* One dword of the area at the dword index in S[0] plus the byte offset in the SA word S[1]. A
 * store's S[2] goes through the scratch DATA when it is not a temporary. A load after a store
 * fences first. */
static bool local_dword(struct encoder *e, unsigned op, unsigned dst, int offset, int data,
                        const struct operand *s)
{
    const bool store = op == SGX535_VERTEX_LOCAL_STORE;
    unsigned reg = dst;
    uint32_t w[4];
    if (store) {
        reg = data >= 0 ? (unsigned)data : s[2].number;
        if (data >= 0 && !mov(e, TEMP, reg, s[2]))
            return false;
    }
    {
        const struct sgx535_use_local x = {store,
                                           (uint8_t)reg,
                                           (uint8_t)offset,
                                           (uint8_t)s[0].number,
                                           (uint8_t)s[1].number,
                                           {SGX535_USE_R, (uint8_t)e->local_base, 0}};
        if (!store && e->pending && !fence(e))
            return false;
        e->pending |= store;
        return sgx535_use_local(w, &x, true) == SGX535_USE_OK && put_pair(e, w, 2);
    }
}
/* fsub into p0 with the condition on its result; the sources take no modifiers. */
static bool test(struct encoder *e, const struct sgx535_vertex_instruction *x,
                 const struct operand *s)
{
    struct sgx535_use_instruction t = {
        .opcode = SGX535_USE_TEST, .test = x->condition, .alu = SGX535_USE_ALU_FSUB};
    for (unsigned k = 0; k < 2; k++)
        t.src[k + 1] = use_register(s[k].bank, s[k].number);
    return use(e, t);
}
/* DST = S under PRED (p0: 1); with modifiers fmax(s, s). */
static bool copy(struct encoder *e, uint8_t pred, unsigned dst_bank, unsigned dst, struct operand s)
{
    const struct sgx535_use_operand o = use_operand(s);
    return use(e, (struct sgx535_use_instruction){
                      .opcode = o.mod ? SGX535_USE_FMAX : SGX535_USE_MOV,
                      .pred = pred,
                      .dst = use_register(dst_bank, dst),
                      .src = {{0}, o, o.mod ? o : (struct sgx535_use_operand){0}}});
}
/* TEST p0 on S[0] != 0 (with CONDITION 1 + T, on S[0] against 0.0 by test T), Y, then X under p0,
 * so an unselected NaN or infinity never reaches the result. The destination is none of the
 * sources' temporaries. */
static bool choose(struct encoder *e, unsigned dst_bank, unsigned dst, const struct operand *s,
                   uint8_t condition)
{
    static const uint8_t tests[] = {
        [SGX535_VERTEX_GT] = SGX535_USE_TEST_GT, [SGX535_VERTEX_GE] = SGX535_USE_TEST_GE,
        [SGX535_VERTEX_EQ] = SGX535_USE_TEST_EQ, [SGX535_VERTEX_LT] = SGX535_USE_TEST_LT,
        [SGX535_VERTEX_LE] = SGX535_USE_TEST_LE, [SGX535_VERTEX_NE] = SGX535_USE_TEST_NE};
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_TEST,
                                                  .test = condition ? tests[condition - 1u]
                                                                    : SGX535_USE_TEST_NE,
                                                  .alu = SGX535_USE_ALU_FSUB,
                                                  .src = {{0},
                                                          use_register(s[0].bank, s[0].number),
                                                          {SGX535_USE_C, SGX535_USE_C_ZERO, 0}}}) &&
           copy(e, 0, dst_bank, dst, s[2]) && copy(e, 1, dst_bank, dst, s[1]);
}
/* The LOD becomes -1.0 (level 0, magnified) unless it is above 0.5: p0 is 2 * LOD - 1.0 <= 0.
 * SCRATCH is the sample's own result register, which is written later. */
static bool lod_cutoff(struct encoder *e, unsigned scratch, unsigned lod)
{
    const struct sgx535_use_operand one = {SGX535_USE_C, SGX535_USE_C_ONE, 0},
                                    minus_one = {SGX535_USE_C, SGX535_USE_C_ONE, SGX535_USE_NEG};
    return use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                  .dst = use_register(TEMP, scratch),
                                                  .src = {use_register(TEMP, lod), one,
                                                          use_register(TEMP, lod)}}) &&
           use(e,
               (struct sgx535_use_instruction){.opcode = SGX535_USE_TEST,
                                               .test = SGX535_USE_TEST_LE,
                                               .alu = SGX535_USE_ALU_FSUB,
                                               .src = {{0}, use_register(TEMP, scratch), one}}) &&
           use(e, (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAX,
                                                  .pred = 1,
                                                  .dst = use_register(TEMP, lod),
                                                  .src = {{0}, minus_one, minus_one}});
}
/* The coordinates in the consecutive temporaries from COORD, then smp2d.replace or smp3d.replace on
 * drc0. The LOD goes through LOD_TEMP when it has modifiers or the sample a cutoff. encode() waits
 * for the result at its first read. */
static bool sample(struct encoder *e, const struct sgx535_vertex_instruction *x, unsigned dst,
                   unsigned coord, int lod_temp, const struct operand *s)
{
    const unsigned dim = sample_coordinates(x->opcode);
    const struct sgx535_use_operand lod =
        lod_temp >= 0 ? use_register(TEMP, (unsigned)lod_temp) : use_operand(s[dim]);
    for (unsigned k = 0; k < dim; k++)
        if (!copy(e, 0, TEMP, coord + k, s[k]))
            return false;
    return (lod_temp < 0 || copy(e, 0, TEMP, (unsigned)lod_temp, s[dim])) &&
           (!x->condition || lod_cutoff(e, dst, (unsigned)lod_temp)) &&
           use(e, (struct sgx535_use_instruction){
                      .opcode = SGX535_USE_SMP,
                      .cdim = (uint8_t)(dim - 1u),
                      .lodm = 2,
                      .dst = use_register(TEMP, dst),
                      .src = {use_register(TEMP, coord), use_register(SECONDARY, x->target), lod}});
}
static bool reads_value(const struct sgx535_vertex_instruction *x, uint32_t at)
{
    for (unsigned k = 0; k < sources(x->opcode); k++)
        if (x->source[k].kind == SGX535_VERTEX_VALUE && x->source[k].index == at)
            return true;
    return false;
}
/* AT and TO are instructions. The displacement is signed 12-bit, which only a program past
 * SGX535_VERTEX_USUAL_CODE can exceed. */
static bool branch(struct encoder *e, uint32_t at, uint32_t to, uint8_t condition)
{
    static const uint8_t pred[] = {
        [SGX535_VERTEX_ALWAYS] = 0, [SGX535_VERTEX_IF_P0] = 1, [SGX535_VERTEX_UNLESS_P0] = 5};
    const int64_t delta = (int64_t)to - (int64_t)at;
    if (delta < -2048 || delta > 2047)
        return false;
    struct sgx535_use_instruction b = {
        .opcode = SGX535_USE_BR, .pred = pred[condition], .immediate = (to - at) & 0xfffu};
    return sgx535_use_encode(&b, &e->code.words[2u * at]) == SGX535_USE_OK;
}

static bool control(const struct sgx535_vertex_instruction *x)
{
    return x->opcode == SGX535_VERTEX_TEST || x->opcode == SGX535_VERTEX_BR;
}
/* An instruction that stays when nothing reads its result. */
static bool effect(const struct sgx535_vertex_instruction *x)
{
    return control(x) || x->reg || x->opcode == SGX535_VERTEX_LOCAL_STORE ||
           x->opcode == SGX535_VERTEX_LOCAL_AREA;
}
static bool defines_value(const struct sgx535_vertex_instruction *x)
{
    return x->output < 0 && !effect(x);
}

static enum sgx535_vertex_status check(const struct sgx535_vertex_instruction *in, uint32_t count,
                                       uint32_t outputs, uint32_t *last, uint32_t *registers)
{
    uint64_t written = 0;
    uint32_t areas = 0, accesses = 0;
    bool moved;
    if (POULSBACK_SELFCHECK && (!in || !count || count > SGX535_VERTEX_MAX_INSTRUCTIONS ||
                                !outputs || outputs > SGX535_VERTEX_OUTPUTS))
        return SGX535_VERTEX_INVALID;
    *registers = 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_vertex_instruction *x = &in[i];
        unsigned n;
        if (x->opcode == SGX535_VERTEX_LOCAL_AREA && !sgx535_use_local_stride_in_range(x->target))
            return SGX535_VERTEX_RANGE;
        areas += x->opcode == SGX535_VERTEX_LOCAL_AREA;
        accesses += local_access(x->opcode);
        if (POULSBACK_SELFCHECK && unpack_op(x->opcode)) {
            unsigned kind = (x->opcode - SGX535_VERTEX_UNPACK) / 4u;
            unsigned lane = (x->opcode - SGX535_VERTEX_UNPACK) % 4u;
            if ((x->source[0].kind != SGX535_VERTEX_ATTRIBUTE &&
                 x->source[0].kind != SGX535_VERTEX_VALUE) ||
                (kind >= SGX535_VERTEX_S16_16 ? lane != 0u
                                              : (lane & 1u) && unpack_format[kind] >= 3u))
                return SGX535_VERTEX_INVALID;
        }
        if (POULSBACK_SELFCHECK &&
            ((x->opcode > SGX535_VERTEX_SAMPLE_CUBE && x->opcode != SGX535_VERTEX_UNPACK_F16) ||
             x->reg > SGX535_VERTEX_REGISTERS || x->uniform > 1 ||
             (x->opcode == SGX535_VERTEX_TEST        ? x->condition > SGX535_VERTEX_NE
              : x->opcode == SGX535_VERTEX_BR        ? x->condition > SGX535_VERTEX_UNLESS_P0
              : x->opcode == SGX535_VERTEX_LOAD_LANE ? x->condition > 3u
              : x->opcode == SGX535_VERTEX_SELECT
                  ? x->condition > SGX535_VERTEX_SELECT_IF(SGX535_VERTEX_NE)
              : x->opcode == SGX535_VERTEX_UNPACK_F16
                  ? x->condition > 1u || (x->source[0].kind != SGX535_VERTEX_VALUE &&
                                          x->source[0].kind != SGX535_VERTEX_ATTRIBUTE)
              : sample_op(x->opcode) ? x->condition > 1u
                                     : x->condition != 0) ||
             (x->opcode == SGX535_VERTEX_BR      ? x->target > count
              : x->opcode == SGX535_VERTEX_INDEX ? false
              : x->opcode == SGX535_VERTEX_LOCAL_AREA
                  ? !x->target || (x->target & 3u) || x->source[0].kind != SGX535_VERTEX_CONSTANT ||
                        !x->source[0].index
              : x->opcode == SGX535_VERTEX_CLIP ? x->target > 7u
              : sample_op(x->opcode) ? !x->target || x->target + 2u >= SGX535_VERTEX_CONSTANTS
                                     : x->target != 0) ||
             (sample_op(x->opcode) && (x->output != -1 || x->reg)) ||
             (x->opcode == SGX535_VERTEX_CLIP && (x->output < 1 || x->reg)) ||
             ((control(x) || x->reg) && x->output != -1) || (control(x) && x->reg) ||
             (x->opcode == SGX535_VERTEX_INDEX && (x->output != -1 || x->reg)) ||
             (x->opcode == SGX535_VERTEX_LOAD4 &&
              (x->output != -1 || x->reg || x->source[1].kind != SGX535_VERTEX_CONSTANT ||
               !x->source[1].index)) ||
             ((x->opcode == SGX535_VERTEX_LOCAL_AREA || x->opcode == SGX535_VERTEX_LOCAL_INDEX ||
               local_access(x->opcode)) &&
              (x->output != -1 || x->reg)) ||
             ((x->opcode == SGX535_VERTEX_LOCAL_INDEX || local_access(x->opcode)) &&
              x->source[1].kind != SGX535_VERTEX_CONSTANT) ||
             (x->opcode == SGX535_VERTEX_LOCAL_INDEX && !x->source[1].index) ||
             (local_access(x->opcode) && x->source[0].kind != SGX535_VERTEX_VALUE) ||
             (x->opcode == SGX535_VERTEX_LOAD_LANE && x->source[0].kind != SGX535_VERTEX_VALUE)))
            return SGX535_VERTEX_INVALID;
        if (x->reg > *registers)
            *registers = x->reg;
        n = sources(in[i].opcode);
        if (POULSBACK_SELFCHECK && in[i].output >= 0) {
            if ((uint32_t)in[i].output >= outputs || (written >> in[i].output & 1u))
                return SGX535_VERTEX_INVALID;
            written |= UINT64_C(1) << in[i].output;
        } else if (POULSBACK_SELFCHECK && in[i].output != -1)
            return SGX535_VERTEX_INVALID;
        last[i] = i;
        for (unsigned k = 0; k < 4; k++) {
            const struct sgx535_vertex_source *s = &in[i].source[k];
            if (k >= n) {
                if (POULSBACK_SELFCHECK && (s->kind || s->negate || s->absolute || s->index))
                    return SGX535_VERTEX_INVALID;
                continue;
            }
            if (POULSBACK_SELFCHECK &&
                (s->negate > 1 || s->absolute > 1 ||
                 ((in[i].opcode == SGX535_VERTEX_MOV || in[i].opcode == SGX535_VERTEX_TEST ||
                   in[i].opcode == SGX535_VERTEX_LOAD4 || in[i].opcode == SGX535_VERTEX_LOAD_LANE ||
                   in[i].opcode == SGX535_VERTEX_LOCAL_AREA ||
                   in[i].opcode == SGX535_VERTEX_LOCAL_INDEX || local_access(in[i].opcode) ||
                   unpack_op(in[i].opcode)) &&
                  (s->negate || s->absolute))))
                return SGX535_VERTEX_INVALID;
            if (s->kind == SGX535_VERTEX_VALUE) {
                if (POULSBACK_SELFCHECK && (s->index >= i || !defines_value(&in[s->index]) ||
                                            (in[s->index].opcode == SGX535_VERTEX_LOAD4) !=
                                                (x->opcode == SGX535_VERTEX_LOAD_LANE) ||
                                            (in[s->index].opcode == SGX535_VERTEX_LOCAL_INDEX) !=
                                                (local_access(x->opcode) && k == 0) ||
                                            !texel_reader(in[s->index].opcode, x->opcode)))
                    return SGX535_VERTEX_INVALID;
                last[s->index] = i;
            } else if (s->kind == SGX535_VERTEX_REGISTER && s->index < SGX535_VERTEX_REGISTERS) {
                if (s->index + 1u > *registers)
                    *registers = s->index + 1u;
            } else if (POULSBACK_SELFCHECK && ((s->kind == SGX535_VERTEX_ATTRIBUTE &&
                                                s->index >= SGX535_VERTEX_ATTRIBUTES) ||
                                               (s->kind == SGX535_VERTEX_CONSTANT &&
                                                s->index >= SGX535_VERTEX_CONSTANTS) ||
                                               s->kind >= SGX535_VERTEX_REGISTER))
                return SGX535_VERTEX_RANGE;
        }
    }
    /* one area, declared when an access needs it */
    if (POULSBACK_SELFCHECK && (areas > 1u || (accesses && !areas)))
        return SGX535_VERTEX_INVALID;
    /* A value live into a loop stays so through it: its last use moves to the loop's backward
     * branch, until nothing moves, for nested loops. */
    do {
        moved = false;
        for (uint32_t j = 0; j < count; j++)
            for (uint32_t v = 0; in[j].opcode == SGX535_VERTEX_BR && v < in[j].target && v < j; v++)
                if (in[j].target <= j && defines_value(&in[v]) && last[v] >= in[j].target &&
                    last[v] < j) {
                    last[v] = j;
                    moved = true;
                }
    } while (moved);
    return !POULSBACK_SELFCHECK || written == (UINT64_C(1) << outputs) - 1u ? SGX535_VERTEX_OK
                                                                            : SGX535_VERTEX_INVALID;
}

static void release_sources(struct encoder *e, const struct sgx535_vertex_instruction *in,
                            uint32_t i)
{
    for (unsigned k = 0; k < sources(in[i].opcode); k++)
        if (in[i].source[k].kind == SGX535_VERTEX_VALUE && e->last[in[i].source[k].index] == i)
            value_release(e, in[i].source[k].index, in[in[i].source[k].index].opcode);
}

static enum sgx535_vertex_status encode(struct encoder *e,
                                        const struct sgx535_vertex_instruction *in, uint32_t count,
                                        uint32_t outputs)
{
    uint32_t registers;
    enum sgx535_vertex_status status = check(in, count, outputs, e->last, &registers);
    if (status)
        return status;
    const struct sgx535_vertex_instruction *area = NULL;
    bool accessed = false;
    memset(e->target, 0, (count + 1u) * sizeof(*e->target));
    unsigned group = 0; /* the loads waiting for the next wdf */
    /* the registers are temporaries 0 to REGISTERS - 1 for the whole program */
    for (uint32_t r = 0; r < registers; r++)
        if (temp_get(e) < 0)
            return SGX535_VERTEX_RANGE;
    for (uint32_t i = 0; i < count; i++) {
        if (in[i].opcode == SGX535_VERTEX_BR)
            e->target[in[i].target] = true;
        e->any_store |= in[i].opcode == SGX535_VERTEX_LOCAL_STORE;
        accessed |= local_access(in[i].opcode);
        if (in[i].opcode == SGX535_VERTEX_LOCAL_AREA)
            area = &in[i];
    }
    /* A declaration whose accesses were all dropped costs nothing. */
    if (area && accessed) {
        int base = temp_get(e);
        if (base < 0)
            return SGX535_VERTEX_RANGE;
        e->local_base = (unsigned)base;
        if (!local_prologue(e, area->source[0].index, area->target))
            return SGX535_VERTEX_RANGE;
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_vertex_instruction *x = &in[i];
        struct operand s[4] = {{0}};
        unsigned n = sources(x->opcode), dst_bank = OUTPUT, dst = 0;
        int scratch = -1, offset = -1, data = -1;
        int coord = -1, lod_temp = -1;
        bool ok;
        /* The wait goes ahead of the instruction a branch lands on, so no path arrives with a
         * sample in flight. */
        if (e->sampling &&
            (e->target[i] || x->opcode == SGX535_VERTEX_BR || sample_op(x->opcode) ||
             reads_value(x, e->sampling - 1u)) &&
            !wait_loads(e))
            return SGX535_VERTEX_RANGE;
        e->at[i] = (uint16_t)e->code.instruction_count;
        /* a uniform instruction's words and its extra moves' run in invalid instances too */
        e->skipinv = !x->uniform || x->opcode == SGX535_VERTEX_LOCAL_INDEX ||
                     local_access(x->opcode) || sample_op(x->opcode);
        if (e->target[i]) /* a store may arrive by any edge, a back edge included */
            e->pending = e->any_store;
        if (x->opcode == SGX535_VERTEX_LOCAL_AREA)
            continue;
        if (x->opcode == SGX535_VERTEX_BR) { /* its words once its target's place is known */
            if (!put(e, 0, 0))
                return SGX535_VERTEX_RANGE;
            /* a loop's backward branch is the last use of the values live into it */
            for (uint32_t v = 0; x->target <= i && v < x->target; v++)
                if (defines_value(&in[v]) && e->last[v] == i)
                    value_release(e, v, in[v].opcode);
            continue;
        }
        for (unsigned k = 0; k < n; k++)
            s[k] = operand(e, &x->source[k]);
        /* MAD's first factor reads a temporary or PA only */
        if (x->opcode == SGX535_VERTEX_MAD && s[0].bank != TEMP && s[0].bank != PRIMARY) {
            if (s[1].bank == TEMP || s[1].bank == PRIMARY) {
                struct operand t = s[0];
                s[0] = s[1];
                s[1] = t;
            } else {
                scratch = temp_get(e);
                if (scratch < 0 || !mov(e, TEMP, (unsigned)scratch, s[0]))
                    return SGX535_VERTEX_RANGE;
                s[0].bank = TEMP;
                s[0].number = (unsigned)scratch;
            }
        }
        /* Taken before the sources are released, so that they do not overwrite a store's data. */
        if (local_access(x->opcode)) {
            offset = temp_get(e);
            if (x->opcode == SGX535_VERTEX_LOCAL_STORE && s[2].bank != TEMP)
                data = temp_get(e);
            if (offset < 0 ||
                (x->opcode == SGX535_VERTEX_LOCAL_STORE && s[2].bank != TEMP && data < 0))
                return SGX535_VERTEX_RANGE;
        }
        /* Taken before the sources are released, as the moves into them read those. */
        if (sample_op(x->opcode)) {
            const struct operand *lod = &s[sample_coordinates(x->opcode)];
            const bool staged = lod->negate || lod->absolute || x->condition;
            coord = temp_get_span(e, sample_coordinates(x->opcode));
            if (coord >= 0 && staged)
                lod_temp = temp_get(e);
            if (coord < 0 || (staged && lod_temp < 0))
                return SGX535_VERTEX_RANGE;
        }
        /* A scalar reads before it writes, so its sources free their temporaries before the
         * destination is chosen. A select and the unpack of a full dword read after their first
         * write, and a sample may read its LOD's own register while its result lands later (not
         * measured: whether the two may share one): these free them after. */
        const bool reads_late =
            x->opcode == SGX535_VERTEX_SELECT || sample_op(x->opcode) || dword_unpack(x->opcode);
        if (!reads_late)
            release_sources(e, in, i);
        if (scratch >= 0)
            e->busy[scratch] = false;
        if (x->output >= 0)
            dst = (unsigned)x->output;
        else if (x->reg) {
            dst_bank = TEMP;
            dst = x->reg - 1u;
        } else if (x->opcode != SGX535_VERTEX_TEST && x->opcode != SGX535_VERTEX_LOCAL_STORE) {
            int t = temp_get_span(e, value_span(x->opcode));
            if (t < 0)
                return SGX535_VERTEX_RANGE;
            e->temp[i] = (int8_t)t;
            dst_bank = TEMP;
            dst = (unsigned)t;
        }
        if (x->opcode == SGX535_VERTEX_LOAD_LANE)
            s[0].number += x->condition;
        ok = x->opcode == SGX535_VERTEX_TEST    ? test(e, x, s)
             : x->opcode == SGX535_VERTEX_INDEX ? index_value(e, dst, x->target)
             : x->opcode == SGX535_VERTEX_CLIP  ? clip(e, dst, x->target, s[0])
             : sample_op(x->opcode)             ? sample(e, x, dst, (unsigned)coord, lod_temp, s)
             : x->opcode == SGX535_VERTEX_LOAD4 ? load4(e, dst, s)
             : x->opcode == SGX535_VERTEX_LOCAL_INDEX ? local_index(e, dst, s)
             : local_access(x->opcode)           ? local_dword(e, x->opcode, dst, offset, data, s)
             : x->opcode == SGX535_VERTEX_SELECT ? choose(e, dst_bank, dst, s, x->condition)
             : x->opcode == SGX535_VERTEX_UNPACK_F16
                 ? unpack_f16(e, dst_bank, dst, s[0], x->condition)
             : x->opcode == SGX535_VERTEX_MOV || x->opcode == SGX535_VERTEX_LOAD_LANE
                 ? mov(e, dst_bank, dst, s[0])
             : dword_unpack(x->opcode)
                 ? unpack_dword(e, dst_bank, dst, s[0], (x->opcode - SGX535_VERTEX_UNPACK) / 4u)
             : unpack_op(x->opcode)
                 ? unpack(e, dst_bank, dst, s[0], (x->opcode - SGX535_VERTEX_UNPACK) / 4u,
                          (x->opcode - SGX535_VERTEX_UNPACK) % 4u)
                 : arithmetic(e, x->opcode, dst_bank, dst, s);
        if (offset >= 0)
            e->busy[offset] = false;
        if (data >= 0)
            e->busy[data] = false;
        if (coord >= 0) {
            for (unsigned k = 0; k < sample_coordinates(x->opcode); k++)
                e->busy[coord + (int)k] = false;
            if (lod_temp >= 0)
                e->busy[lod_temp] = false;
        }
        if (ok && sample_op(x->opcode)) {
            e->sampling = i + 1u;
            if (e->last[i] == i) /* nothing reads it: wait now, its register is free after */
                ok = wait_loads(e);
        }
        /* the loads of a group (consecutive, at most LOCAL_GROUP) wait once */
        if (ok && x->opcode == SGX535_VERTEX_LOCAL_LOAD) {
            group++;
            if (group == LOCAL_GROUP || i + 1u == count ||
                in[i + 1u].opcode != SGX535_VERTEX_LOCAL_LOAD || e->target[i + 1u]) {
                ok = wait_loads(e);
                group = 0;
            }
        }
        if (!ok)
            return SGX535_VERTEX_RANGE;
        if (reads_late)
            release_sources(e, in, i);
        if (defines_value(x) && e->last[i] == i)
            value_release(e, i, x->opcode);
    }
    if (e->sampling && !wait_loads(e))
        return SGX535_VERTEX_RANGE;
    e->at[count] = (uint16_t)e->code.instruction_count;
    /* Backwards, LOWEST is the start of the outermost loop open there, so a nested loop's
     * instructions count once. */
    for (uint32_t i = count, lowest = UINT32_MAX; i-- > 0;) {
        if (in[i].opcode == SGX535_VERTEX_BR && in[i].target <= i && in[i].target < lowest)
            lowest = in[i].target;
        if (lowest <= i) {
            e->code.loop_instructions += e->at[i + 1u] - e->at[i];
            e->code.loop_weight += weight(&e->code, e->at[i], e->at[i + 1u]);
        }
    }
    /* A branch to the end lands on the fence: the stores reach memory before the task ends. */
    if (e->any_store && !fence(e))
        return SGX535_VERTEX_RANGE;
    for (uint32_t i = 0; i < count; i++) {
        if (in[i].opcode != SGX535_VERTEX_BR)
            continue;
        const uint32_t at = e->at[i], to = e->at[in[i].target];
        if (!branch(e, at, to, in[i].condition))
            return SGX535_VERTEX_RANGE;
        e->code.per_instance |=
            in[i].condition != SGX535_VERTEX_ALWAYS && !in[i].uniform && to != at + 1u;
    }
    if (!put(e, EMIT_LOW, EMIT_HIGH))
        return SGX535_VERTEX_RANGE;
    e->code.weight = weight(&e->code, 0, e->code.instruction_count);
    return SGX535_VERTEX_OK;
}
enum sgx535_vertex_status sgx535_vertex_encode_within(const struct sgx535_vertex_instruction *in,
                                                      uint32_t count, uint32_t outputs,
                                                      uint32_t temp_limit, uint32_t code_limit,
                                                      bool *pressure,
                                                      struct sgx535_vertex_code *out)
{
    struct encoder *e;
    enum sgx535_vertex_status status;
    if (!out)
        return SGX535_VERTEX_INVALID;
    e = malloc(sizeof(*e)); /* the call's own: contexts may link on several threads */
    if (e) {
        memset(e, 0, offsetof(struct encoder, temp));
        memset(&e->code, 0, offsetof(struct sgx535_vertex_code, words));
        /* a lower limit is judged at the end: PRESSURE is then about a program that encodes */
        e->limit = temp_limit > SGX535_VERTEX_USUAL_TEMPS ? temp_limit : SGX535_VERTEX_USUAL_TEMPS;
        e->code_limit = code_limit;
    }
    status = e ? encode(e, in, count, outputs) : SGX535_VERTEX_RANGE;
    bool over_limit = status == SGX535_VERTEX_OK && e->code.temps > temp_limit;
    if (status == SGX535_VERTEX_OK) {
        if (over_limit)
            status = SGX535_VERTEX_RANGE;
        else
            memcpy(out, &e->code, sgx535_vertex_code_bytes(&e->code));
    }
    if (pressure)
        *pressure = over_limit || (e && e->temp_pressure);
    free(e);
    return status;
}

enum sgx535_vertex_status sgx535_vertex_passthrough(uint32_t outputs,
                                                    struct sgx535_vertex_code *out)
{
    struct sgx535_vertex_use_projection copy;
    if (!out || outputs > SGX535_VERTEX_OUTPUTS ||
        sgx535_vertex_use_project(outputs, &copy) != SGX535_VERTEX_USE_OK)
        return SGX535_VERTEX_INVALID;
    memset(out, 0, offsetof(struct sgx535_vertex_code, words));
    out->instruction_count = copy.instruction_count;
    memcpy(out->words, copy.words, 8u * copy.instruction_count);
    return SGX535_VERTEX_OK;
}

void sgx535_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3])
{
    task[0] = link | UINT32_C(0x00200000);
    task[1] = temps << 27 | (per_instance ? UINT32_C(0x04000000) : 0u);
    task[2] = temps >> 5;
}

/* PDS data: DS0 and DS1 interleaved by rows of eight dwords. */
static uint32_t ds0(uint32_t d)
{
    return d / 8u * 16u + d % 8u;
}
static uint32_t ds1(uint32_t d)
{
    return d / 8u * 16u + 8u + d % 8u;
}
#define PDS_HALT UINT32_C(0xaf000000)
/* movs doutd, ds0[2e], ds0[2e + 1] */
static uint32_t movs_doutd(uint32_t pair)
{
    return UINT32_C(0x07030223) | pair << 18;
}
enum sgx535_vertex_status sgx535_vertex_pds_build(const struct sgx535_vertex_pds_layout *in,
                                                  struct sgx535_vertex_pds *out)
{
    struct sgx535_vertex_pds p;
    uint32_t stride[SGX535_VERTEX_PDS_STRIDES], slot[SGX535_VERTEX_PDS_ELEMENTS];
    uint32_t strides = 0, e, n, code, top;
    if (!in || !out || !in->element_count || in->element_count > SGX535_VERTEX_PDS_ELEMENTS)
        return SGX535_VERTEX_INVALID;
    n = in->element_count;
    memset(&p, 0, sizeof(p));
    for (e = 0; e < n; e++) {
        const struct sgx535_vertex_pds_element *x = &in->element[e];
        uint32_t k;
        if (!x->dwords || x->dwords > 16u || (x->primary & 3u) ||
            x->primary > SGX535_VERTEX_ATTRIBUTES - ((x->dwords + 3u) & ~3u) ||
            x->stride > 0xffffu || (x->stride & 3u))
            return SGX535_VERTEX_RANGE;
        slot[e] = UINT32_MAX;
        if (!x->stride)
            continue;
        for (k = 0; k < strides && stride[k] != x->stride; k++) {
        }
        if (k == strides) {
            if (strides == SGX535_VERTEX_PDS_STRIDES)
                return SGX535_VERTEX_UNSUPPORTED;
            stride[strides++] = x->stride;
        }
        slot[e] = k;
    }
    /* DS0: each element's source address and descriptor, then DOUTU0/1; DS1: the strides, then
     * DOUTU2. */
    for (e = 0; e < n; e++) {
        p.source_word[e] = ds0(2u * e);
        p.words[ds0(2u * e + 1u)] = sgx535_vertex_dma_descriptor(
            in->element[e].primary, 1, in->element[e].dwords, SGX535_VERTEX_DMA_DRAW);
    }
    p.words[ds0(2u * n)] = in->task[0];
    p.words[ds0(2u * n + 1u)] = in->task[1];
    for (e = 0; e < strides; e++)
        p.words[ds1(e)] = stride[e];
    p.words[ds1(strides)] = in->task[2];
    top = ds0(2u * n + 1u) > ds1(strides) ? ds0(2u * n + 1u) : ds1(strides);
    p.data_words = (top + 4u) & ~3u;
    code = p.data_words;
    /* mul ds1[50 + 2k], ir0.l, ds1[k].l: the vertex's offset at stride k */
    for (e = 0; e < strides; e++)
        p.words[code++] = UINT32_C(0x67800040) | (2u * e) << 9 | (50u + 2u * e);
    /* movsa doutd, ds0[2e], ds0[2e + 1], ds1[50 + 2k]: address + offset */
    for (e = 0; e < n; e++)
        p.words[code++] = slot[e] == UINT32_MAX
                              ? movs_doutd(e)
                              : UINT32_C(0x2f000343) | e << 18 | (25u + slot[e]) << 13;
    /* (if0) movs doutu, ds0[2n], ds0[2n + 1], ds1[strides] */
    {
        uint32_t x = 2u + (strides & 1u);
        p.words[code++] = UINT32_C(0x03000005) | n << 18 | (strides >> 1) << 13 |
                          (UINT32_C(0x10) | x << 2 | x) << 5;
    }
    p.words[code++] = PDS_HALT;
    p.word_count = code;
    *out = p;
    return SGX535_VERTEX_OK;
}

enum sgx535_vertex_status sgx535_vertex_secondary_build(uint32_t dwords, const uint32_t task[3],
                                                        struct sgx535_vertex_secondary *out)
{
    struct sgx535_vertex_secondary p;
    struct sgx535_vertex_dma_plan dma;
    uint32_t code;
    if (!task || !out || dwords > SGX535_VERTEX_CONSTANTS ||
        sgx535_vertex_dma_build(dwords, SGX535_VERTEX_DMA_DRAW, &dma) != SGX535_VERTEX_DMA_OK)
        return SGX535_VERTEX_INVALID;
    memset(&p, 0, sizeof(p));
    p.transfer_count = dma.transfer_count;
    for (uint32_t t = 0; t < dma.transfer_count; t++) {
        p.words[ds0(2u * t + 1u)] = dma.transfers[t].descriptor_word;
        p.source_offset[t] = dma.transfers[t].source_byte_offset;
    }
    p.source_word[0] = ds0(0);
    p.source_word[1] = ds0(2);
    p.words[ds0(2u * p.transfer_count)] = task[0];
    p.words[ds0(2u * p.transfer_count + 1u)] = task[1];
    p.words[ds1(0)] = task[2];
    p.data_words = (ds1(0) + 4u) & ~3u;
    code = p.data_words;
    for (uint32_t t = 0; t < p.transfer_count; t++)
        p.words[code++] = movs_doutd(t);
    /* movs doutu, ds0[2t], ds0[2t + 1], ds1[0] */
    p.words[code++] = UINT32_C(0x07000345) | p.transfer_count << 18;
    p.words[code++] = PDS_HALT;
    p.word_count = code;
    *out = p;
    return SGX535_VERTEX_OK;
}

/* ---- one draw's program from a NIR vertex shader ---- */

/* A source of the draw's program: values move past the K unpacks first, an attribute component the
 * element lacks reads GL's default (0, 0, 0, 1), and a packed element's component reads its
 * unpack. */
static struct sgx535_vertex_source substituted(const struct sgx535_vertex_nir_program *p,
                                               const uint8_t components[SGX535_VERTEX_INPUTS],
                                               uint16_t (*unpacked)[4], uint32_t k,
                                               struct sgx535_vertex_source s)
{
    uint32_t input = s.index / 4u, c = s.index % 4u;
    if (s.kind == SGX535_VERTEX_VALUE)
        s.index = (uint16_t)(s.index + k);
    else if (s.kind == SGX535_VERTEX_ATTRIBUTE && c >= (components[input] & 7u)) {
        s.kind = SGX535_VERTEX_CONSTANT;
        s.index = (uint16_t)(c == 3u ? p->one : p->zero);
    } else if (s.kind == SGX535_VERTEX_ATTRIBUTE && (components[input] & SGX535_VERTEX_PACKED)) {
        s.kind = SGX535_VERTEX_VALUE;
        s.index = unpacked[input][c];
    }
    return s;
}
static bool plain(const struct sgx535_vertex_source *s)
{
    return !s->negate && !s->absolute;
}
static bool is_constant(const struct sgx535_vertex_source *s, uint32_t index)
{
    return s->kind == SGX535_VERTEX_CONSTANT && s->index == index && plain(s);
}
/* The adapter writes an fadd as MAD(x, 1, y). Where an operand is MAD(a, b, 0) that USES says
 * nothing else reads, the sum becomes MAD(+-a, b, y) and the product is dead. */
static void fuse(const struct sgx535_vertex_nir_program *p, struct sgx535_vertex_instruction *in,
                 uint32_t n, const uint32_t *uses)
{
    for (uint32_t i = 0; i < n; i++) {
        struct sgx535_vertex_instruction *x = &in[i];
        if (x->opcode != SGX535_VERTEX_MAD)
            continue;
        for (unsigned k = 0; k < 2; k++) {
            struct sgx535_vertex_source product = x->source[k == 0 ? 0 : 2],
                                        other = x->source[k == 0 ? 2 : 0];
            const struct sgx535_vertex_instruction *m;
            if (!is_constant(&x->source[1], p->one) || product.kind != SGX535_VERTEX_VALUE ||
                product.absolute || product.index >= i || uses[product.index] != 1u)
                continue;
            m = &in[product.index];
            /* a register may change between the product and the sum */
            if (m->opcode != SGX535_VERTEX_MAD || m->output >= 0 || m->reg ||
                !is_constant(&m->source[2], p->zero) ||
                m->source[0].kind == SGX535_VERTEX_REGISTER ||
                m->source[1].kind == SGX535_VERTEX_REGISTER)
                continue;
            x->source[0] = m->source[0];
            x->source[0].negate ^= product.negate;
            x->source[1] = m->source[1];
            x->source[2] = other;
            break;
        }
    }
}

static const struct sgx535_vertex_nir_output *output_at(const struct sgx535_vertex_nir_program *p,
                                                        uint16_t location)
{
    for (uint32_t k = 0; k < p->output_count && k < SGX535_VERTEX_NIR_OUTPUTS; k++)
        if (p->output[k].location == location)
            return &p->output[k];
    return NULL;
}

static uint16_t tc_location(const struct sgx535_vertex_tc *tc)
{
    return (uint16_t)(tc->location & ~(SGX535_VERTEX_UNWRITTEN | SGX535_VERTEX_FROM_Z |
                                       SGX535_VERTEX_TWIN | SGX535_VERTEX_LARGER));
}

struct link_work {
    struct sgx535_vertex_instruction in[SGX535_VERTEX_MAX_INSTRUCTIONS],
        work[SGX535_VERTEX_MAX_INSTRUCTIONS];
    uint32_t map[SGX535_VERTEX_MAX_INSTRUCTIONS], uses[SGX535_VERTEX_MAX_INSTRUCTIONS];
    bool live[SGX535_VERTEX_MAX_INSTRUCTIONS + 1u]; /* one behind the last: a branch to the end */
    uint16_t unpacked[SGX535_VERTEX_INPUTS][4];
    /* The first encode's answer by form (forward): one step gives each form one limit of its own
     * order, whatever the round, so a later round takes it from here. */
    struct link_unscheduled {
        bool done, pressure;
        enum sgx535_vertex_status status;
    } unscheduled[2];
};

/* What the outputs, branches and stores need of the TOTAL instructions of work, into live. A write
 * of a register counts once an instruction that is needed reads the register: a loop hands values
 * on that only an output outside this link reads. */
static bool find_live(struct link_work *w, uint32_t total,
                      const struct sgx535_vertex_source *result, uint32_t outputs)
{
    bool read[SGX535_VERTEX_REGISTERS] = {false}, again = true;
    memset(w->live, 0, total * sizeof(*w->live));
    for (uint32_t o = 0; o < outputs; o++)
        if (result[o].kind == SGX535_VERTEX_VALUE) {
            if (result[o].index >= total)
                return false;
            w->live[result[o].index] = true;
        } else if (result[o].kind == SGX535_VERTEX_REGISTER &&
                   result[o].index < SGX535_VERTEX_REGISTERS) {
            read[result[o].index] = true;
        }
    while (again) {
        again = false;
        for (uint32_t i = total; i-- > 0;) {
            const struct sgx535_vertex_instruction *x = &w->work[i];
            const bool unread = x->reg && x->reg <= SGX535_VERTEX_REGISTERS && !read[x->reg - 1u];
            w->live[i] |= effect(x) && !unread;
            for (unsigned j = 0; w->live[i] && j < sources(x->opcode); j++) {
                const struct sgx535_vertex_source *s = &x->source[j];
                if (s->kind == SGX535_VERTEX_VALUE && s->index < i) {
                    w->live[s->index] = true;
                } else if (s->kind == SGX535_VERTEX_REGISTER &&
                           s->index < SGX535_VERTEX_REGISTERS && !read[s->index]) {
                    read[s->index] = true;
                    again = true;
                }
            }
        }
    }
    return true;
}

/* S past a value forward_constant_factors() replaced (LIVE). */
static struct sgx535_vertex_source forwarded(const struct link_work *w, uint32_t total,
                                             struct sgx535_vertex_source s)
{
    if (s.kind == SGX535_VERTEX_VALUE && s.index < total && w->live[s.index]) {
        const struct sgx535_vertex_source same = w->work[s.index].source[0];
        s.kind = same.kind, s.index = same.index;
    }
    return s;
}
/* What an attribute's defaults make of the MADs past the K unpacks, where NIR would have folded
 * written ones. A product by 0.0 leaves its addend, and 1.0 x - 0.0 is x: their readers take that
 * instead. The first differs from the sum only for an infinite or NaN other factor and an addend
 * -0.0, the second in nothing. A register may change before the reader, and not every reader takes
 * a modifier: such a MAD stays. fuse() has run, so what it joins does not depend on this.
 *
 * MAD's first factor is a temporary or PA (encode() moves another into a temporary): 1.0 times an
 * SA factor plus a temporary or PA becomes that addend times 1.0 plus the factor. Both products are
 * exact and the sum commutes, so the bits are the same for every operand. */
static void forward_constant_factors(struct link_work *w, const struct sgx535_vertex_nir_program *p,
                                     uint32_t k, uint32_t total,
                                     struct sgx535_vertex_source *result, uint32_t outputs)
{
    memset(w->live, 0, total * sizeof(*w->live));
    for (uint32_t i = k; i < total; i++) {
        struct sgx535_vertex_instruction *x = &w->work[i];
        struct sgx535_vertex_source *s = x->source, same;
        for (unsigned j = 0; j < sources(x->opcode); j++)
            s[j] = forwarded(w, total, s[j]);
        if (x->opcode != SGX535_VERTEX_MAD)
            continue;
        const bool gone = is_constant(&s[0], p->zero) || is_constant(&s[1], p->zero);
        same = s[gone ? 2 : 0];
        if ((gone || (is_constant(&s[1], p->one) && s[2].kind == SGX535_VERTEX_CONSTANT &&
                      s[2].index == p->zero && s[2].negate)) &&
            defines_value(x) && plain(&same) && same.kind != SGX535_VERTEX_REGISTER) {
            w->live[i] = true;
            s[0] = same;
        } else if (s[0].kind == SGX535_VERTEX_CONSTANT && s[1].kind == SGX535_VERTEX_CONSTANT &&
                   s[2].kind != SGX535_VERTEX_CONSTANT &&
                   (is_constant(&s[0], p->one) || is_constant(&s[1], p->one))) {
            const bool first = is_constant(&s[0], p->one);
            const struct sgx535_vertex_source addend = s[2];
            s[2] = s[first];
            s[1] = s[!first];
            s[0] = addend;
        }
    }
    for (uint32_t o = 0; o < outputs; o++)
        result[o] = forwarded(w, total, result[o]);
}

/* A register's snapshot is forwarded only within its block and before the register is written; an
 * output's stays a snapshot until its export. */
static uint32_t forward_register_copies(struct link_work *w, uint32_t count,
                                        struct sgx535_vertex_source *result, uint32_t outputs)
{
    const uint32_t kept = UINT32_MAX;
    uint32_t next = 0;
    memset(w->live, 0, (count + 1u) * sizeof(*w->live));
    w->live[0] = true;
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_vertex_instruction *x = &w->in[i];
        if (x->opcode != SGX535_VERTEX_BR)
            continue;
        if (i + 1u < count)
            w->live[i + 1u] = true;
        if (x->target < count)
            w->live[x->target] = true;
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_vertex_instruction *x = &w->in[i];
        bool safe = true, used = false;
        w->uses[i] = kept;
        if (w->live[i] || x->opcode != SGX535_VERTEX_MOV || x->output >= 0 || x->reg ||
            x->source[0].kind != SGX535_VERTEX_REGISTER || !plain(&x->source[0]) ||
            x->source[0].index >= SGX535_VERTEX_REGISTERS)
            continue;
        uint32_t end = i + 1u, reg = x->source[0].index + 1u;
        while (end < count && !w->live[end] && w->in[end - 1u].reg != reg)
            end++;
        for (uint32_t o = 0; o < outputs; o++)
            if (result[o].kind == SGX535_VERTEX_VALUE && result[o].index == i)
                safe = false;
        for (uint32_t j = i + 1u; safe && j < count; j++)
            for (unsigned k = 0; k < sources(w->in[j].opcode); k++) {
                const struct sgx535_vertex_source *source = &w->in[j].source[k];
                if (source->kind != SGX535_VERTEX_VALUE || source->index != i)
                    continue;
                used = true;
                if (j >= end || w->in[j].uniform != x->uniform) {
                    safe = false;
                    break;
                }
            }
        if (safe && used)
            w->uses[i] = reg - 1u;
    }
    for (uint32_t i = 0; i < count; i++) {
        w->map[i] = next;
        next += w->uses[i] == kept;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (w->uses[i] != kept)
            continue;
        struct sgx535_vertex_instruction x = w->in[i];
        if (x.opcode == SGX535_VERTEX_BR)
            x.target = (uint16_t)(x.target == count ? next : w->map[x.target]);
        for (unsigned k = 0; k < sources(x.opcode); k++) {
            struct sgx535_vertex_source *source = &x.source[k];
            if (source->kind != SGX535_VERTEX_VALUE)
                continue;
            uint32_t old = source->index;
            if (w->uses[old] == kept)
                source->index = (uint16_t)w->map[old];
            else {
                source->kind = SGX535_VERTEX_REGISTER;
                source->index = (uint16_t)w->uses[old];
            }
        }
        w->work[w->map[i]] = x;
    }
    memcpy(w->in, w->work, next * sizeof(*w->in));
    for (uint32_t o = 0; o < outputs; o++)
        if (result[o].kind == SGX535_VERTEX_VALUE)
            result[o].index = (uint16_t)w->map[result[o].index];
    memset(w->uses, 0, next * sizeof(*w->uses));
    for (uint32_t i = 0; i < next; i++)
        for (unsigned k = 0; k < sources(w->in[i].opcode); k++)
            if (w->in[i].source[k].kind == SGX535_VERTEX_VALUE)
                w->uses[w->in[i].source[k].index]++;
    for (uint32_t o = 0; o < outputs; o++)
        if (result[o].kind == SGX535_VERTEX_VALUE)
            w->uses[result[o].index]++;
    return next;
}

/* Computes each output's dependencies just before use, in postorder, to lower register pressure. An
 * instruction no output reads (a local store, the area) is never scheduled, and the count then
 * refuses the program. */
static bool schedule_outputs(struct link_work *w, uint32_t count)
{
    uint32_t *map = w->map, *stack = w->uses;
    uint32_t scheduled = 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_vertex_instruction *x = &w->in[i];
        if (control(x) || x->reg || x->opcode == SGX535_VERTEX_LOAD4)
            return false;
        for (unsigned j = 0; j < sources(x->opcode); j++)
            if (x->source[j].kind == SGX535_VERTEX_REGISTER)
                return false;
        map[i] = count;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t depth = 0;
        if (w->in[i].output < 0)
            continue;
        stack[depth++] = i;
        while (depth) {
            uint32_t at = stack[depth - 1u];
            uint32_t dependency = count;
            struct sgx535_vertex_instruction x = w->in[at];
            /* The accumulator before the factors keeps each product's inputs close to their use. */
            for (unsigned j = sources(x.opcode); j-- > 0;) {
                struct sgx535_vertex_source *s = &x.source[j];
                if (s->kind != SGX535_VERTEX_VALUE)
                    continue;
                if (map[s->index] == count) {
                    dependency = s->index;
                    break;
                }
                s->index = (uint16_t)map[s->index];
            }
            if (dependency != count) {
                stack[depth++] = dependency;
                continue;
            }
            depth--;
            map[at] = scheduled;
            w->work[scheduled++] = x;
        }
    }
    return scheduled == count;
}

/* The N instructions of in, the first UNPACKS of them those of packed elements, with these anew ahead
 * of each reader: no temporary holds a component between two of them. A component is one unpack or,
 * for SNORM, three instructions that read each other. A branch to a reader goes to its unpacks.
 * Returns the new count, more than SGX535_VERTEX_MAX_INSTRUCTIONS where they do not fit. */
static uint32_t unpack_again(struct link_work *w, uint32_t n, uint32_t unpacks)
{
    uint32_t *at = w->map, *start = w->uses, count = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct sgx535_vertex_instruction x = w->in[i];
        start[i] = count;
        if (i < unpacks && x.output < 0)
            continue;
        for (unsigned j = 0; j < sources(x.opcode); j++) {
            const struct sgx535_vertex_source *read = w->in[i].source;
            const uint32_t value = read[j].index;
            unsigned same = 0;
            if (read[j].kind != SGX535_VERTEX_VALUE)
                continue;
            while (same < j &&
                   (read[same].kind != SGX535_VERTEX_VALUE || read[same].index != value))
                same++;
            if (value >= unpacks || same < j) {
                x.source[j].index = value >= unpacks ? (uint16_t)at[value] : x.source[same].index;
                continue;
            }
            uint32_t from = value;
            while (w->in[from].source[0].kind == SGX535_VERTEX_VALUE)
                from--;
            for (; from <= value; from++, count++) {
                if (count >= SGX535_VERTEX_MAX_INSTRUCTIONS)
                    return SGX535_VERTEX_MAX_INSTRUCTIONS + 1u;
                w->work[count] = w->in[from];
                if (w->in[from].source[0].kind == SGX535_VERTEX_VALUE)
                    w->work[count].source[0].index = (uint16_t)(count - 1u);
            }
            x.source[j].index = (uint16_t)(count - 1u);
        }
        if (count >= SGX535_VERTEX_MAX_INSTRUCTIONS)
            return SGX535_VERTEX_MAX_INSTRUCTIONS + 1u;
        at[i] = count;
        w->work[count++] = x;
    }
    for (uint32_t i = 0; i < count; i++)
        if (w->work[i].opcode == SGX535_VERTEX_BR)
            w->work[i].target =
                (uint16_t)(w->work[i].target < n ? start[w->work[i].target] : count);
    memcpy(w->in, w->work, count * sizeof(*w->in));
    return count;
}

static enum sgx535_vertex_status encode_linked(struct link_work *w, uint32_t count,
                                               uint32_t outputs, bool forward, uint32_t temps,
                                               uint32_t scheduled_temps, uint32_t code_limit,
                                               struct sgx535_vertex_code *out)
{
    struct link_unscheduled *u = &w->unscheduled[forward];
    if (!u->done) {
        u->status = sgx535_vertex_encode_within(w->in, count, outputs, temps, code_limit,
                                                &u->pressure, out);
        u->done = true;
    }
    if (u->pressure && schedule_outputs(w, count))
        return sgx535_vertex_encode_within(w->work, count, outputs, scheduled_temps, code_limit,
                                           NULL, out);
    return u->status;
}

/* The form of the sampler SAMPLE reads. NULL for a link without forms, for an expanded read (its
 * target is SGX535_VERTEX_STATE words) and for a unit out of range, which only POULSBACK_SELFCHECK
 * tests. */
static const struct sgx535_vertex_sampler *
sampler_form(const struct sgx535_vertex_nir_program *p,
             const struct sgx535_vertex_sampler *samplers,
             const struct sgx535_vertex_instruction *sample)
{
    if (!samplers ||
        (sample->target < p->constant_count &&
         p->constant[sample->target].kind == SGX535_VERTEX_STATE) ||
        (POULSBACK_SELFCHECK && (sample->target + 2u >= p->constant_count ||
                                 p->constant[sample->target].kind != SGX535_VERTEX_TEXTURE ||
                                 p->constant[sample->target].value >> 2 >= SGX535_VERTEX_SAMPLERS)))
        return NULL;
    return &samplers[p->constant[sample->target].value >> 2];
}

/* Replaces the CHANNEL at WORK[I] (GL's component CONDITION) by what its sampler's form reads: the
 * unpack of the byte the swizzle names, or 0.0 or 1.0 for a channel the texel lacks. */
static enum sgx535_vertex_status texel_channel(const struct sgx535_vertex_nir_program *p,
                                               const struct sgx535_vertex_sampler *samplers,
                                               struct sgx535_vertex_instruction *work, uint32_t i)
{
    static const uint8_t bgra[4] = {2, 1, 0, 3}, channels[] = {4, 1, 2};
    struct sgx535_vertex_instruction *x = &work[i];
    const struct sgx535_vertex_sampler *form;
    const struct sgx535_vertex_instruction *sample;
    unsigned channel;
    if (!samplers)
        return SGX535_VERTEX_UNSUPPORTED;
    if (POULSBACK_SELFCHECK &&
        (x->source[0].kind != SGX535_VERTEX_VALUE || x->source[0].index >= i))
        return SGX535_VERTEX_INVALID;
    sample = &work[x->source[0].index];
    if (POULSBACK_SELFCHECK && (!sample_op(sample->opcode) || x->condition > 3u))
        return SGX535_VERTEX_INVALID;
    form = sampler_form(p, samplers, sample);
    if (POULSBACK_SELFCHECK && !form)
        return SGX535_VERTEX_INVALID;
    if (POULSBACK_SELFCHECK &&
        (form->texel > SGX535_VERTEX_TEXEL_U88 || form->swizzle[0] > 6u || form->swizzle[1] > 6u ||
         form->swizzle[2] > 6u || form->swizzle[3] > 6u || form->lod_cutoff > 1u))
        return SGX535_VERTEX_INVALID;
    channel = form->swizzle[x->condition] ? form->swizzle[x->condition] - 1u : x->condition;
    if (channel < channels[form->texel])
        *x = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_UNPACK_OP(
                SGX535_VERTEX_U8_UNORM,
                form->texel == SGX535_VERTEX_TEXEL_U8X4 ? bgra[channel] : channel),
            .output = -1,
            .source = {x->source[0]},
            .uniform = x->uniform};
    else
        *x = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = -1,
            .source = {{SGX535_VERTEX_CONSTANT, 0, 0,
                        (uint16_t)(channel == 3u || channel == 5u ? p->one : p->zero)}},
            .uniform = x->uniform};
    return SGX535_VERTEX_OK;
}

static enum sgx535_vertex_status
link_program(struct link_work *w, const struct sgx535_vertex_nir_program *p,
             const uint8_t components[SGX535_VERTEX_INPUTS], const struct sgx535_vertex_tc *tc,
             uint32_t tc_count, uint8_t clip_planes, const struct sgx535_vertex_sampler *samplers,
             struct sgx535_vertex_code *out, bool forward, uint32_t temps, uint32_t scheduled_temps,
             enum sgx535_vertex_step step)
{
    const bool long_code = step >= SGX535_VERTEX_STEP_LONG;
    const uint32_t limit =
        long_code ? SGX535_VERTEX_MAX_INSTRUCTIONS : SGX535_VERTEX_USUAL_INSTRUCTIONS;
    struct sgx535_vertex_instruction *in = w->in, *work = w->work;
    uint32_t *map = w->map, *uses = w->uses;
    bool *live = w->live;
    uint16_t (*unpacked)[4] = w->unpacked;
    struct sgx535_vertex_source result[SGX535_VERTEX_OUTPUTS];
    bool clamp[SGX535_VERTEX_OUTPUTS] = {false}, branches = false;
    uint8_t clip[SGX535_VERTEX_OUTPUTS] = {0}; /* 1 + the packed plane of a clip dword */
    uint32_t outputs = 4, n = 0, k = 0, total;
    int32_t larger = -1; /* the dword of a LARGER point size */
    if (!p || !components || !out || (tc_count && !tc) || tc_count > SGX535_VERTEX_LINK_TCS ||
        p->count > SGX535_VERTEX_MAX_INSTRUCTIONS || p->zero >= SGX535_VERTEX_CONSTANTS ||
        p->one >= SGX535_VERTEX_CONSTANTS || p->output_count > SGX535_VERTEX_NIR_OUTPUTS)
        return SGX535_VERTEX_INVALID;
    for (uint32_t t = 0; t < tc_count; t++)
        if (!tc[t].components || tc[t].components > 4u ||
            (tc[t].guest_component &&
             (tc[t].guest_component < 2u || tc[t].guest_component >= tc[t].components)) ||
            ((tc[t].location & SGX535_VERTEX_FROM_Z) &&
             (tc[t].components > 2u || tc[t].guest_component)) ||
            ((tc[t].location & SGX535_VERTEX_TWIN) &&
             ((tc[t].location & SGX535_VERTEX_FROM_Z) || tc[t].guest_component)))
            return SGX535_VERTEX_INVALID;
    if (!p->has_position)
        return SGX535_VERTEX_UNSUPPORTED;
    for (uint32_t t = 0; t < tc_count; t++)
        if (tc_location(&tc[t]) == SGX535_VERTEX_POINT_SIZE && tc[t].components != 1u)
            return SGX535_VERTEX_INVALID;
    for (uint32_t t = 0, dwords = 4u + (uint32_t)__builtin_popcount(clip_planes); t < tc_count; t++)
        if ((dwords += tc[t].components) > SGX535_VERTEX_OUTPUTS)
            return SGX535_VERTEX_UNSUPPORTED;
    for (uint32_t i = 0; i < SGX535_VERTEX_INPUTS; i++) {
        uint32_t f = components[i];
        bool sign = f & SGX535_VERTEX_SIGNED, raw = f & SGX535_VERTEX_RAW;
        if (!(f & 7u) || (f & 7u) > 4u || (!(f & SGX535_VERTEX_PACKED) && f > 4u) ||
            ((f & SGX535_VERTEX_BGRA) && !fixed_layout(f) && !half_layout(f) && !word_layout(f) &&
             (f & (SGX535_VERTEX_SHORT | SGX535_VERTEX_SIGNED | SGX535_VERTEX_RAW))) ||
            (sign && !raw && !half_layout(f) &&
             (!p->snorm8 || p->snorm8 >= SGX535_VERTEX_CONSTANTS || !p->snorm16 ||
              p->snorm16 >= SGX535_VERTEX_CONSTANTS)))
            return SGX535_VERTEX_INVALID;
    }
    /* A packed element's components the program reads are unpacked once, first. SNORM is then
     * scaled and clamped to Gallium's value (HW-SHADER-014). */
    for (uint32_t i = 0; i < p->input_count && i < SGX535_VERTEX_INPUTS; i++)
        for (uint32_t c = 0; (components[i] & SGX535_VERTEX_PACKED) && c < (components[i] & 7u);
             c++)
            if (p->input_components[i] >> c & 1u) {
                bool wide = components[i] & SGX535_VERTEX_SHORT;
                bool sign = components[i] & SGX535_VERTEX_SIGNED,
                     raw = components[i] & SGX535_VERTEX_RAW;
                bool normalize_signed = sign && !raw && !half_layout(components[i]);
                if (k + (normalize_signed ? 3u : 1u) > limit)
                    return SGX535_VERTEX_RANGE;
                work[k++] = unpack_element(components[i], i, c);
                if (normalize_signed) { /* times the scale, then at least -1 */
                    struct sgx535_vertex_source v = {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)(k - 1u)},
                                                scale = {SGX535_VERTEX_CONSTANT, 0, 0,
                                                         (uint16_t)(wide ? p->snorm16 : p->snorm8)},
                                                zero = {SGX535_VERTEX_CONSTANT, 0, 0,
                                                        (uint16_t)p->zero},
                                                minus_one = {SGX535_VERTEX_CONSTANT, 1, 0,
                                                             (uint16_t)p->one};
                    work[k++] = (struct sgx535_vertex_instruction){
                        .opcode = SGX535_VERTEX_MAD, .output = -1, .source = {v, scale, zero}};
                    v.index = (uint16_t)(k - 1u);
                    work[k++] = (struct sgx535_vertex_instruction){
                        .opcode = SGX535_VERTEX_MAX, .output = -1, .source = {v, minus_one}};
                }
                unpacked[i][c] = (uint16_t)(k - 1u);
            }
    total = k + p->count;
    if (total > limit)
        return SGX535_VERTEX_RANGE;
    for (uint32_t o = 0; o < 4u; o++)
        result[o] = substituted(p, components, unpacked, k, p->position[o]);
    for (uint32_t t = 0; t < tc_count; t++) {
        const struct sgx535_vertex_nir_output *o =
            tc[t].location & SGX535_VERTEX_UNWRITTEN ? NULL
            : tc[t].location & SGX535_VERTEX_TWIN &&
                    output_at(p, (uint16_t)(SGX535_VERTEX_TWIN | t))
                ? output_at(p, (uint16_t)(SGX535_VERTEX_TWIN | t))
                : output_at(p, tc_location(&tc[t]));
        /* A component the program does not write takes GL's default, w 1.0; NIR drops those the
         * fragment program does not read. An unwritten point size is 1.0. */
        for (uint32_t c = 0; c < tc[t].components; c++, outputs++) {
            const bool guest = tc[t].guest_component && c == tc[t].guest_component;
            const struct sgx535_vertex_nir_output *d = guest ? output_at(p, tc[t].guest) : o;
            const uint32_t from =
                guest ? 0u : (tc[t].location & SGX535_VERTEX_FROM_Z ? 2u : 0u) + c;
            result[outputs] =
                d && d->written >> from & 1u
                    ? substituted(p, components, unpacked, k, d->source[from])
                    : (struct sgx535_vertex_source){
                          SGX535_VERTEX_CONSTANT, 0, 0,
                          (uint16_t)(!guest && (from == 3u ||
                                                tc_location(&tc[t]) == SGX535_VERTEX_POINT_SIZE)
                                         ? p->one
                                         : p->zero)};
            clamp[outputs] = d && d->clamp && !tc[t].unclamped;
            if (tc[t].location & SGX535_VERTEX_LARGER)
                larger = (int32_t)outputs;
        }
    }
    /* The clip dwords follow, one per enabled plane in GL order: its distance, packed. */
    for (uint32_t plane = 0, packed = 0; plane < 8u; plane++) {
        const struct sgx535_vertex_nir_output *o;
        if (!((uint32_t)clip_planes >> plane & 1u))
            continue;
        o = output_at(p, (uint16_t)(SGX535_VERTEX_CLIP_DIST0 + plane / 4u));
        if (!o || !(o->written >> (plane % 4u) & 1u))
            return SGX535_VERTEX_INVALID;
        result[outputs] = substituted(p, components, unpacked, k, o->source[plane % 4u]);
        clip[outputs++] = (uint8_t)(++packed);
    }
    /* Readers are counted over the whole program: a product that also feeds a dropped output
     * stays. */
    memset(uses, 0, total * sizeof(*uses));
    for (uint32_t i = 0; i < k; i++)
        for (unsigned j = 0; j < sources(work[i].opcode); j++)
            if (work[i].source[j].kind == SGX535_VERTEX_VALUE)
                uses[work[i].source[j].index]++;
    for (uint32_t i = k; i < total; i++) {
        work[i] = p->instruction[i - k];
        if (work[i].opcode == SGX535_VERTEX_SAMPLE_COMPARE) /* an expanded read's alone */
            return SGX535_VERTEX_UNSUPPORTED;
        if (work[i].opcode == SGX535_VERTEX_BR) {
            if (work[i].target > p->count)
                return SGX535_VERTEX_INVALID;
            work[i].target = (uint16_t)(work[i].target + k);
            branches = true;
        }
        for (unsigned j = 0; j < sources(work[i].opcode); j++) {
            if (work[i].source[j].kind == SGX535_VERTEX_VALUE && work[i].source[j].index >= i - k)
                return SGX535_VERTEX_INVALID;
            work[i].source[j] = substituted(p, components, unpacked, k, work[i].source[j]);
            if (work[i].source[j].kind == SGX535_VERTEX_VALUE)
                uses[work[i].source[j].index]++;
        }
        if (sample_op(work[i].opcode)) {
            const struct sgx535_vertex_sampler *form = sampler_form(p, samplers, &work[i]);
            work[i].condition = form && form->lod_cutoff;
        }
        if (work[i].opcode == SGX535_VERTEX_CHANNEL) {
            enum sgx535_vertex_status status = texel_channel(p, samplers, work, i);
            if (status)
                return status;
        }
    }
    for (uint32_t o = 0; o < 4u + 4u * p->output_count; o++) {
        const struct sgx535_vertex_nir_output *x = o < 4u ? NULL : &p->output[o / 4u - 1u];
        struct sgx535_vertex_source s;
        if (x && !(x->written >> o % 4u & 1u))
            continue;
        s = substituted(p, components, unpacked, k, x ? x->source[o % 4u] : p->position[o]);
        if (s.kind == SGX535_VERTEX_VALUE && s.index < total)
            uses[s.index]++;
    }
    fuse(p, work, total, uses);
    forward_constant_factors(w, p, k, total, result, outputs);
    /* Keeps what is needed, renumbered; a branch to a dropped instruction continues at the next one
     * kept. */
    if (!find_live(w, total, result, outputs))
        return SGX535_VERTEX_INVALID;
    memset(uses, 0, total * sizeof(*uses));
    for (uint32_t i = 0; i < total; i++) {
        map[i] = n;
        if (!live[i])
            continue;
        in[n] = work[i];
        for (unsigned j = 0; j < sources(work[i].opcode); j++) {
            struct sgx535_vertex_source *s = &in[n].source[j];
            if (s->kind == SGX535_VERTEX_VALUE && s->index < i && live[s->index]) {
                s->index = (uint16_t)map[s->index];
                uses[s->index]++;
            }
        }
        n++;
    }
    const uint32_t unpacks = k < total ? map[k] : n;
    for (uint32_t i = 0; i < n; i++)
        if (in[i].opcode == SGX535_VERTEX_BR)
            in[i].target = (uint16_t)(in[i].target < total ? map[in[i].target] : n);
    for (uint32_t o = 0; o < outputs; o++)
        if (result[o].kind == SGX535_VERTEX_VALUE) {
            result[o].index = (uint16_t)map[result[o].index];
            uses[result[o].index]++;
        }
    if (forward)
        n = forward_register_copies(w, n, result, outputs);
    /* The defining instruction writes the output itself when nothing else reads the value and no
     * branch can skip it; else a move does (a MAX of the value with itself when it carries
     * modifiers). A vertex colour is clamped to [0, 1] unless its source is there already. */
    for (uint32_t o = 0; o < outputs; o++) {
        struct sgx535_vertex_source s = result[o];
        if (n + 2u > limit)
            return SGX535_VERTEX_RANGE;
        if (clip[o])
            in[n++] = (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_CLIP,
                                                         .output = (int8_t)o,
                                                         .source = {s},
                                                         .target = (uint16_t)(clip[o] - 1u)};
        else if ((int32_t)o == larger)
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD,
                .output = (int8_t)o,
                .source = {s,
                           {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)p->one},
                           {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)p->one}}};
        else if (clamp[o] && !is_constant(&s, p->zero) && !is_constant(&s, p->one) &&
                 !(s.kind == SGX535_VERTEX_VALUE && plain(&s) &&
                   unorm8_unpack(in[s.index].opcode))) {
            const struct sgx535_vertex_source zero = {SGX535_VERTEX_CONSTANT, 0, 0,
                                                      (uint16_t)p->zero},
                                              one = {SGX535_VERTEX_CONSTANT, 0, 0,
                                                     (uint16_t)p->one},
                                              t = {SGX535_VERTEX_VALUE, 0, 0, (uint16_t)n};
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAX, .output = -1, .source = {s, zero}};
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MIN, .output = (int8_t)o, .source = {t, one}};
        } else if (s.kind == SGX535_VERTEX_VALUE && plain(&s) && uses[s.index] == 1u &&
                   in[s.index].output < 0 && !branches &&
                   in[s.index].opcode != SGX535_VERTEX_LOCAL_LOAD) /* a load cannot write one */
            in[s.index].output = (int8_t)o;
        else if (plain(&s))
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MOV, .output = (int8_t)o, .source = {s}};
        else
            in[n++] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAX, .output = (int8_t)o, .source = {s, s}};
    }
    if (step == SGX535_VERTEX_STEP_UNPACK &&
        (n = unpack_again(w, n, unpacks)) > SGX535_VERTEX_MAX_INSTRUCTIONS)
        return SGX535_VERTEX_RANGE;
    return encode_linked(w, n, outputs, forward, temps, scheduled_temps,
                         long_code ? SGX535_VERTEX_MAX_CODE : SGX535_VERTEX_USUAL_CODE, out);
}
#define OBSERVED_TEMPS 11u
static enum sgx535_vertex_status
link_attempts(struct link_work *w, const struct sgx535_vertex_nir_program *p,
              const uint8_t components[SGX535_VERTEX_INPUTS], const struct sgx535_vertex_tc *tc,
              uint32_t tc_count, uint8_t clip_planes, const struct sgx535_vertex_sampler *samplers,
              uint32_t scheduled_temps, struct sgx535_vertex_code *out)
{
    enum sgx535_vertex_status status =
        link_program(w, p, components, tc, tc_count, clip_planes, samplers, out, false,
                     SGX535_VERTEX_USUAL_TEMPS, scheduled_temps, SGX535_VERTEX_STEP_ORDINARY);
    if (status == SGX535_VERTEX_RANGE)
        status = link_program(w, p, components, tc, tc_count, clip_planes, samplers, out, true,
                              OBSERVED_TEMPS, scheduled_temps, SGX535_VERTEX_STEP_ORDINARY);
    return status;
}

static bool has_registers(const struct sgx535_vertex_nir_program *p)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (p->instruction[i].reg)
            return true;
    return false;
}
/* Puts the form that reads registers in place into OUT, a link of the same program, when that is
 * shorter and takes no more temporaries: it has no copy ahead of each reader in a round. */
static void link_shorter(struct link_work *w, const struct sgx535_vertex_nir_program *p,
                         const uint8_t components[SGX535_VERTEX_INPUTS],
                         const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
                         const struct sgx535_vertex_sampler *samplers,
                         struct sgx535_vertex_code *out)
{
    struct sgx535_vertex_code *code = malloc(sizeof(*code));
    memset(w->unscheduled, 0, sizeof(w->unscheduled));
    if (code &&
        link_program(w, p, components, tc, tc_count, clip_planes, samplers, code, true, out->temps,
                     out->temps, SGX535_VERTEX_STEP_ORDINARY) == SGX535_VERTEX_OK &&
        code->instruction_count < out->instruction_count)
        memcpy(out, code, sgx535_vertex_code_bytes(code));
    free(code);
}

enum sgx535_vertex_status sgx535_vertex_nir_link_step(
    const struct sgx535_vertex_nir_program *p, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
    enum sgx535_vertex_step step, struct sgx535_vertex_code *out)
{
    struct link_work *w = malloc(sizeof(*w));
    enum sgx535_vertex_status status = SGX535_VERTEX_RANGE;

    if (!w)
        return status;
    memset(w->unpacked, 0, sizeof(w->unpacked));
    memset(w->unscheduled, 0, sizeof(w->unscheduled));
    if (step != SGX535_VERTEX_STEP_ORDINARY) {
        const uint32_t temps =
            step == SGX535_VERTEX_STEP_OWN_ORDER ? SGX535_VERTEX_USUAL_TEMPS : SGX535_VERTEX_TEMPS;
        status = link_program(w, p, components, tc, tc_count, clip_planes, samplers, out, true,
                              temps, temps, step);
        free(w);
        return status;
    }
    status =
        link_attempts(w, p, components, tc, tc_count, clip_planes, samplers, OBSERVED_TEMPS, out);
    /* More scheduled temporaries, and with a later STEP more of all, only after a refusal, so that
     * a program that links keeps its encoding. */
    if (status == SGX535_VERTEX_RANGE)
        status = link_attempts(w, p, components, tc, tc_count, clip_planes, samplers,
                               SGX535_VERTEX_USUAL_TEMPS, out);
    if (status == SGX535_VERTEX_OK && has_registers(p))
        link_shorter(w, p, components, tc, tc_count, clip_planes, samplers, out);
    free(w);
    return status;
}

/* S past the MOV hops that pass a value unchanged. */
static struct sgx535_vertex_source copied(const struct sgx535_vertex_nir_program *p,
                                          struct sgx535_vertex_source s)
{
    for (unsigned hop = 0; hop < 8u && s.kind == SGX535_VERTEX_VALUE && !s.negate && !s.absolute;
         hop++) {
        if (s.index >= p->count || p->instruction[s.index].opcode != SGX535_VERTEX_MOV ||
            p->instruction[s.index].output >= 0 || p->instruction[s.index].reg)
            break;
        s = p->instruction[s.index].source[0];
    }
    return s;
}

static bool source_is_one(const struct sgx535_vertex_nir_program *p,
                          const uint8_t components[SGX535_VERTEX_INPUTS],
                          struct sgx535_vertex_source s)
{
    s = copied(p, s);
    if (s.negate)
        return false;
    if (s.kind == SGX535_VERTEX_CONSTANT && s.index < p->constant_count)
        return s.index == p->one || (p->constant[s.index].kind == SGX535_VERTEX_LITERAL &&
                                     p->constant[s.index].value == UINT32_C(0x3f800000));
    if (s.kind == SGX535_VERTEX_ATTRIBUTE) {
        const uint32_t input = s.index / 4u, c = s.index % 4u;
        return input < SGX535_VERTEX_INPUTS && c == 3u && (components[input] & 7u) <= 3u;
    }
    return false;
}

/* Instructions appended to such code run last. */
static bool straight_line(const struct sgx535_vertex_nir_program *p)
{
    for (uint32_t i = 0; i < p->count; i++) {
        const struct sgx535_vertex_instruction *in = &p->instruction[i];
        if (in->reg || in->output >= 0 || in->opcode == SGX535_VERTEX_TEST ||
            in->opcode == SGX535_VERTEX_BR || in->opcode == SGX535_VERTEX_LOCAL_AREA ||
            in->opcode == SGX535_VERTEX_LOCAL_INDEX || in->opcode == SGX535_VERTEX_LOCAL_LOAD ||
            in->opcode == SGX535_VERTEX_LOCAL_STORE)
            return false;
    }
    return true;
}

static int output_of(const struct sgx535_vertex_nir_program *p, uint16_t location)
{
    for (uint32_t o = 0; o < p->output_count; o++)
        if (p->output[o].location == location)
            return (int)o;
    return -1;
}

/* The input whose components 0 and 1 SOURCE's first two pass unchanged, or -1. */
static int pair_input(const struct sgx535_vertex_nir_program *p,
                      const struct sgx535_vertex_source source[2])
{
    const struct sgx535_vertex_source s = copied(p, source[0]), t = copied(p, source[1]);
    return s.kind == SGX535_VERTEX_ATTRIBUTE && t.kind == SGX535_VERTEX_ATTRIBUTE && !s.negate &&
                   !s.absolute && !t.negate && !t.absolute && !(s.index & 3u) &&
                   t.index == s.index + 1u
               ? s.index / 4
               : -1;
}

int sgx535_vertex_nir_tc_input(const struct sgx535_vertex_nir_program *p, uint16_t location)
{
    const int o = output_of(p, location);
    if (o < 0 || !straight_line(p) || (p->output[o].written & 3u) != 3u)
        return -1;
    return pair_input(p, p->output[o].source);
}

int sgx535_vertex_nir_vec4_input(const struct sgx535_vertex_nir_program *p, uint16_t location)
{
    const int o = output_of(p, location);
    if (o < 0 || !straight_line(p) || p->output[o].written != 15u)
        return -1;
    const int input = pair_input(p, p->output[o].source);
    for (unsigned k = 2; k < 4u; k++) {
        const struct sgx535_vertex_source s = copied(p, p->output[o].source[k]);
        if (s.kind != SGX535_VERTEX_ATTRIBUTE || s.negate || s.absolute ||
            s.index != (uint32_t)input * 4u + k)
            return -1;
    }
    return input;
}

int sgx535_vertex_nir_position_input(const struct sgx535_vertex_nir_program *p, uint32_t zw[2])
{
    if (!p->has_position || !straight_line(p))
        return -1;
    for (unsigned k = 0; k < 2u; k++) {
        const struct sgx535_vertex_source s = copied(p, p->position[2u + k]);
        if (s.kind != SGX535_VERTEX_CONSTANT || s.negate || s.absolute ||
            s.index >= p->constant_count || p->constant[s.index].kind != SGX535_VERTEX_LITERAL)
            return -1;
        zw[k] = p->constant[s.index].value;
    }
    return pair_input(p, p->position);
}

/* POSITION's component K: the input BASE's component K (*FROM_INPUT), or an F32 literal's bits in
 * *LITERAL. False for anything else. */
static bool position_part(const struct sgx535_vertex_nir_program *p, unsigned k, int base,
                          bool *from_input, uint32_t *literal)
{
    const struct sgx535_vertex_source s = copied(p, p->position[k]);
    if (s.negate || s.absolute)
        return false;
    *from_input = s.kind == SGX535_VERTEX_ATTRIBUTE;
    if (*from_input)
        return s.index == (unsigned)base * 4u + k;
    if (s.kind != SGX535_VERTEX_CONSTANT || s.index >= p->constant_count ||
        p->constant[s.index].kind != SGX535_VERTEX_LITERAL)
        return false;
    *literal = p->constant[s.index].value;
    return true;
}

enum affinity { AFFINE_CONSTANT, AFFINE_INPUTS, AFFINE_NOT };
static enum affinity source_affinity(const struct sgx535_vertex_nir_program *p,
                                     const uint8_t value[SGX535_VERTEX_MAX_INSTRUCTIONS],
                                     struct sgx535_vertex_source s)
{
    const enum affinity a = s.kind == SGX535_VERTEX_CONSTANT    ? AFFINE_CONSTANT
                            : s.kind == SGX535_VERTEX_ATTRIBUTE ? AFFINE_INPUTS
                            : s.kind == SGX535_VERTEX_VALUE && s.index < p->count
                                ? (enum affinity)value[s.index]
                                : AFFINE_NOT;
    return s.absolute && a != AFFINE_CONSTANT ? AFFINE_NOT : a;
}

/* Whether every output is affine in the inputs, so that a corner between the vertices takes, from
 * interpolated inputs, the values the rasteriser interpolates there. A clamped colour is so only as
 * a copy of an input: Mesa's glDrawPixels, glBitmap and glCopyPixels program copies the raster
 * colour, which is the same at every vertex. */
static bool outputs_affine(const struct sgx535_vertex_nir_program *p)
{
    uint8_t value[SGX535_VERTEX_MAX_INSTRUCTIONS];
    for (uint32_t i = 0; i < p->count; i++) {
        const struct sgx535_vertex_instruction *in = &p->instruction[i];
        enum affinity a = AFFINE_NOT;
        if (in->opcode == SGX535_VERTEX_MOV)
            a = source_affinity(p, value, in->source[0]);
        else if (in->opcode == SGX535_VERTEX_MAD) {
            const enum affinity x = source_affinity(p, value, in->source[0]),
                                y = source_affinity(p, value, in->source[1]);
            const enum affinity product =
                x == AFFINE_NOT || y == AFFINE_NOT || (x == AFFINE_INPUTS && y == AFFINE_INPUTS)
                    ? AFFINE_NOT
                : x > y ? x
                        : y;
            const enum affinity added = source_affinity(p, value, in->source[2]);
            a = product > added ? product : added;
        }
        value[i] = (uint8_t)a;
    }
    for (uint32_t o = 0; o < p->output_count; o++)
        for (unsigned k = 0; k < 4u; k++) {
            if (!(p->output[o].written >> k & 1u))
                continue;
            const struct sgx535_vertex_source s = p->output[o].source[k], c = copied(p, s);
            const enum affinity a = source_affinity(p, value, s);
            const bool input_copy = c.kind == SGX535_VERTEX_ATTRIBUTE && !c.negate && !c.absolute;
            if (a == AFFINE_NOT || (a == AFFINE_INPUTS && p->output[o].clamp && !input_copy))
                return false;
        }
    return true;
}

uint32_t sgx535_vertex_nir_clamped_inputs(const struct sgx535_vertex_nir_program *p)
{
    uint32_t inputs = 0;
    for (uint32_t o = 0; o < p->output_count; o++)
        for (unsigned k = 0; k < 4u && p->output[o].clamp; k++) {
            const struct sgx535_vertex_source c = copied(p, p->output[o].source[k]);
            if (p->output[o].written >> k & 1u && c.kind == SGX535_VERTEX_ATTRIBUTE)
                inputs |= 1u << (c.index / 4u);
        }
    return inputs;
}

int sgx535_vertex_nir_position_passed(const struct sgx535_vertex_nir_program *p, bool *w_input,
                                      uint32_t *w)
{
    bool z_input;
    uint32_t z;
    const int base = p->has_position && straight_line(p) ? pair_input(p, p->position) : -1;
    return base >= 0 && position_part(p, 2u, base, &z_input, &z) &&
                   position_part(p, 3u, base, w_input, w) && outputs_affine(p)
               ? base
               : -1;
}

/* Adds SOURCE to a row of POSITION's matrix; *BASE is the input so far, or -1. STEPS bounds the walk
 * of a sum that shares its parts. */
static bool matrix_add(const struct sgx535_vertex_nir_program *p,
                       struct sgx535_vertex_source source, struct sgx535_vertex_constant row[5],
                       uint32_t *seen, int *base, unsigned *steps)
{
    static const struct sgx535_vertex_constant one = {SGX535_VERTEX_LITERAL, 0x3f800000u};
    const struct sgx535_vertex_source s = copied(p, source);
    const struct sgx535_vertex_constant *factor = &one;
    struct sgx535_vertex_source input = s;
    if (s.negate || s.absolute || !(*steps)--)
        return false;
    if (s.kind == SGX535_VERTEX_VALUE) {
        const struct sgx535_vertex_instruction *in = &p->instruction[s.index];
        if (in->opcode != SGX535_VERTEX_MAD ||
            !matrix_add(p, in->source[2], row, seen, base, steps))
            return false;
        struct sgx535_vertex_source k = copied(p, in->source[0]);
        input = copied(p, in->source[1]);
        if (k.kind != SGX535_VERTEX_CONSTANT) {
            const struct sgx535_vertex_source t = k;
            k = input, input = t;
        }
        if (k.kind != SGX535_VERTEX_CONSTANT || k.negate || k.absolute ||
            k.index >= p->constant_count || input.negate || input.absolute)
            return false;
        factor = &p->constant[k.index];
        if (factor->kind == SGX535_VERTEX_LITERAL && factor->value == one.value &&
            input.kind != SGX535_VERTEX_ATTRIBUTE)
            return matrix_add(p, input, row, seen, base, steps);
    }
    uint32_t column = 4;
    if (input.kind == SGX535_VERTEX_ATTRIBUTE) {
        if (*base >= 0 && *base != (int)(input.index / 4u))
            return false;
        *base = (int)(input.index / 4u), column = input.index & 3u;
    } else if (input.kind == SGX535_VERTEX_CONSTANT && factor == &one &&
               input.index < p->constant_count) {
        factor = &p->constant[input.index];
        if (factor->kind == SGX535_VERTEX_LITERAL && !(factor->value << 1))
            return true;
    } else
        return false;
    if (*seen >> column & 1u ||
        (factor->kind != SGX535_VERTEX_WORD && factor->kind != SGX535_VERTEX_LITERAL))
        return false;
    *seen |= 1u << column;
    row[column] = *factor;
    return true;
}

int sgx535_vertex_nir_position_matrix(const struct sgx535_vertex_nir_program *p,
                                      struct sgx535_vertex_constant matrix[4][5])
{
    int base = -1;
    if (!p->has_position || !straight_line(p))
        return -1;
    for (unsigned r = 0; r < 4u; r++) {
        uint32_t seen = 0;
        unsigned steps = 32;
        for (unsigned c = 0; c < 5u; c++)
            matrix[r][c] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0};
        if (!matrix_add(p, p->position[r], matrix[r], &seen, &base, &steps))
            return -1;
    }
    return base;
}

bool sgx535_vertex_nir_bias(struct sgx535_vertex_nir_program *p,
                            const struct sgx535_vertex_nir_program *original, uint16_t location,
                            uint32_t slot, uint32_t components, bool scale)
{
    const bool twin = location & SGX535_VERTEX_TWIN;
    const uint16_t own = (uint16_t)(twin ? SGX535_VERTEX_TWIN | slot : location);
    const int from = output_of(original, (uint16_t)(location & ~SGX535_VERTEX_TWIN));
    int o = output_of(p, own);
    const uint32_t lanes = (components & 15u) | (scale ? 3u : 0u);
    const uint32_t n = (uint32_t)__builtin_popcount(lanes),
                   k = (uint32_t)__builtin_popcount(components & 15u) + (scale ? 2u : 0u);
    if ((o < 0 && (from < 0 || !twin || p->output_count >= SGX535_VERTEX_NIR_OUTPUTS)) ||
        !straight_line(p) || p->count + n > SGX535_VERTEX_MAX_INSTRUCTIONS ||
        p->constant_count + k > SGX535_VERTEX_CONSTANTS)
        return false;
    if (o < 0) {
        o = (int)p->output_count++;
        p->output[o] = original->output[from];
        p->output[o].location = own;
    }
    for (unsigned c = 0; c < 4u; c++) {
        if (!(lanes >> c & 1u))
            continue;
        struct sgx535_vertex_source times = {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)p->one},
                                    plus = {SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)p->zero};
        if (scale && c < 2u) {
            times.index = (uint16_t)p->constant_count;
            p->constant[p->constant_count++] =
                (struct sgx535_vertex_constant){SGX535_VERTEX_TC_SCALE, slot << 2 | c};
        }
        if (components >> c & 1u) {
            plus.index = (uint16_t)p->constant_count;
            p->constant[p->constant_count++] =
                (struct sgx535_vertex_constant){SGX535_VERTEX_TC_BIAS, slot << 2 | c};
        }
        const uint16_t i = (uint16_t)p->count++;
        p->instruction[i] =
            (struct sgx535_vertex_instruction){.opcode = SGX535_VERTEX_MAD,
                                               .output = -1,
                                               .source = {p->output[o].source[c], times, plus}};
        p->output[o].source[c] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, i};
    }
    return true;
}

bool sgx535_vertex_nir_narrow(struct sgx535_vertex_nir_program *p, bool attribute)
{
    if (!p->has_position || p->count + 4u > SGX535_VERTEX_MAX_INSTRUCTIONS ||
        (attribute ? p->input_count >= SGX535_VERTEX_INPUTS
                   : p->constant_count + 4u > SGX535_VERTEX_CONSTANTS))
        return false;
    struct sgx535_vertex_source factor = {.kind = attribute ? SGX535_VERTEX_ATTRIBUTE
                                                            : SGX535_VERTEX_CONSTANT};
    const uint32_t first = attribute ? 4u * p->input_count : p->constant_count;
    for (uint32_t k = 0; k < 4u && !attribute; k++)
        p->constant[p->constant_count++] = (struct sgx535_vertex_constant){SGX535_VERTEX_NARROW, k};
    if (attribute) {
        p->other_inputs |= 1u << p->input_count;
        p->input_components[p->input_count++] = 15u;
    }
    for (unsigned c = 0; c < 2u; c++) {
        struct sgx535_vertex_source sum = {.kind = SGX535_VERTEX_CONSTANT,
                                           .index = (uint16_t)p->zero};
        for (unsigned k = 2; k-- > 0;) { /* w's product, then x's or y's */
            factor.index = (uint16_t)(first + 2u * c + k);
            p->instruction[p->count] = (struct sgx535_vertex_instruction){
                .opcode = SGX535_VERTEX_MAD,
                .output = -1,
                .source = {p->position[k ? 3u : c], factor, sum}};
            sum = (struct sgx535_vertex_source){.kind = SGX535_VERTEX_VALUE,
                                                .index = (uint16_t)p->count++};
        }
        p->position[c] = sum;
    }
    return true;
}

bool sgx535_vertex_nir_pass(struct sgx535_vertex_nir_program *p, uint16_t location)
{
    if (p->input_count >= SGX535_VERTEX_INPUTS || p->output_count >= SGX535_VERTEX_NIR_OUTPUTS)
        return false;
    struct sgx535_vertex_nir_output *o = &p->output[p->output_count++];
    *o = (struct sgx535_vertex_nir_output){.location = location, .written = 7u};
    for (unsigned c = 0; c < 3u; c++)
        o->source[c] = (struct sgx535_vertex_source){.kind = SGX535_VERTEX_ATTRIBUTE,
                                                     .index = (uint16_t)(4u * p->input_count + c)};
    p->other_inputs |= 1u << p->input_count;
    p->input_components[p->input_count++] = 7u;
    return true;
}

uint8_t sgx535_vertex_nir_tex_w_one_mask(const struct sgx535_vertex_nir_program *p,
                                         const uint8_t components[SGX535_VERTEX_INPUTS],
                                         uint16_t tex0_location)
{
    if (!p || !components)
        return 0;
    uint8_t mask = 0xffu;
    for (uint32_t i = 0; i < p->output_count && i < SGX535_VERTEX_NIR_OUTPUTS; i++) {
        const struct sgx535_vertex_nir_output *o = &p->output[i];
        if (o->location < tex0_location || o->location >= tex0_location + 8u)
            continue;
        const unsigned k = o->location - tex0_location;
        if ((o->written & 8u) && !source_is_one(p, components, o->source[3]))
            mask &= (uint8_t)~(1u << k);
    }
    return mask;
}
