// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* SGX vertex programs (docs/internals/compiler/vertex.md): words only, no device address, upload
 * or execution.
 *
 * - A program is scalar F32 SSA: each instruction defines one value or writes one output register.
 *   Literals are constants, which the caller places in SA.
 * - Encodings: docs/re/findings/vertex-fetch-and-output.md. */
#ifndef SGX_VERTEX_H
#define SGX_VERTEX_H
#include <stddef.h>
#include <stdint.h>
#include "sgx_use_encode.h"
#include <stdbool.h>

/* The USE instructions of a program, its emit included: the program counter has 12 bits, so a
 * program lies inside one 32 KiB page (sgx_use_code_bank.h). A relative branch reaches
 * -2048..2047 instructions, so a longer one is refused. */
#define SGX_VERTEX_MAX_CODE 4096u
/* The IR a program may hold: an instruction is at least one of the link's, unless the link drops or
 * fuses it. */
#define SGX_VERTEX_MAX_INSTRUCTIONS (SGX_VERTEX_MAX_CODE - 1u)
/* What a program has before its last attempts, which take the whole page: up to here the others are
 * tried first (sgx_vertex_nir.h). Inside so much code every branch reaches. */
#define SGX_VERTEX_USUAL_INSTRUCTIONS 1023u
#define SGX_VERTEX_USUAL_CODE 2048u
#define SGX_VERTEX_TEMPS 64u
/* What a link takes before its last three steps. A task has room for four instances of so many, for
 * three of SGX_VERTEX_TEMPS (docs/hardware/shaders.md#vertex-task-instances). */
#define SGX_VERTEX_USUAL_TEMPS 48u
#define SGX_VERTEX_ATTRIBUTES 128u /* PA registers */
#define SGX_VERTEX_CONSTANTS 128u  /* SA registers; sa0 is reserved */
/* The dwords of a vertex, all that a GL draw can ask for: POSITION, ten coordinate sets of four, a
 * point size and six clip distances. The output partition has 64. */
#define SGX_VERTEX_OUTPUTS 51u
/* bytes; the pipe prologue's limit */
#define SGX_VERTEX_LOCAL_MAX_STRIDE SGX_USE_LOCAL_MAX_STRIDE
/* mutable values share the TEMP domain and leave the last three steps' temporaries to the others */
#define SGX_VERTEX_REGISTERS SGX_VERTEX_USUAL_TEMPS

enum sgx_vertex_status {
    SGX_VERTEX_OK = 0,
    SGX_VERTEX_INVALID = -1,
    SGX_VERTEX_UNSUPPORTED = -2,
    SGX_VERTEX_RANGE = -3
};
enum sgx_vertex_source_kind {
    SGX_VERTEX_VALUE,     /* an earlier instruction's value */
    SGX_VERTEX_ATTRIBUTE, /* PA register */
    SGX_VERTEX_CONSTANT,  /* SA register */
    SGX_VERTEX_REGISTER   /* a register's value where it is read */
};
struct sgx_vertex_source {
    uint8_t kind, negate, absolute;
    uint16_t index;
};
enum sgx_vertex_opcode {
    SGX_VERTEX_MOV, /* source 0 */
    SGX_VERTEX_MAD, /* source 0 × source 1 + source 2 */
    SGX_VERTEX_MIN,
    SGX_VERTEX_MAX,
    SGX_VERTEX_RCP,
    SGX_VERTEX_RSQ,
    SGX_VERTEX_LOG,       /* log2 */
    SGX_VERTEX_EXP,       /* exp2 */
    SGX_VERTEX_FRC,       /* source 0 - floor(source 1) */
    SGX_VERTEX_TEST,      /* p0: source 0 - source 1 meets CONDITION (sgx_vertex_test) */
    SGX_VERTEX_BR,        /* continues at TARGET when CONDITION (sgx_vertex_branch) holds */
    SGX_VERTEX_LOAD4,     /* F32 dword index, SA mask; load four dwords from the CB0 at sa0 */
    SGX_VERTEX_LOAD_LANE, /* CONDITION selects one lane of the LOAD4 value */
    SGX_VERTEX_UNPACK     /* + 4 kind + lane: source 0 (a PA register, a texel or a LOAD_LANE's
                          * dword) from byte LANE */
};
/* TEST's conditions on the difference. */
enum sgx_vertex_test {
    SGX_VERTEX_GT,
    SGX_VERTEX_GE,
    SGX_VERTEX_EQ,
    SGX_VERTEX_LT,
    SGX_VERTEX_LE,
    SGX_VERTEX_NE
};
enum sgx_vertex_branch { SGX_VERTEX_ALWAYS, SGX_VERTEX_IF_P0, SGX_VERTEX_UNLESS_P0 };
/* SELECT's CONDITION: 0 tests source 0 != 0; 1 + a test tests source 0 against 0.0 by it. */
#define SGX_VERTEX_SELECT_IF(test) ((uint8_t)(1u + (test)))
/* A halfword starts at byte 0 or 2. S16_16 and the 32-bit kinds read a full dword at lane 0 and
 * expand to two unpacks and arithmetic. */
