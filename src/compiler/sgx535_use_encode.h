// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The USSE instruction encoder: one record per instruction, two words out. It checks that the
 * fields can be represented, not that the instruction executes. */
#ifndef POULSBACK_SGX535_USE_ENCODE_H
#define POULSBACK_SGX535_USE_ENCODE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum sgx535_use_bank {
    SGX535_USE_R,   /* r0-r123 */
    SGX535_USE_O,   /* o0-o127 */
    SGX535_USE_PA,  /* primary attributes */
    SGX535_USE_SA,  /* secondary attributes */
    SGX535_USE_C,   /* c0-c63, special constants */
    SGX535_USE_G,   /* g0-g63, special registers */
    SGX535_USE_IMM, /* #0-127 */
    SGX535_USE_I,   /* i0-i3 */
};
#define SGX535_USE_NEG 1u
#define SGX535_USE_ABS 2u
#define SGX535_USE_C_ONE_OVER_65536 39u
#define SGX535_USE_C_ZERO 48u
#define SGX535_USE_C_ONE 52u
#define SGX535_USE_G_FACING 16u
#define SGX535_USE_G_PIPE 17u /* bit 0: the USE pipe */
#define SGX535_USE_TEMPS 124u

struct sgx535_use_operand {
    uint8_t bank, number, mod; /* SGX535_USE_NEG | SGX535_USE_ABS */
};

enum sgx535_use_opcode {
    SGX535_USE_FMAD, /* dst = src0 * src1 + src2 */
    SGX535_USE_FFRC, /* dst = src1 - floor(src2) */
    SGX535_USE_FMIN, /* src1, src2 */
    SGX535_USE_FMAX,
    SGX535_USE_FRCP, /* src1 */
    SGX535_USE_FRSQ,
    SGX535_USE_FLOG, /* base 2 */
    SGX535_USE_FEXP,
    SGX535_USE_FDSX, /* src1 = src2, a temporary or PA */
    SGX535_USE_FDSY,
    SGX535_USE_FDP,        /* sum over repeat of src1[i] * src2[i] */
    SGX535_USE_MOV,        /* src1 */
    SGX535_USE_MOVC,       /* F32 src0 meets test (LT, GE, EQ or NE) against 0 ? src1 : src2 */
    SGX535_USE_LIMM,       /* immediate, dst r or o */
    SGX535_USE_TEST,       /* alu(src1, src2) tested into p[pdst] */
    SGX535_USE_PCKU8F32,   /* bytes of mask from src1, src2 (F32 -> U8) */
    SGX535_USE_UNPCKF32U8, /* byte lane of src1 -> F32 */
    SGX535_USE_FMAD16,     /* F16x2, per half: dst = src0 * src1 + src2 (no swizzle on SGX535) */
    SGX535_USE_PCKU8F16,   /* bytes of mask from the F16 halves src1.lane1, src2.lane2 -> U8 */
    SGX535_USE_UNPCKF16U8, /* bytes src1.lane1, src2.lane2 -> the two F16 halves (mask 15) */
    SGX535_USE_SMP,        /* coordinates src0, state words src1, LOD src2 */
    SGX535_USE_WDF,
    SGX535_USE_BR, /* relative target, in instructions */
    SGX535_USE_BA, /* absolute target */
    SGX535_USE_NOP,
    SGX535_USE_SOP2, /* integer blend */
    SGX535_USE_SOPWM,
    SGX535_USE_ATST8,
    SGX535_USE_DEPTHF,
    SGX535_USE_PCOEFF,
    SGX535_USE_AND, /* bitwise, src1 op src2; OR and XOR too */
    SGX535_USE_OR,
    SGX535_USE_XOR,
    SGX535_USE_IDF, /* drc: the ST path */
};

