// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_WINDOW_PROGRAMS_H
#define SGX535_WINDOW_PROGRAMS_H
#include "sgx535_fragment.h"
#include <stdbool.h>
#include <stdint.h>

/* The fragment programs the raster builds for its window meshes. The colour programs clamp four
 * channels (the varying packet's does not) and pack them as the bytes 2, 1, 0, 3 of output 0; the
 * solid one packs its uniforms, which its callers keep in [0, 1], without a clamp. */
enum sgx535_window_program {
    SGX535_WINDOW_PROGRAM_SOLID, /* four uniform words in [0, 1], uniform i in SA i+1 (SA0 is reserved) */
    SGX535_WINDOW_PROGRAM_COLOUR_PRIMARY, /* colour in PA2, PA1, PA0, PA3 */
    SGX535_WINDOW_PROGRAM_COLOUR_F32,     /* colour in PA0..PA3 */
    SGX535_WINDOW_PROGRAM_VARYING         /* the varying packet's: PA2, PA1, PA0, PA3, no clamp */
};
#define SGX535_WINDOW_PROGRAM_WORDS 36u
#define SGX535_WINDOW_SOLID_UNIFORMS 4u

/* What the mesh keeps of a program; uniform_words_used is the bitmap of the secondary words it
 * reads. */
struct sgx535_window_code {
    struct {
        uint32_t words[SGX535_WINDOW_PROGRAM_WORDS];
        uint32_t word_count, temp_register_count;
    } encoding;
    uint32_t primary_register_count, secondary_register_count, uniform_words_used[4];
};

/* The words of PROGRAM; returns their count, or 0 when the encoder refuses an instruction (a caller
 * must not go on with a shortened program). */
uint32_t sgx535_window_program_words(enum sgx535_window_program program,
                                     uint32_t words[SGX535_WINDOW_PROGRAM_WORDS]);
/* A clamped or solid PROGRAM into OUT; false, with a zero word_count, when the encoder refuses an
 * instruction. */
bool sgx535_window_program_build(enum sgx535_window_program program,
                                 struct sgx535_window_code *out);
#endif