enum sgx_vertex_unpack {
    SGX_VERTEX_U8_UNORM,
    SGX_VERTEX_S8,
    SGX_VERTEX_U16_UNORM,
    SGX_VERTEX_S16,
    SGX_VERTEX_U8,
    SGX_VERTEX_U16,
    SGX_VERTEX_S16_16,
    SGX_VERTEX_U32,
    SGX_VERTEX_S32,
    SGX_VERTEX_U32_UNORM,
    SGX_VERTEX_S32_SNORM
};
#define SGX_VERTEX_UNPACK_OP(kind, lane) ((uint8_t)(SGX_VERTEX_UNPACK + 4u * (kind) + (lane)))
/* SELECT: source 0 != 0 ? source 1 : source 2; its value never shares a temporary with its sources.
 * INDEX: the F32 value of the integer in TARGET, for a LOAD4 at a known dword without an SA
 * register.
 *
 * Local memory (docs/internals/compiler/vertex.md#vertex-ir-local-memory). LOCAL_AREA names the SA
 * register with the area's address and, in TARGET, the stride in bytes: a multiple of four, at most
 * SGX_VERTEX_LOCAL_MAX_STRIDE, one per program. LOCAL_INDEX defines the dword index of the F32
 * in source 0 under the SA mask in source 1, which only the accesses read, as source 0. LOCAL_LOAD
 * defines the dword at that index plus the byte offset of the SA word in source 1 (stride << 16 |
 * offset); LOCAL_STORE writes source 2 (no modifiers) there. The encoder fences, and accesses keep
 * .skipinv whatever UNIFORM says. */