enum sgx535_use_test {
    SGX535_USE_TEST_GT, /* sign clear and non-zero */
    SGX535_USE_TEST_GE, /* sign clear or zero */
    SGX535_USE_TEST_EQ,
    SGX535_USE_TEST_LT,
    SGX535_USE_TEST_LE,
    SGX535_USE_TEST_NE,
};
enum sgx535_use_test_alu {
    SGX535_USE_ALU_FADD,
    SGX535_USE_ALU_FSUB,
    SGX535_USE_ALU_FMUL,
    SGX535_USE_ALU_FMIN,
    SGX535_USE_ALU_FMAX,
    SGX535_USE_ALU_AND,
    SGX535_USE_ALU_OR,
    SGX535_USE_ALU_XOR,
};

/* Predicates. EPRED families (float, mov, test, pack, smp, branches, bitwise):
 * 0 none, 1-4 p0-p3, 5 !p0, 6 !p1. SPRED families (sop2, sopwm, atst8,
 * depthf, pcoeff): 0 none, 1 p0, 2 p1, 3 !p0. */
struct sgx535_use_instruction {
    uint8_t opcode;
    uint8_t pred;
    uint8_t skipinv, syncs, nosched, end;
    uint8_t repeat;    /* 1-16 iterations; 0 is 1 */
    uint8_t writemask; /* 1-15: the mask/count field as a write mask (EMGD's packs) */
    uint8_t mask;      /* PCK byte mask (bit n = byte n), SOPWM write mask, UNPCK lane */
    uint8_t scale;     /* PCK/UNPCK: [0,1] <-> 0-255 (0-65535 for U16) */
    uint8_t format;    /* UNPCK's source: 0 U8, 1 S8, 3 U16, 4 S16, 5 F16 */
    /* the byte an F16 half starts at, 0 or 2 (UNPCKF16U8: the byte read, 0-3) */
    uint8_t lane1, lane2;
    struct sgx535_use_operand dst, src[3];
    uint32_t immediate; /* LIMM data; BR/BA target */
    /* TEST; MOVC's test */
    uint8_t test, alu, pdst, writeback;
    /* SMP: cdim 0-2 (u, uv, uvs), lodm 0-3 (none, bias, replace, gradients) */
    uint8_t cdim, lodm, drc;
    /* SOP2 and SOPWM */
    uint8_t csel1, csel2, cmod1, cmod2, asel1, asel2, amod1, amod2, cop, aop, src1mod, asrc1mod,
        adstmod;
    /* ATST8, DEPTHF and PCOEFF */
    uint8_t twosided, optdwd, nofeedback, pdsten;
    /* AND, OR and XOR: src2 inverted */
    uint8_t invert;
    /* FDP: 0, or 1 + the MTE clip plane the result updates; the repeat is then at least 2, the
     * hardware's minimum */
    uint8_t clip_plane;
};

enum sgx535_use_status {
    SGX535_USE_OK = 0,
    SGX535_USE_ERR_ARGUMENT = -1,
    SGX535_USE_ERR_RANGE = -2,
    SGX535_USE_ERR_UNSUPPORTED = -3,
};
enum sgx535_use_status sgx535_use_encode(const struct sgx535_use_instruction *, uint32_t[2]);
/* Five instructions at WORDS that read four dwords into temporaries from DST: the F32 index
 * (register INDEX of source bank INDEX_BANK) becomes a dword index in temporary ADDR, masked by SA
 * word MASK, and is added to sa0. LDAD starts one dword past the address, so sa0 points one dword
 * before the data. All but the wait carry .skipinv if SKIPINV: an instruction whose result reaches a
 * gradient has to run in the quad's invalid instances too
 * (docs/internals/compiler/fragment.md#invalid-instances). */
enum sgx535_use_status sgx535_use_fetch4(uint32_t *words, uint32_t dst, uint32_t addr,
                                         uint32_t index_bank, uint32_t index, uint32_t mask,
                                         bool skipinv);

/* The end of the branchless COUNT instructions at WORDS, past the last sample or gradient, with
 * .skipinv: nothing there needs a quad's invalid instances. Flow controls and limm keep their
 * words. */
