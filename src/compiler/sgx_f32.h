// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The USSE's sum and product of F32 words, bit for bit (docs/internals/compiler/fragment.md#work-on-uniforms).
 * Their operands are zeros and normal numbers; a result that is neither, sgx535_f32_plain() refuses:
 * an infinity for one too large, a denormal for one too small. */
#ifndef POULSBACK_SGX535_F32_H
#define POULSBACK_SGX535_F32_H
#include <stdbool.h>
#include <stdint.h>

#define SGX535_F32_SIGN UINT32_C(0x80000000)

/* A zero or a normal number. */
static inline bool sgx535_f32_plain(uint32_t a)
{
    const uint32_t exponent = a >> 23 & 0xffu;
    return exponent ? exponent != 0xffu : !(a & ~SGX535_F32_SIGN);
}

static inline uint32_t sgx535_f32_pack(uint32_t sign, int32_t exponent, uint32_t mantissa)
{
    return sign | (exponent < 1     ? 1u
                   : exponent > 254 ? UINT32_C(0x7f800000)
                                    : (uint32_t)exponent << 23 | (mantissa & 0x7fffffu));
}

/* The columns below 2^18 of the 24 by 24 bit product are not made; 25/32 of the last place of a
 * product below 2 is added, and the rest is cut off. */
static inline uint32_t sgx535_f32_product(uint32_t a, uint32_t b)
{
    const uint32_t sign = (a ^ b) & SGX535_F32_SIGN, m = (a & 0x7fffffu) | 0x800000u,
                   n = (b & 0x7fffffu) | 0x800000u;
    uint32_t low = 0;
    if (!(a & ~SGX535_F32_SIGN) || !(b & ~SGX535_F32_SIGN))
        return sign;
    for (uint32_t bits = m << 14 ? n & 0x3ffffu : 0u; bits; bits &= bits - 1u)
        low += m << __builtin_ctz(bits) & 0x3ffffu;
    const uint64_t product = (uint64_t)m * n - low + (UINT32_C(25) << 18);
    const uint32_t carry = (uint32_t)(product >> 47);
    return sgx535_f32_pack(sign, (int32_t)((a >> 23 & 0xffu) + (b >> 23 & 0xffu) + carry) - 127,
                           (uint32_t)(product >> (23u + carry)));
}

/* The smaller number keeps one bit below the greater one's last place, and the sum is cut off
 * toward zero. x - x is +0. */
static inline uint32_t sgx535_f32_sum(uint32_t a, uint32_t b)
{
    if ((a & ~SGX535_F32_SIGN) < (b & ~SGX535_F32_SIGN)) {
        const uint32_t t = a;
        a = b, b = t;
    }
    if (!(b & ~SGX535_F32_SIGN))
        return a & ~SGX535_F32_SIGN ? a : a & b;
    const uint32_t down = (a >> 23 & 0xffu) - (b >> 23 & 0xffu),
                   x = ((a & 0x7fffffu) | 0x800000u) << 1,
                   y = down < 32u ? ((b & 0x7fffffu) | 0x800000u) << 1 >> down : 0u,
                   m = (a ^ b) & SGX535_F32_SIGN ? x - y : x + y;
    if (!m)
        return 0;
    const int32_t up = 7 - __builtin_clz(m); /* 1: a carry; below 0: places that cancelled */
    return sgx535_f32_pack(a & SGX535_F32_SIGN, (int32_t)(a >> 23 & 0xffu) + up,
                           up > 0 ? m >> 2 : m << -up >> 1);
}
#endif
