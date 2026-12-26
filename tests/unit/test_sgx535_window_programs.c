// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The two fixed fragment programs of a scene (solid constant, colour) as literal words, recorded
 * from this driver's own earlier builder, a fragment compiler; the solid program's from its
 * two-pack form (no clamp). An encoder that refuses an instruction leaves no program. */
#include "sgx535_use_encode.h"
#include "sgx535_window_programs.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        assert(x);                                                                                 \
    } while (0)

/* The encoder refuses its REFUSE-th instruction (0: none) since APPENDS was
 * last cleared: tools/build-userspace.py wraps sgx535_use_append for this test. */
enum sgx535_use_status __real_sgx535_use_append(uint32_t *, uint32_t *, uint32_t,
                                                const struct sgx535_use_instruction *);
enum sgx535_use_status __wrap_sgx535_use_append(uint32_t *, uint32_t *, uint32_t,
                                                const struct sgx535_use_instruction *);
static unsigned appends, refuse;
enum sgx535_use_status __wrap_sgx535_use_append(uint32_t *words, uint32_t *count, uint32_t capacity,
                                                const struct sgx535_use_instruction *in)
{
    if (++appends == refuse)
        return SGX535_USE_ERR_RANGE;
    return __real_sgx535_use_append(words, count, capacity, in);
}

/* Four colour moves, the two constants, the clamp of each channel and the four byte packs. */
static const uint32_t colour_words[SGX535_WINDOW_PROGRAM_WORDS] = {
    0xa0000000u, 0x28a10000u, 0xa0200080u, 0x28a10000u, 0xa0400100u, 0x28a10000u,
    0xa0600180u, 0x28a10000u, 0x00800000u, 0xfca00000u, 0x00a00000u, 0xfca0f1c0u,
    0x00c00004u, 0x18a00200u, 0x00000305u, 0x18a00000u, 0x00c00084u, 0x18a00200u,
    0x00200305u, 0x18a00000u, 0x00c00104u, 0x18a00200u, 0x00400305u, 0x18a00000u,
    0x00c00184u, 0x18a00200u, 0x00600305u, 0x18a00000u, 0x20040000u, 0x40a10c11u,
    0x20040080u, 0x40a10c09u, 0x20040100u, 0x40a10c05u, 0x20040180u, 0x40a50c21u};
/* Two two-byte packs straight from the uniforms (G, R into bytes 1, 2; B, A into bytes 0, 3), the
 * last ending the program; no moves and no clamp. */
static const uint32_t solid_words[4] = {0xf0040101u, 0x40801c19u, 0xf0040184u, 0x40841c25u};

/* The solid program's words read field by field too: sources 1 and 2 are SA (bank 3) 2 and 1, then
 * 3 and 4; lane masks 6 and 9; only the second ends. */
static void solid_fields(const uint32_t words[4])
{
    static const uint32_t reads[2][2] = {{2, 1}, {3, 4}}, masks[2] = {6, 9};
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t low = words[2 * i], high = words[2 * i + 1];
        CHECK((low >> 30) == 3 && ((low >> 7) & 127u) == reads[i][0]);
        CHECK(((low >> 28) & 3u) == 3 && (low & 127u) == reads[i][1]);
        CHECK(((high >> 2) & 15u) == masks[i]);
    }
    CHECK(words[1] != words[3]);
}

static void program(enum sgx535_window_program which, const uint32_t *expected, uint32_t count)
{
    uint32_t words[SGX535_WINDOW_PROGRAM_WORDS];
    for (refuse = 1; refuse <= count / 2u; refuse++) {
        appends = 0;
        CHECK(!sgx535_window_program_words(which, words) && appends == refuse);
    }
    refuse = appends = 0;
    CHECK(sgx535_window_program_words(which, words) == count && appends == count / 2u);
    CHECK(!memcmp(words, expected, count * sizeof(*words)));
}

int main(void)
{
    program(SGX535_WINDOW_PROGRAM_COLOUR, colour_words, 36);
    program(SGX535_WINDOW_PROGRAM_SOLID, solid_words, 4);
    solid_fields(solid_words);
    printf("window_programs_checks=%u\n", checks);
    return 0;
}
