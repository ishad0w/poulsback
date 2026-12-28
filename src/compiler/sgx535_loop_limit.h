// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What a shader computes from uniforms as a loop's limit, evaluated by the draw as a range that the
 * USSE's own result lies in (docs/internals/compiler/index.md#limits-computed-from-uniforms). */
#ifndef SGX535_LOOP_LIMIT_H
#define SGX535_LOOP_LIMIT_H
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sgx535_f32.h"

/* The most that a loop's counter, its step and a constant that its compare adds may be: the sum of
 * two is exact, too. */
#define SGX535_LOOP_EXACT 8388608.0
/* The most values that the limits of a program's loops are made of. */
#define SGX535_LOOP_VALUES 32u
enum sgx535_loop_limit {
    SGX535_LIMIT_ANY, /* not a uniform's: any number, or a NaN */
    SGX535_LIMIT_CONSTANT,
    SGX535_LIMIT_FLOAT,    /* the uniform dword WORD, F32 bits */
    SGX535_LIMIT_INTEGER,  /* the same as an int32, converted to F32 */
    SGX535_LIMIT_LESS,     /* A < B */
    SGX535_LIMIT_NOT_LESS, /* A >= B */
    SGX535_LIMIT_SELECT,   /* A != 0.0 ? B : C */
    SGX535_LIMIT_ADD,
    SGX535_LIMIT_MUL,
    SGX535_LIMIT_MIN,
    SGX535_LIMIT_MAX,
    SGX535_LIMIT_NEG,
    SGX535_LIMIT_ABS,
    SGX535_LIMIT_FRACT,
    SGX535_LIMIT_RCP
};
struct sgx535_loop_value {
    uint8_t op, a, b, c; /* sgx535_loop_limit; earlier values */
    uint32_t word;
};
/* LO to HI, or NaNs: any number, or a NaN. A value that is one end alone may be infinite the other
 * way, never a NaN. */
struct sgx535_loop_range {
    double lo, hi;
};

static inline struct sgx535_loop_range sgx535_loop_any(void)
{
    return (struct sgx535_loop_range){NAN, NAN};
}
/* The range from LO to HI, whose ends may be infinite, of results: a finite one past F32's greatest
 * number is an infinity, and a denormal may be a zero or rounded. */
