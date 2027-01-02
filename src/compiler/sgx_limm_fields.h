// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The LIMM instruction's words. Callers validate the bank, register and end fields. */
#ifndef POULSBACK_SGX535_LIMM_FIELDS_H
#define POULSBACK_SGX535_LIMM_FIELDS_H
#include <stdint.h>
typedef uint32_t sgx535_limm_word;

static inline sgx535_limm_word sgx535_limm_data_low(sgx535_limm_word bits)
{
    return bits & 0x001fffffU;
}

static inline sgx535_limm_word sgx535_limm_data_high(sgx535_limm_word bits)
{
    return ((bits >> 21) & 31U) << 4 | ((bits >> 26) & 63U) << 12;
}

static inline void sgx535_limm_compose_flags(sgx535_limm_word bank, sgx535_limm_word reg,
                                             sgx535_limm_word immediate, sgx535_limm_word end,
                                             sgx535_limm_word skipinv, sgx535_limm_word nosched,
                                             sgx535_limm_word words[2])
{
    words[0] = sgx535_limm_data_low(immediate) | reg << 21;
    words[1] = 0xfc200000U | skipinv << 23 | nosched << 22 | bank | end << 18 |
               sgx535_limm_data_high(immediate);
}

/* With .skipinv, scheduled. */
static inline void sgx535_limm_compose(sgx535_limm_word bank, sgx535_limm_word reg,
                                       sgx535_limm_word immediate, sgx535_limm_word end,
                                       sgx535_limm_word words[2])
{
    sgx535_limm_compose_flags(bank, reg, immediate, end, 1, 0, words);
}
#endif
