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

/* Whether SGX535 takes the word and whether SGX545 does. */
static const struct {
    const char *name;
    poulsback_u32 low, high, allowed[2];
} words[] = {
    {"zero word", 0, 0, {1, 1}},
    {"nop.end", 0, 0xf8040140, {1, 1}},
    {"nop, low bit 0", 1, 0xf8000140, {1, 0}},
    {"nop, a predicate", 0, 0xf9000140, {1, 0}},
    {"ba", 5, 0xf8000000, {1, 1}},
    {"ba, the window's last", 0xffff, 0xf8000000, {1, 1}},
    {"ba, past the window", 0x10000, 0xf8000000, {1, 0}},
    {"ba, !p1", 5, 0xfe000000, {1, 1}},
    {"ba, predicate 7", 5, 0xff000000, {1, 0}},
    {"br, p2", 5, 0xfb000040, {1, 1}},
    {"br, predicate 7", 5, 0xff000040, {1, 0}},
    {"idf, stores", 0, 0xf8200000, {1, 1}},
    {"idf, pixel back end", 0, 0xf8204000, {1, 1}},
    {"idf, counter 1", 0, 0xf8200001, {1, 1}},
    {"idf, counter 2", 0, 0xf8200002, {1, 0}},
    {"idf, a low word", 1, 0xf8200000, {1, 0}},
    {"wdf", 0, 0xf9200000, {1, 1}},
    {"wdf, counter 3", 0, 0xf9200003, {1, 0}},
    {"wdf, a low word", 0x80000000, 0xf9200000, {1, 0}},
    {"limm", 0x001c96e1, 0xfca16110, {1, 1}},
    {"limm, low bits 31:28", 0x101c96e1, 0xfca16110, {1, 0}},
    {"limm, its value in the sources' bank bits", 0x00003fff, 0xfc23f1f0, {1, 1}},
    {"limm to a global register", 0x08000000, 0xfc280001, {1, 0}},
    {"emit, pixel", 0xa4208182, 0xfb200004, {1, 1}},
    {"emit, pixel, end", 0xa1200082, 0xfb240004, {1, 1}},
    {"emit, pixel, empty tile", 0x80200000, 0xfb260040, {1, 1}},
    {"emit, MTE state", 0xa0200500, 0xfb274000, {1, 0}},
    {"emit, MTE state, whole", 0xa0200000, 0xfb274000, {1, 1}},
    {"emit, MTE state, in parts", 0xa0000000, 0xfb234400, {0, 1}},
    {"emit, MTE vertex", 0, 0xfb275000, {1, 0}},
    {"emit, MTE vertex, in parts", 0xa0200000, 0xfb275400, {0, 1}},
    {"emit, VCB state", 0xa0000000, 0xfb23c000, {0, 1}},
    {"emit, VCB vertex, in parts", 0xa0000000, 0xfb27d400, {0, 1}},
    {"emit, VCB vertex, frees the partition", 0xa0200000, 0xfb23d000, {0, 0}},
    {"emit, MTE state, sideband", 0, 0xfb204008, {0, 0}},
    {"emit, MTE vertex, sideband", 0, 0xfbe05000, {0, 0}},
    {"emit, end of a strip", 0xa0000000, 0xfb237000, {0, 0}},
    {"pcoeff", 0, 0xf8300000, {1, 1}},
    {"ptoff.end", 0, 0xf8348000, {1, 1}},
    {"atst8, predicate field unused", 0, 0xf9300180, {1, 1}},
    {"depthf", 0, 0xfb300000, {1, 1}},
    {"wop", 0, 0xff200000, {0, 1}},
    {"wop, partition 1", 1, 0xff200000, {0, 0}},
    {"phas, at once", 0xffff, 0xfa44001f, {0, 1}},
    {"phas, wait 1, end", 0x40, 0xfa440100, {0, 1}},
    {"phas, wait 2", 0x2003, 0xfa440200, {0, 1}},
    {"phas, wait 2, past the window", 0x10000, 0xfa440200, {0, 0}},
    {"phas, wait 3", 0, 0xfa440300, {0, 0}},
    {"phas, the last", 0, 0xfa440700, {0, 1}},
    {"phas, the last, a target", 1, 0xfa440700, {0, 0}},
    {"phas, 128 temporaries", 0, 0xfa440720, {0, 0}},
    {"phas, rate 2", 0, 0xfa441000, {0, 0}},
    {"phas, from registers", 0, 0xfa400000, {0, 0}},
    {"ldr #4", 0x20000004, 0xfea10000, {0, 0}},
    {"ldr #5", 0x20000005, 0xfea10000, {0, 0}},
    {"str", 0x20000004, 0xfea90000, {0, 0}},
    {"lock", 0, 0xfd200000, {0, 0}},
    {"release", 1, 0xfd200000, {0, 0}},
    {"lock #7, nosched", 0x70, 0xfd200800, {0, 0}},
    {"monitor", 0, 0xfa200000, {0, 0}},
    {"emit to the PDS", 0, 0xfb208000, {0, 0}},
    {"emit, MTE primitive", 0, 0xfb276000, {0, 0}},
    {"emit, target 3, nothing in it", 0, 0xfb20c000, {0, 0}},
    {"emit, pixel, PDS task bits", 0, 0xfb203004, {0, 0}},
    {"operand increments", 0, 0xfa100000, {0, 0}},
    {"idf, path 2", 0, 0xf8208000, {0, 0}},
    {"br.link", 0, 0xf8000240, {0, 0}},
    {"lapc", 0, 0xf8000080, {0, 0}},
    {"setl", 0, 0xf80000c0, {0, 0}},
    {"savl", 0, 0xf8000100, {0, 0}},
    {"exception barrier", 0, 0xf8080200, {0, 0}},
    {"cache control", 0, 0xf8400000, {0, 0}},
    {"nop, exception bit", 0, 0xf8080140, {0, 0}},
    {"ba, a bit the core does not define", 0, 0xf8001000, {0, 0}},
    {"opcode 26", 0, 0xd0000000, {0, 1}},
    {"opcode 26, a predicate", 0, 0xd1000000, {0, 0}},
    {"opcode 26, divide", 0, 0xd0100000, {0, 0}},
    {"opcode 26, high word to i2", 0, 0xd0000060, {0, 1}},
    {"opcode 26, high word to i3", 0, 0xd0000070, {0, 0}},
    {"opcode 26, a bit the core does not define", 0, 0xd0000008, {0, 0}},
    {"opcode 27", 0, 0xd8000000, {0, 0}},
    {"opcode 27, last", 0xffffffff, 0xdfffffff, {0, 0}},
    {"opcode 25, last", 0xffffffff, 0xcfffffff, {1, 1}},
    {"sample", 0xe0000000, 0xe0011400, {1, 1}},
    {"sample, dimension 3", 0, 0xe0000c00, {1, 0}},
    {"sample, comparison 3", 0, 0xe0000060, {1, 0}},
    {"sample, coordinate type 3", 0, 0xe0000018, {1, 0}},
    {"sample, raw", 0, 0xe0004000, {1, 0}},
    {"sample, information", 0, 0xe0008000, {1, 0}},
    {"opcode 28, last", 0xffffffff, 0xe7ffffff, {1, 0}},
    {"load", 0, 0xe8000000, {1, 1}},
    {"load, line fill, counter 1, pa64", 0x08000000, 0xe8080081, {1, 1}},
    {"load, tiled", 0, 0xe8000800, {1, 0}},
    {"load, short", 0, 0xe8400000, {1, 0}},
    {"load, reserved size", 0, 0xe8000030, {0, 0}},
    {"load, reserved increment", 0, 0xe8000300, {0, 0}},
    {"store past the cache", 0, 0xf0000002, {1, 1}},
    {"store into the cache", 0, 0xf0000000, {1, 0}},
    {"store past the first level alone", 0, 0xf0080002, {1, 0}},
    {"store, tiled", 0, 0xf0000802, {1, 0}},
    {"store, limit check", 0, 0xf0000042, {1, 0}},
    {"store, reserved size", 0, 0xf0000032, {0, 0}},
    {"store, reserved address mode", 0, 0xf0000c02, {0, 0}},
    {"opcode 30, last", 0xffffffff, 0xf7ffffff, {0, 0}},
    /* Operands in the special bank: constants below 64, registers of the core from there on. */
    {"mov to the sink", 0xa0000000, 0x28a90001, {1, 1}},
    {"mov to a constant", 0xa2000000, 0x28a90001, {1, 0}},
    {"mov to a global register", 0xa8000000, 0x28a90001, {1, 0}},
    {"mov to o64", 0xa8000000, 0x28a10001, {1, 1}},
    {"ima32 to a global register", 0x08000000, 0xd0080001, {0, 0}},
    {"opcode 7, bit 19 is no bank", 0x08000000, 0x38080001, {1, 1}},
    {"dot product to i0 and o64", 0x08000000, 0x10280201, {1, 1}},
    {"dot product to a global register", 0x08000000, 0x10280001, {1, 0}},
    {"and of g17, the pipe", 0x60002881, 0x50230000, {1, 1}},
    {"xor of the face in src2", 0x10000050, 0x58210000, {1, 1}},
    {"test of g16, the face", 0x600c2801, 0x480b1181, {1, 1}},
    {"test of g16 to g19", 0x600c2801, 0x480bf181, {1, 0}},
    {"and of g17 to g18", 0x60002881, 0x50231000, {1, 0}},
    {"and of g18", 0x60002901, 0x50230000, {1, 0}},
    {"and of g27 in src2", 0x1000005b, 0x50210000, {1, 0}},
    {"r80 is no special register", 0x00002850, 0x50200000, {1, 1}},
    {"fmad of c56", 0x00000038, 0x00210000, {1, 1}},
    {"fmad of c57, whose repeat could leave the constants", 0x10000039, 0x00210000, {1, 0}},
    {"mov of c60 to c63", 0x40001e00, 0x28223000, {1, 1}},
    {"mov of c60 to g0", 0x40001e00, 0x28224000, {1, 0}},
    {"opcode 7, g16 in src2", 0x10000050, 0x38000080, {1, 0}},
    {"opcode 7, bit 16 is no bank", 0x50002850, 0x38030000, {1, 1}},
    {"store of g16", 0x10000050, 0xf0210002, {1, 1}},
    {"store of g20", 0x10000054, 0xf0210002, {1, 0}},
    {"depthf of g18", 0x10000052, 0xfb310000, {1, 0}},
};