static inline struct sgx535_loop_range sgx535_loop_between(double lo, double hi)
{
    if (!(lo <= hi) || (isinf(lo) && isinf(hi)) || (lo < -FLT_MAX && !isinf(lo)) ||
        (hi > FLT_MAX && !isinf(hi)))
        return sgx535_loop_any();
    if (fabs(lo) < FLT_MIN && lo != 0.0)
        lo = lo < 0.0 ? -FLT_MIN : 0.0;
    if (fabs(hi) < FLT_MIN && hi != 0.0)
        hi = hi > 0.0 ? FLT_MIN : 0.0;
    return (struct sgx535_loop_range){lo, hi};
}
static inline struct sgx535_loop_range sgx535_loop_point(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof(f));
    return !isfinite(f)             ? sgx535_loop_any()
           : sgx535_f32_plain(bits) ? (struct sgx535_loop_range){f, f}
                                    : sgx535_loop_between(fmin(f, 0.0), fmax(f, 0.0));
}
static inline uint32_t sgx535_loop_bits(double v)
{
    const float f = (float)v;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

/* The sum of A and B, or their PRODUCT: the USSE's own where each is one number, else at most four
 * units of the last place wider. */
static inline struct sgx535_loop_range
sgx535_loop_arithmetic(struct sgx535_loop_range a, struct sgx535_loop_range b, bool product)
{
    if (a.lo == a.hi && b.lo == b.hi) {
        const uint32_t x = sgx535_loop_bits(a.lo), y = sgx535_loop_bits(b.lo);
        return sgx535_loop_point(product ? sgx535_f32_product(x, y) : sgx535_f32_sum(x, y));
    }
    if (!product) {
        /* what a sum loses is a part of its operands */
        const double lo = (fabs(a.lo) + fabs(b.lo)) * 0x1p-21,
                     hi = (fabs(a.hi) + fabs(b.hi)) * 0x1p-21;
        return sgx535_loop_between(a.lo + b.lo - lo, a.hi + b.hi + hi);
    }
    if (!isfinite(a.lo) || !isfinite(a.hi) || !isfinite(b.lo) || !isfinite(b.hi))
        return sgx535_loop_any(); /* 0 * inf is a NaN */
    const double p[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
    const double lo = fmin(fmin(p[0], p[1]), fmin(p[2], p[3])),
                 hi = fmax(fmax(p[0], p[1]), fmax(p[2], p[3]));
    return sgx535_loop_between(lo - fabs(lo) * 0x1p-21, hi + fabs(hi) * 0x1p-21);
}

/* A - floor(A) as FRC gives it: exact where F32 holds the difference. */
static inline struct sgx535_loop_range sgx535_loop_fract(struct sgx535_loop_range a)
{
    const double down = floor(a.lo), lo = a.lo - down, hi = a.hi - down;
    if (!(a.lo >= -SGX535_LOOP_EXACT && a.hi <= SGX535_LOOP_EXACT))
        return sgx535_loop_any();
    if (down != floor(a.hi))
        return (struct sgx535_loop_range){0.0, 1.0};
    return (struct sgx535_loop_range){(float)lo == lo ? lo : lo - 0x1p-23,
                                      (float)hi == hi ? hi : hi + 0x1p-23};
}

/* The lesser of A and B, or the GREATER one: MIN and MAX return the operand that is not a NaN. */
static inline struct sgx535_loop_range sgx535_loop_extreme(struct sgx535_loop_range a,
                                                           struct sgx535_loop_range b, bool greater)
{
    const bool all = a.lo <= a.hi && b.lo <= b.hi;
    struct sgx535_loop_range r =
        greater ? (struct sgx535_loop_range){fmax(a.lo, b.lo), fmax(a.hi, b.hi)}
                : (struct sgx535_loop_range){fmin(a.lo, b.lo), fmin(a.hi, b.hi)};
    if (!all && r.lo <= r.hi)
        *(greater ? &r.hi : &r.lo) = greater ? INFINITY : -INFINITY;
    return r;
}

/* The range of value V, whose operands' ranges are A, B and C, for the uniform dwords CB (WORDS of
 * them). */
static inline struct sgx535_loop_range sgx535_loop_value(const struct sgx535_loop_value *v,
                                                         struct sgx535_loop_range a,
                                                         struct sgx535_loop_range b,
                                                         struct sgx535_loop_range c,
                                                         const uint32_t *cb, uint32_t words)
{
    const bool both = a.lo <= a.hi && b.lo <= b.hi;
    /* A compare tests the sign of a difference, and a denormal one is a zero. */
    const bool less = b.lo - a.hi >= FLT_MIN;
    switch (v->op) {
    case SGX535_LIMIT_CONSTANT:
        return sgx535_loop_point(v->word);
    case SGX535_LIMIT_FLOAT:
        return v->word < words ? sgx535_loop_point(cb[v->word]) : sgx535_loop_any();
    case SGX535_LIMIT_INTEGER:
        return v->word < words ? sgx535_loop_point(sgx535_loop_bits((int32_t)cb[v->word]))
                               : sgx535_loop_any();
    case SGX535_LIMIT_LESS:
        return (struct sgx535_loop_range){less, !(a.lo >= b.hi)};
    case SGX535_LIMIT_NOT_LESS:
        return (struct sgx535_loop_range){a.lo >= b.hi, !less};
    case SGX535_LIMIT_SELECT:
        if (a.lo > 0.0 || a.hi < 0.0)
            return b;
        if (a.lo == 0.0 && a.hi == 0.0)
            return c;
        return b.lo <= b.hi && c.lo <= c.hi
                   ? (struct sgx535_loop_range){fmin(b.lo, c.lo), fmax(b.hi, c.hi)}
                   : sgx535_loop_any();
    case SGX535_LIMIT_ADD:
    case SGX535_LIMIT_MUL:
        return both ? sgx535_loop_arithmetic(a, b, v->op == SGX535_LIMIT_MUL) : sgx535_loop_any();
    case SGX535_LIMIT_MIN:
    case SGX535_LIMIT_MAX:
        return sgx535_loop_extreme(a, b, v->op == SGX535_LIMIT_MAX);
    case SGX535_LIMIT_NEG:
        return (struct sgx535_loop_range){-a.hi, -a.lo};
    case SGX535_LIMIT_ABS:
        return a.hi <= 0.0  ? (struct sgx535_loop_range){-a.hi, -a.lo}
               : a.lo < 0.0 ? (struct sgx535_loop_range){0.0, fmax(-a.lo, a.hi)}
                            : a;
    case SGX535_LIMIT_FRACT:
        return sgx535_loop_fract(a);
    case SGX535_LIMIT_RCP: /* its rounding is not known */
        return a.lo > 0.0 || a.hi < 0.0
                   ? sgx535_loop_between(1.0 / a.hi - fabs(1.0 / a.hi) * 0x1p-16,
                                         1.0 / a.lo + fabs(1.0 / a.lo) * 0x1p-16)
                   : sgx535_loop_any();
    default:
        return sgx535_loop_any();
    }
}
#endif
