// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The shader code check against literal words; tests/unit/test_code_check.py compares it with the
 * decoder over random ones. */
#include "../../kernel/memory/poulsback_code_check.h"

#include <stdio.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "code-check %u line %d: %s\n", checks, __LINE__, #x);                  \
        }                                                                                          \
    } while (0)

static const struct {
    const char *name;
    sgx535_u32 low, high, allowed;
} words[] = {
    {"zero word", 0, 0, 1},
    {"nop.end", 0, 0xf8040140, 1},
    {"ba", 5, 0xf8000000, 1},
    {"br", 0xfff, 0xf8000040, 1},
    {"idf, stores", 0, 0xf8200000, 1},
    {"idf, pixel back end", 0, 0xf8204000, 1},
    {"wdf", 0, 0xf9200000, 1},
    {"limm", 0x001c96e1, 0xfca16110, 1},
    {"emit, pixel", 0xa4208182, 0xfb200004, 1},
    {"emit, pixel, end", 0xa1200082, 0xfb240004, 1},
    {"emit, MTE state", 0xa0200500, 0xfb274000, 1},
    {"emit, MTE vertex", 0, 0xfb275000, 1},
    {"emit, MTE state, sideband", 0, 0xfb204008, 0},
    {"emit, MTE vertex, sideband", 0, 0xfbe05000, 0},
    {"ptoff.end", 0, 0xf8348000, 1},
    {"atst8, predicate field unused", 0, 0xf9300180, 1},
    {"ldr #4", 0x20000004, 0xfea10000, 0},
    {"ldr #5", 0x20000005, 0xfea10000, 0},
    {"str", 0x20000004, 0xfea90000, 0},
    {"lock", 0, 0xfd200000, 0},
    {"wop", 0, 0xff200000, 0},
    {"emit to the PDS", 0, 0xfb208000, 0},
    {"emit, MTE primitive", 0, 0xfb276000, 0},
    {"emit, MTE control 3", 0, 0xfb207000, 0},
    {"emit, target 3", 0, 0xfb20c000, 0},
    {"emit, pixel, PDS task bits", 0, 0xfb203004, 0},
    {"idf, path 2", 0, 0xf8208000, 0},
    {"br.link", 0, 0xf8000240, 0},
    {"lapc", 0, 0xf8000080, 0},
    {"setl", 0, 0xf80000c0, 0},
    {"savl", 0, 0xf8000100, 0},
    {"cache control, a form the SGX535 does not define", 0, 0xf8400000, 0},
    {"nop, exception bit", 0, 0xf8080140, 0},
    {"ba, a bit the SGX535 does not define", 0, 0xf8001000, 0},
    {"opcode 26", 0, 0xd0000000, 0},
    {"opcode 26, last", 0xffffffff, 0xd7ffffff, 0},
    {"opcode 27", 0, 0xd8000000, 0},
    {"opcode 27, last", 0xffffffff, 0xdfffffff, 0},
    {"opcode 25, last", 0xffffffff, 0xcfffffff, 1},
    {"opcode 28, first", 0, 0xe0000000, 1},
    {"load", 0, 0xe8000000, 1},
    {"store", 0, 0xf0000000, 1},
    {"load, reserved size", 0, 0xe8000030, 0},
    {"load, reserved increment", 0, 0xe8000300, 0},
    {"store, reserved address mode", 0, 0xf0000c00, 0},
    {"opcode 28, last", 0xffffffff, 0xe7ffffff, 1},
    {"opcode 30, last", 0xffffffff, 0xf7ffffff, 0},
};

int main(void)
{
    sgx535_u32 program[64] = {0}, i, at;

    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        const sgx535_u32 one[2] = {words[i].low, words[i].high};
        const sgx535_u32 swapped[2] = {~words[i].low, words[i].high};

        if (poulsback_code_check(one, 1) != words[i].allowed)
            fprintf(stderr, "%s\n", words[i].name);
        CHECK(poulsback_code_check(one, 1) == words[i].allowed);
        /* the low word never decides */
        CHECK(poulsback_code_check(swapped, 1) == words[i].allowed);
    }
    CHECK(poulsback_code_check(program, 0) == 0);
    CHECK(poulsback_code_check(program, 32) == 32);
    /* a refused high word in a low word's place is no instruction */
    program[10] = 0xfea90000;
    CHECK(poulsback_code_check(program, 32) == 32);
    for (at = 32; at--;) {
        program[2 * at + 1] = 0xfea90000;
        CHECK(poulsback_code_check(program, 32) == at);
        CHECK(poulsback_code_check(program, at) == at);
    }
    printf("code-check: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