/* A relative branch of SGX545: from instruction FIRST of an object of TOTAL. */
static const struct {
    poulsback_u32 first, total, low, allowed;
} branches[] = {
    {0, 0x10000, 0, 1},            /* to itself */
    {8, 0x10000, 0x3fff8, 1},      /* back to the first */
    {8, 0x10000, 0x3fff7, 0},      /* before it */
    {0, 0x10000, 0xffff, 1},       /* the last of a window */
    {0, 0x10000, 0x10000, 0},      /* the next window */
    {0xffff, 0x10000, 1, 0},       /* the same from the end */
    {0xffff, 0x10000, 0x30001, 1}, /* as far back as a window goes */
    {0xffff, 0x10000, 0x30000, 0}, /* one more */
    {0, 0x10000, 0x20000, 0},      /* a megabyte down */
    {3, 512, 508, 1},              /* the last of a page */
    {3, 512, 509, 0},              /* another object */
    {3, 512, 0x40000001, 0},       /* a bit the core does not define */
    {3, 512, 0x40001, 0},          /* and the first of them */
};

static const struct poulsback_code_rules *const cores[2] = {&poulsback_code_sgx535,
                                                            &poulsback_code_sgx545};

int main(void)
{
    poulsback_u32 program[64] = {0}, i, core, at;

    for (core = 0; core < 2; core++) {
        const struct poulsback_code_rules *const rules = cores[core];

        for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
            const poulsback_u32 one[2] = {words[i].low, words[i].high};
            const poulsback_u32 swapped[2] = {~words[i].low, words[i].high};

            if (poulsback_code_check(rules, one, 1, 0, 512) != words[i].allowed[core])
                fprintf(stderr, "%s, core %u\n", words[i].name, core);
            CHECK(poulsback_code_check(rules, one, 1, 0, 512) == words[i].allowed[core]);
            /* SGX535: the low word never decides */
            CHECK(core || poulsback_code_check(rules, swapped, 1, 0, 1) == words[i].allowed[core]);
        }
        CHECK(poulsback_code_check(rules, program, 0, 0, 32) == 0);
        CHECK(poulsback_code_check(rules, program, 32, 0, 32) == 32);
        /* a refused high word in a low word's place is no instruction */
        program[10] = 0xfea90000;
        CHECK(poulsback_code_check(rules, program, 32, 0, 32) == 32);
        for (at = 32; at--;) {
            program[2 * at + 1] = 0xfea90000;
            CHECK(poulsback_code_check(rules, program, 32, 0, 32) == at);
            CHECK(poulsback_code_check(rules, program, at, 0, 32) == at);
        }
        for (at = 0; at < 64; at++)
            program[at] = 0;
    }
    for (i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
        const poulsback_u32 br[4] = {0, 0, branches[i].low, 0xf8000040};

        CHECK(poulsback_code_check(&poulsback_code_sgx545, br + 2, 1, branches[i].first,
                                   branches[i].total) == branches[i].allowed);
        /* the same as the second of a call */
        if (branches[i].first)
            CHECK(poulsback_code_check(&poulsback_code_sgx545, br, 2, branches[i].first - 1,
                                       branches[i].total) == 1 + branches[i].allowed);
        CHECK(poulsback_code_check(&poulsback_code_sgx535, br + 2, 1, branches[i].first,
                                   branches[i].total) == 1);
    }
    CHECK(!poulsback_code_sgx535.both_words && poulsback_code_sgx545.both_words);
    printf("code-check: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