void sgx535_use_skip_tail(uint32_t *words, uint32_t count);

/* fetch4's first two instructions: the index as an unsigned integer in the low half of temporary
 * ADDR, masked by SA word MASK. */
enum sgx535_use_status sgx535_use_index(uint32_t *words, uint32_t addr, uint32_t index_bank,
                                        uint32_t index, uint32_t mask, bool skipinv);

/* One dword of the instance's local area: the address is the base plus (the offset register's high
 * half) x the instance number plus its low half. The offset must be a register, and the access is
 * never predicated. */
struct sgx535_use_local {
    uint8_t store;
    uint8_t reg;                    /* a load's destination, a store's data: a temporary */
    uint8_t offset;                 /* a temporary, written here */
    uint8_t index;                  /* the temporary sgx535_use_index wrote */
    uint8_t constant;               /* SA word: stride << 16 | the dword's byte offset */
    struct sgx535_use_operand base; /* a temporary or SA word */
};
/* Two instructions at WORDS, with .skipinv if SKIPINV, which index and base have to match: an
 * access without it takes both in the quad's invalid instances too. A load's wdf, and the idf and
 * wdf between a store and a later load, are the caller's. */
enum sgx535_use_status sgx535_use_local(uint32_t *words, const struct sgx535_use_local *,
                                        bool skipinv);

/* One instruction at WORDS, `stad.skipinv.bpcache [saBASE, #0], rDATA`: the dword in temporary DATA
 * to the address in SA word BASE, the same for every instance. Hypothesis: that such stores land
 * without a fault (HW-SHADER-H003). Its idf and wdf are the caller's. */
enum sgx535_use_status sgx535_use_store_word(uint32_t *words, uint32_t base, uint32_t data);

/* The instances of one USE pipe, numbered from zero on each; g17 bit 0 is the pipe. The second
 * pipe's areas start this many strides after the first's. Inferred, not observed, for both task
 * kinds. */
#define SGX535_USE_LOCAL_PIPE_INSTANCES 64u
/* 1020: the pipe base's multiply takes the stride times a pipe's instances in 16 bits. */
#define SGX535_USE_LOCAL_MAX_STRIDE ((65535u / SGX535_USE_LOCAL_PIPE_INSTANCES) & ~3u)
/* Only the limit; a stride must also be a nonzero multiple of four. */
static inline bool sgx535_use_local_stride_in_range(uint32_t stride)
{
    return stride <= SGX535_USE_LOCAL_MAX_STRIDE;
}
/* The bytes of both pipes' instances at STRIDE, 0 for a bad stride. The last instance's farthest
 * access is a vec4 from the last dword the programs' mask allows, the stride's power of two in
 * dwords less one. 16 bytes of slack are assumed to be enough for a fetch that reads one dword
 * past its address. */
static inline uint32_t sgx535_use_local_area_bytes(uint32_t stride)
{
    uint32_t dwords = 1;
    if (!stride || (stride & 3u) || !sgx535_use_local_stride_in_range(stride))
        return 0;
    while (dwords < stride / 4u)
        dwords <<= 1;
    return (2u * SGX535_USE_LOCAL_PIPE_INSTANCES - 1u) * stride + 4u * (dwords + 3u) + 16u;
}
/* Three instructions at WORDS, with .skipinv if SKIPINV: temporary DST = SA word BASE + SCALE (at
 * most 65535) x the USE pipe number. */
enum sgx535_use_status sgx535_use_pipe_base(uint32_t *words, uint32_t dst, uint32_t scale_temp,
                                            uint32_t pipe_temp, uint32_t base, uint32_t scale,
                                            bool skipinv);
/* IN encoded after the *COUNT instructions of WORDS; SGX535_USE_ERR_RANGE when CAPACITY is
 * reached. */
enum sgx535_use_status sgx535_use_append(uint32_t *words, uint32_t *count, uint32_t capacity,
                                         const struct sgx535_use_instruction *in);
#endif
