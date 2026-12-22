// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SGX535_FRAGMENT_H
#define POULSBACK_SGX535_FRAGMENT_H
#include "sgx535_linear.h"
#include <stdint.h>

#define SGX535_FRAGMENT_INPUT_SLOTS 10u
#define SGX535_FRAGMENT_UNIFORM_WORDS 128u

/* Nothing builds or reads the records below; the window programs are fixed
 * (sgx535_window_programs.h). */
enum sgx535_fragment_opcode {
    SGX535_FRAGMENT_CONSTANT,
    SGX535_FRAGMENT_INPUT,
    SGX535_FRAGMENT_UNIFORM,
    SGX535_FRAGMENT_MOV,
    SGX535_FRAGMENT_MAD,
    SGX535_FRAGMENT_MIN,
    SGX535_FRAGMENT_MAX,
    SGX535_FRAGMENT_RCP,
    SGX535_FRAGMENT_OUTPUT,
    SGX535_FRAGMENT_RSQ,
    SGX535_FRAGMENT_RAW_XOR,
    SGX535_FRAGMENT_RAW_AND,
    SGX535_FRAGMENT_RAW_IEQ,
    SGX535_FRAGMENT_FRACT,
    SGX535_FRAGMENT_RAW_USHR_IMM,
    SGX535_FRAGMENT_SAMPLE2D_COMPONENT
};
struct sgx535_fragment_instruction {
    enum sgx535_fragment_opcode opcode;
    uint32_t immediate;
    uint32_t index;
    uint32_t component;
    uint32_t source[3];
};
#endif
