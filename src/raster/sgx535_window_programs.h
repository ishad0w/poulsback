// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_WINDOW_PROGRAMS_H
#define SGX535_WINDOW_PROGRAMS_H
#include <stdint.h>

/* The fragment programs of a scene's draws. The colour program clamps four channels and packs them
 * as the bytes 2, 1, 0, 3 of output 0; the solid one packs its uniforms, which its callers keep in
 * [0, 1], without a clamp. */
enum sgx535_window_program {
    SGX535_WINDOW_PROGRAM_SOLID, /* four uniform words in [0, 1], word i in SA i+1 */
    SGX535_WINDOW_PROGRAM_COLOUR /* the colour in PA0..PA3 */
};
#define SGX535_WINDOW_PROGRAM_WORDS 36u
#define SGX535_WINDOW_SOLID_UNIFORMS 4u

/* The words of PROGRAM; returns their count, or 0 when the encoder refuses an instruction (a caller
 * must not go on with a shortened program). */
uint32_t sgx535_window_program_words(enum sgx535_window_program program,
                                     uint32_t words[SGX535_WINDOW_PROGRAM_WORDS]);
#endif
