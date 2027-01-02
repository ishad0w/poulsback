// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_BYTES_H
#define SGX535_BYTES_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Byte helpers. The host is little-endian, as the GPU's words are. */
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "ld32 and st32 are single loads");
static inline uint32_t ld32(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}
static inline void st32(uint8_t *p, uint32_t value)
{
    memcpy(p, &value, sizeof(value));
}
static inline uint64_t page_up(uint64_t n)
{
    return (n + 4095u) & ~UINT64_C(4095);
}
static inline bool finite(uint32_t v)
{
    return (v & 0x7f800000u) != 0x7f800000u;
}
/* The F32 bit pattern of an integer below 2^24, which F32 holds exactly. */
static inline uint32_t uint_f32(uint32_t value)
{
    uint32_t exponent = 0, leading = value;
    if (!value)
        return 0;
    while (leading >>= 1)
        exponent++;
    return ((exponent + 127u) << 23) | ((value << (23u - exponent)) & 0x7fffffu);
}
#endif
