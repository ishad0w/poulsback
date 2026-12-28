// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* SGX535 vertex programs (docs/internals/compiler/vertex.md): words only, no device address, upload
 * or execution.
 *
 * - A program is scalar F32 SSA: each instruction defines one value or writes one output register.
 *   Literals are constants, which the caller places in SA.
 * - Encodings follow EMGD's vertex programs (docs/re/findings/vertex-fetch-and-output.md).
 * - The vertex PDS (EMGD's form): one DMA per element into PA, from a source address plus vertex
 *   index × stride, then the USE task. */
#ifndef SGX535_VERTEX_H
#define SGX535_VERTEX_H
#include <stddef.h>
#include <stdint.h>
#include "sgx535_use_encode.h"
#include <stdbool.h>

/* The USE instructions of a program, its emit included: the program counter has 12 bits, so a
 * program lies inside one 32 KiB page (sgx535_use_code_bank.h). A relative branch reaches
 * -2048..2047 instructions, so a longer one is refused. */
#define SGX535_VERTEX_MAX_CODE 4096u
/* The IR a program may hold: an instruction is at least one of the link's, unless the link drops or
 * fuses it. */
#define SGX535_VERTEX_MAX_INSTRUCTIONS (SGX535_VERTEX_MAX_CODE - 1u)
/* What a program has before its last attempts, which take the whole page: up to here the others are
 * tried first (sgx535_vertex_nir.h). Inside so much code every branch reaches. */
#define SGX535_VERTEX_USUAL_INSTRUCTIONS 1023u
#define SGX535_VERTEX_USUAL_CODE 2048u
#define SGX535_VERTEX_TEMPS 64u
/* What a link takes before its last three steps. A task has room for four instances of so many, for
 * three of SGX535_VERTEX_TEMPS (docs/hardware/shaders.md#vertex-task-instances). */
#define SGX535_VERTEX_USUAL_TEMPS 48u
#define SGX535_VERTEX_ATTRIBUTES 128u /* PA registers */
#define SGX535_VERTEX_CONSTANTS 128u  /* SA registers; sa0 is reserved */
/* The dwords of a vertex, all that a GL draw can ask for: POSITION, ten coordinate sets of four, a
 * point size and six clip distances. The output partition has 64. */
#define SGX535_VERTEX_OUTPUTS 51u
/* bytes; the pipe prologue's limit */
#define SGX535_VERTEX_LOCAL_MAX_STRIDE SGX535_USE_LOCAL_MAX_STRIDE
/* mutable values share the TEMP domain and leave the last three steps' temporaries to the others */
#define SGX535_VERTEX_REGISTERS SGX535_VERTEX_USUAL_TEMPS

enum sgx535_vertex_status {
    SGX535_VERTEX_OK = 0,
    SGX535_VERTEX_INVALID = -1,
    SGX535_VERTEX_UNSUPPORTED = -2,
    SGX535_VERTEX_RANGE = -3
};
enum sgx535_vertex_source_kind {
    SGX535_VERTEX_VALUE,     /* an earlier instruction's value */
    SGX535_VERTEX_ATTRIBUTE, /* PA register */
    SGX535_VERTEX_CONSTANT,  /* SA register */
    SGX535_VERTEX_REGISTER   /* a register's value where it is read */
};
struct sgx535_vertex_source {
    uint8_t kind, negate, absolute;
    uint16_t index;
};
enum sgx535_vertex_opcode {
    SGX535_VERTEX_MOV, /* source 0 */
    SGX535_VERTEX_MAD, /* source 0 × source 1 + source 2 */
    SGX535_VERTEX_MIN,
    SGX535_VERTEX_MAX,
    SGX535_VERTEX_RCP,
    SGX535_VERTEX_RSQ,
    SGX535_VERTEX_LOG,       /* log2 */
    SGX535_VERTEX_EXP,       /* exp2 */
    SGX535_VERTEX_FRC,       /* source 0 - floor(source 1) */
    SGX535_VERTEX_TEST,      /* p0: source 0 - source 1 meets CONDITION (sgx535_vertex_test) */
    SGX535_VERTEX_BR,        /* continues at TARGET when CONDITION (sgx535_vertex_branch) holds */
    SGX535_VERTEX_LOAD4,     /* F32 dword index, SA mask; load four dwords from the CB0 at sa0 */
    SGX535_VERTEX_LOAD_LANE, /* CONDITION selects one lane of the LOAD4 value */
    SGX535_VERTEX_UNPACK     /* + 4 kind + lane: source 0 (a PA register, a texel or a LOAD_LANE's
                          * dword) from byte LANE */
};
/* TEST's conditions on the difference. */
enum sgx535_vertex_test {
    SGX535_VERTEX_GT,
    SGX535_VERTEX_GE,
    SGX535_VERTEX_EQ,
    SGX535_VERTEX_LT,
    SGX535_VERTEX_LE,
    SGX535_VERTEX_NE
};
enum sgx535_vertex_branch { SGX535_VERTEX_ALWAYS, SGX535_VERTEX_IF_P0, SGX535_VERTEX_UNLESS_P0 };
/* SELECT's CONDITION: 0 tests source 0 != 0; 1 + a test tests source 0 against 0.0 by it. */
#define SGX535_VERTEX_SELECT_IF(test) ((uint8_t)(1u + (test)))
/* A halfword starts at byte 0 or 2. S16_16 and the 32-bit kinds read a full dword at lane 0 and
 * expand to two unpacks and arithmetic. */
enum sgx535_vertex_unpack {
    SGX535_VERTEX_U8_UNORM,
    SGX535_VERTEX_S8,
    SGX535_VERTEX_U16_UNORM,
    SGX535_VERTEX_S16,
    SGX535_VERTEX_U8,
    SGX535_VERTEX_U16,
    SGX535_VERTEX_S16_16,
    SGX535_VERTEX_U32,
    SGX535_VERTEX_S32,
    SGX535_VERTEX_U32_UNORM,
    SGX535_VERTEX_S32_SNORM
};
#define SGX535_VERTEX_UNPACK_OP(kind, lane) ((uint8_t)(SGX535_VERTEX_UNPACK + 4u * (kind) + (lane)))
/* SELECT: source 0 != 0 ? source 1 : source 2; its value never shares a temporary with its sources.
 * INDEX: the F32 value of the integer in TARGET, for a LOAD4 at a known dword without an SA
 * register.
 *
 * Local memory (docs/internals/compiler/vertex.md#vertex-ir-local-memory). LOCAL_AREA names the SA
 * register with the area's address and, in TARGET, the stride in bytes: a multiple of four, at most
 * SGX535_VERTEX_LOCAL_MAX_STRIDE, one per program. LOCAL_INDEX defines the dword index of the F32
 * in source 0 under the SA mask in source 1, which only the accesses read, as source 0. LOCAL_LOAD
 * defines the dword at that index plus the byte offset of the SA word in source 1 (stride << 16 |
 * offset); LOCAL_STORE writes source 2 (no modifiers) there. The encoder fences, and accesses keep
 * .skipinv whatever UNIFORM says. */
enum {
    SGX535_VERTEX_SELECT = SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S32_SNORM, 3u) + 1,
    SGX535_VERTEX_INDEX,
    SGX535_VERTEX_LOCAL_AREA,
    SGX535_VERTEX_LOCAL_INDEX,
    SGX535_VERTEX_LOCAL_LOAD,
    SGX535_VERTEX_LOCAL_STORE,
    /* The clip distance in source 0 as output register OUTPUT (>= 1: the plane's dword, after every
     * other output) and the flag of MTE plane TARGET (0-7, the draw's enabled planes packed in
     * order). Defines nothing. */
    SGX535_VERTEX_CLIP,
    /* A texture read at an explicit LOD: sources 0 and 1 the coordinates, source 2 the LOD as F32,
     * TARGET the first of three consecutive SA registers (not sa0) with the sampler's state words.
     * It defines the texel's dword, which only an UNPACK or a MOV reads. The encoder waits for it
     * and keeps .skipinv whatever UNIFORM says. CONDITION 1, set by the link, reads the LOD as -1.0
     * unless it is above 0.5. */
    SGX535_VERTEX_SAMPLE,
    /* The same with three coordinates, a cube's direction or a volume's, and the LOD as source
     * 3. */
    SGX535_VERTEX_SAMPLE_CUBE,
    /* The F16 half CONDITION (0 low, 1 high) of the dword in source 0 as an F32. SAMPLE_CUBE + 1 is
     * CHANNEL (sgx535_vertex_nir.h). */
    SGX535_VERTEX_UNPACK_F16 = SGX535_VERTEX_SAMPLE_CUBE + 2
};
struct sgx535_vertex_instruction {
    uint8_t opcode;
    int8_t output; /* -1: defines a value (none for REG, TEST, BR); else the output it writes */
    struct sgx535_vertex_source source[4]; /* four for SAMPLE_CUBE, else three at most */
    uint8_t reg;                           /* 0, or 1 + the register it writes */
    uint8_t condition; /* TEST, BR, LOAD_LANE, SAMPLE, SAMPLE_CUBE, SELECT, UNPACK_F16 */
    /* Every instance computes the same. The instruction then runs without .skipinv; on a
     * conditional BR it means that the whole task takes one side. */
    uint8_t uniform;
    uint16_t target; /* BR: where it continues (the count: the end); also see the opcodes */
};
struct sgx535_vertex_code {
    uint32_t instruction_count, temps;
    bool per_instance; /* a conditional branch may differ by vertex */
    /* those inside loops: the loop cap's cost per round (sgx535_loop_budget.h) */
    uint32_t loop_instructions;
    /* what they take, in ordinary instructions (a memory access or a fence takes three): all of
     * them once, and those inside loops */
    uint32_t weight, loop_weight;
    uint32_t words[2u * SGX535_VERTEX_MAX_CODE]; /* INSTRUCTION_COUNT pairs are set */
};
/* What CODE takes to keep: its words end with the last instruction's. */
static inline size_t sgx535_vertex_code_bytes(const struct sgx535_vertex_code *code)
{
    return offsetof(struct sgx535_vertex_code, words) + 8u * (size_t)code->instruction_count;
}
/* CHANNEL and SAMPLE_COMPARE (sgx535_vertex_nir.h) included; the sources past these are zero. */
unsigned sgx535_vertex_source_count(unsigned opcode);
/* Encodes COUNT instructions, then the emit. Every output register below OUTPUTS is written exactly
 * once, and values are used after their definition. A program with more than TEMP_LIMIT temporaries
 * or CODE_LIMIT instructions is RANGE; PRESSURE (or NULL) tells whether temporaries were what it
 * ran out of. Refusal leaves OUT unchanged. */
