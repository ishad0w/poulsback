// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The LIMM instruction's words. Callers validate the bank, register and end fields. */
#ifndef POULSBACK_SGX_LIMM_FIELDS_H
#define POULSBACK_SGX_LIMM_FIELDS_H
#include <stdint.h>
typedef uint32_t sgx_limm_word;

static inline sgx_limm_word sgx_limm_data_low(sgx_limm_word bits)
{
    return bits & 0x001fffffU;
}

static inline sgx_limm_word sgx_limm_data_high(sgx_limm_word bits)
{
    return ((bits >> 21) & 31U) << 4 | ((bits >> 26) & 63U) << 12;
}

static inline void sgx_limm_compose_flags(sgx_limm_word bank, sgx_limm_word reg,
                                          sgx_limm_word immediate, sgx_limm_word end,
                                          sgx_limm_word skipinv, sgx_limm_word nosched,
                                          sgx_limm_word words[2])
{
    words[0] = sgx_limm_data_low(immediate) | reg << 21;
    words[1] = 0xfc200000U | skipinv << 23 | nosched << 22 | bank | end << 18 |
               sgx_limm_data_high(immediate);
}

/* With .skipinv, scheduled. */
static inline void sgx_limm_compose(sgx_limm_word bank, sgx_limm_word reg, sgx_limm_word immediate,
                                    sgx_limm_word end, sgx_limm_word words[2])
{
    sgx_limm_compose_flags(bank, reg, immediate, end, 1, 0, words);
}
#endif