enum {
    SGX_VERTEX_SELECT = SGX_VERTEX_UNPACK_OP(SGX_VERTEX_S32_SNORM, 3u) + 1,
    SGX_VERTEX_INDEX,
    SGX_VERTEX_LOCAL_AREA,
    SGX_VERTEX_LOCAL_INDEX,
    SGX_VERTEX_LOCAL_LOAD,
    SGX_VERTEX_LOCAL_STORE,
    /* The clip distance in source 0 as output register OUTPUT (the plane's dword, after the
     * position and the coordinates) and the flag of MTE plane TARGET (0-7, the draw's enabled
     * planes packed in order). Defines nothing. */
    SGX_VERTEX_CLIP,
    /* A texture read at an explicit LOD: sources 0 and 1 the coordinates, source 2 the LOD as F32,
     * TARGET the first of three consecutive SA registers (not sa0) with the sampler's state words.
     * It defines the texel's dword, which only an UNPACK or a MOV reads. The encoder waits for it
     * and keeps .skipinv whatever UNIFORM says. CONDITION 1, set by the link, reads the LOD as -1.0
     * unless it is above 0.5. */
    SGX_VERTEX_SAMPLE,
    /* The same with three coordinates, a cube's direction or a volume's, and the LOD as source
     * 3. */
    SGX_VERTEX_SAMPLE_CUBE,
    /* The F16 half CONDITION (0 low, 1 high) of the dword in source 0 as an F32. SAMPLE_CUBE + 1 is
     * CHANNEL (sgx_vertex_nir.h). */
    SGX_VERTEX_UNPACK_F16 = SGX_VERTEX_SAMPLE_CUBE + 2
};
struct sgx_vertex_instruction {
    uint8_t opcode;
    int8_t output; /* -1: defines a value (none for REG, TEST, BR); else the output it writes */
    struct sgx_vertex_source source[4]; /* four for SAMPLE_CUBE, else three at most */
    uint8_t reg;                        /* 0, or 1 + the register it writes */
    uint8_t condition; /* TEST, BR, LOAD_LANE, SAMPLE, SAMPLE_CUBE, SELECT, UNPACK_F16 */
    /* Every instance computes the same. The instruction then runs without .skipinv; on a
     * conditional BR it means that the whole task takes one side. */
    uint8_t uniform;
    uint16_t target; /* BR: where it continues (the count: the end); also see the opcodes */
};
struct sgx_vertex_code {
    uint32_t instruction_count, temps;
    uint8_t core;      /* enum sgx_use_core, whose words these are */
    bool per_instance; /* a conditional branch may differ by vertex: the task's word says so */
    /* those inside loops: the loop cap's cost per round (sgx_loop_budget.h) */
    uint32_t loop_instructions;
    /* what they take, in ordinary instructions (a memory access or a fence takes three): all of
     * them once, and those inside loops */
    uint32_t weight, loop_weight;
    uint32_t words[2u * SGX_VERTEX_MAX_CODE]; /* INSTRUCTION_COUNT pairs are set */
};
/* What CODE takes to keep: its words end with the last instruction's. */
static inline size_t sgx_vertex_code_bytes(const struct sgx_vertex_code *code)
{
    return offsetof(struct sgx_vertex_code, words) + 8u * (size_t)code->instruction_count;
}
/* CHANNEL and SAMPLE_COMPARE (sgx_vertex_nir.h) included; the sources past these are zero. */
unsigned sgx_vertex_source_count(unsigned opcode);
/* Encodes COUNT instructions for CORE, then the emit. Every output register below OUTPUTS is written
 * exactly once, and values are used after their definition. A program with more than TEMP_LIMIT
 * temporaries or CODE_LIMIT instructions is RANGE; PRESSURE (or NULL) tells whether temporaries
 * were what it ran out of. Refusal leaves OUT unchanged. */
enum sgx_vertex_status sgx_vertex_encode_within(uint8_t core, const struct sgx_vertex_instruction *,
                                                uint32_t count, uint32_t outputs,
                                                uint32_t temp_limit, uint32_t code_limit,
                                                bool *pressure, struct sgx_vertex_code *out);
/* For SGX535 with the usual ones. */
static inline enum sgx_vertex_status sgx535_vertex_encode(const struct sgx_vertex_instruction *in,
                                                          uint32_t count, uint32_t outputs,
                                                          struct sgx_vertex_code *out)
{
    return sgx_vertex_encode_within(SGX_USE_SGX535, in, count, outputs, SGX_VERTEX_USUAL_TEMPS,
                                    SGX_VERTEX_USUAL_CODE, NULL, out);
}

/* Consecutive PA words to consecutive outputs, unchanged, 16 an instruction
 * (sgx_vertex_use_project). */
enum sgx_vertex_status sgx_vertex_passthrough(uint8_t core, uint32_t outputs,
                                              struct sgx_vertex_code *out);

/* nop.end, the SECONDARY task's USE program */
#define SGX535_VERTEX_NOP_END_LOW UINT32_C(0x00000000)
#define SGX535_VERTEX_NOP_END_HIGH UINT32_C(0xf8040140)
#endif