enum sgx535_vertex_status sgx535_vertex_encode_within(const struct sgx535_vertex_instruction *,
                                                      uint32_t count, uint32_t outputs,
                                                      uint32_t temp_limit, uint32_t code_limit,
                                                      bool *pressure,
                                                      struct sgx535_vertex_code *out);
/* With the usual ones. */
static inline enum sgx535_vertex_status
sgx535_vertex_encode(const struct sgx535_vertex_instruction *in, uint32_t count, uint32_t outputs,
                     struct sgx535_vertex_code *out)
{
    return sgx535_vertex_encode_within(in, count, outputs, SGX535_VERTEX_USUAL_TEMPS,
                                       SGX535_VERTEX_USUAL_CODE, NULL, out);
}

/* Consecutive PA words to consecutive outputs, unchanged, 16 an instruction
 * (sgx535_vertex_use_project). */
enum sgx535_vertex_status sgx535_vertex_passthrough(uint32_t outputs,
                                                    struct sgx535_vertex_code *out);

/* The USE task words of a vertex program whose DOUTU0 address fields are LINK
 * (sgx535_pds_use_link.c). The task waits for the PDS DMA (bit 21). */
void sgx535_vertex_task(uint32_t link, uint32_t temps, bool per_instance, uint32_t task[3]);

#define SGX535_VERTEX_PDS_ELEMENTS 8u
#define SGX535_VERTEX_PDS_STRIDES 4u
#define SGX535_VERTEX_PDS_MAX_WORDS 64u
struct sgx535_vertex_pds_element {
    uint32_t primary; /* first PA register, a multiple of four */
    uint32_t dwords;  /* 1..16, reserving whole vec4 PA slots */
    uint32_t stride;  /* bytes; 0: every vertex reads the same dwords */
};
struct sgx535_vertex_pds_layout {
    uint32_t element_count;
    struct sgx535_vertex_pds_element element[SGX535_VERTEX_PDS_ELEMENTS];
    uint32_t task[3];
};
struct sgx535_vertex_pds {
    uint32_t data_words, word_count; /* data first, then code */
    uint32_t words[SGX535_VERTEX_PDS_MAX_WORDS];
    uint32_t source_word[SGX535_VERTEX_PDS_ELEMENTS]; /* where each element's source address goes */
};
enum sgx535_vertex_status sgx535_vertex_pds_build(const struct sgx535_vertex_pds_layout *,
                                                  struct sgx535_vertex_pds *out);

/* DWORDS (1..SGX535_VERTEX_CONSTANTS) from a constant block into sa0 and up, then the USE task
 * TASK. */
#define SGX535_VERTEX_SECONDARY_MAX_WORDS 24u
struct sgx535_vertex_secondary {
    uint32_t data_words, word_count;
    uint32_t words[SGX535_VERTEX_SECONDARY_MAX_WORDS];
    uint32_t transfer_count, source_word[2], source_offset[2];
};
enum sgx535_vertex_status sgx535_vertex_secondary_build(uint32_t dwords, const uint32_t task[3],
                                                        struct sgx535_vertex_secondary *out);

/* nop.end, the SECONDARY task's USE program */
#define SGX535_VERTEX_NOP_END_LOW UINT32_C(0x00000000)
#define SGX535_VERTEX_NOP_END_HIGH UINT32_C(0xf8040140)
#endif
