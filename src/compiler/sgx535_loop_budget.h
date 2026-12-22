// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_LOOP_BUDGET_H
#define SGX535_LOOP_BUDGET_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* One draw's loop budget, and a job's (docs/internals/compiler/index.md#loop-budget): a program's
 * loops share one count of rounds per instance, and the cap keeps a draw's loops within
 * SGX535_LOOP_BUDGET instance-instructions, plus one round. Known gap: a draw that shades a pixel
 * once per layer (blending, discard, no depth write) passes the budget by its layers, which the
 * driver does not know. */
#define SGX535_LOOP_RATE 477800000u /* instance-instructions/s, measured on a GMA 500 */
/* 0.75 s per draw, so that two full-cap draws in one job stay under the 2 s job timeout. */
#define SGX535_LOOP_BUDGET 358350000u
#define SGX535_LOOP_JOB 477800000u /* 1.0 s: an operation past it starts another job */
/* An operation whose fragment code outside loops passes SGX535_LOOP_BAND draws in bands of rows;
 * from SGX535_LOOP_SUMMED on, that code counts toward the job. */
#define SGX535_LOOP_BAND (SGX535_LOOP_BUDGET / 4u) /* past it: bands */
#define SGX535_LOOP_SUMMED (SGX535_LOOP_BAND / 2u) /* from it on: summed */
/* An operation whose vertex code outside loops passes it draws its indices in smaller slices. */
#define SGX535_LOOP_VERTEX (SGX535_LOOP_BUDGET / 8u)
#define SGX535_LOOP_ROUNDS_MAX 65536u

/* The fewest instances a cap counts. A draw of few instances leaves the USE mostly idle and runs
 * each round slower than SGX535_LOOP_RATE: measured on GMA 500, up to 3.7 times slower for 4
 * instances and 2.0 times for 16. Not measured for 8. */
#define SGX535_LOOP_N_OCC 16u

static inline uint32_t sgx535_loop_cap(uint64_t instances, uint32_t instructions)
{
    const uint64_t counted = instances > SGX535_LOOP_N_OCC ? instances : SGX535_LOOP_N_OCC;
    const uint64_t cost = counted * (instructions ? instructions : 1u);
    const uint64_t cap = SGX535_LOOP_BUDGET / cost;
    /* 0 when one round already passes the budget: the first top ends the loops */
    return cap > SGX535_LOOP_ROUNDS_MAX ? SGX535_LOOP_ROUNDS_MAX : (uint32_t)cap;
}

/* As the F32 SA word the program's TEST reads. */
static inline uint32_t sgx535_loop_cap_word(uint64_t instances, uint32_t instructions)
{
    const float cap = (float)sgx535_loop_cap(instances, instructions);
    uint32_t word;
    memcpy(&word, &cap, sizeof(word));
    return word;
}

/* The most a capped draw's loops run, in instance-instructions: the cap's rounds, and once more the
 * code after an inner loop that the top past the cap leaves behind. */
static inline uint64_t sgx535_loop_cost(uint64_t instances, uint32_t instructions)
{
    return ((uint64_t)sgx535_loop_cap(instances, instructions) + 1u) * instances *
           (instructions ? instructions : 1u);
}
/* The most loops whose rounds the CPU can know (docs/internals/compiler/index.md#known-bounds). */
#define SGX535_LOOP_TRIPS 16u
enum sgx535_loop_compare { /* the loop ends when the counter is ... the limit */
                           SGX535_LOOP_GE,
                           SGX535_LOOP_GT,
                           SGX535_LOOP_LT,
                           SGX535_LOOP_LE
};
enum sgx535_loop_limit {
    SGX535_LOOP_LIMIT_CONSTANT,
    SGX535_LOOP_LIMIT_FLOAT, /* the dword's F32 bits */
    SGX535_LOOP_LIMIT_INT    /* the dword as an int32, converted to F32 */
};
struct sgx535_loop_trip {
    uint8_t inner;      /* the loops directly inside it, which follow it in the array */
    uint8_t top;        /* terminator first: the last round enters no inner loop */
    uint8_t compare;    /* sgx535_loop_compare */
    uint8_t limit_kind; /* sgx535_loop_limit */
    uint32_t dword;     /* the limit's uniform dword */
    float init, step, limit;
};
struct sgx535_loop_trips {
    uint8_t count; /* each loop before the loops inside it */
    bool known;
    struct sgx535_loop_trip loop[SGX535_LOOP_TRIPS];
};

/* Past any cap: a loop that never ends, or whose counter leaves F32's exact integers. */
#define SGX535_LOOP_ENDLESS (UINT64_C(1) << 40)

/* The bodies loop T enters with the uniform dwords CB (WORDS of them). */
static inline uint64_t sgx535_loop_rounds(const struct sgx535_loop_trip *t, const uint32_t *cb,
                                          uint32_t words)
{
    const double x0 = t->init, s = t->step;
    double limit = t->limit, q;
    if (t->limit_kind != SGX535_LOOP_LIMIT_CONSTANT) {
        if (t->dword >= words)
            return SGX535_LOOP_ENDLESS;
        if (t->limit_kind == SGX535_LOOP_LIMIT_INT) {
            limit = (float)(int32_t)cb[t->dword];
        } else {
            float f;
            memcpy(&f, &cb[t->dword], sizeof(f));
            limit = f;
        }
    }
    if (limit != limit) /* NaN: no compare ends it */
        return SGX535_LOOP_ENDLESS;
    switch (t->compare) {
    case SGX535_LOOP_GE:
    case SGX535_LOOP_GT:
        if (t->compare == SGX535_LOOP_GE ? x0 >= limit : x0 > limit)
            return 0;
        if (s <= 0)
            return SGX535_LOOP_ENDLESS;
        q = (limit - x0) / s;
        break;
    default:
        if (t->compare == SGX535_LOOP_LE ? x0 <= limit : x0 < limit)
            return 0;
        if (s >= 0)
            return SGX535_LOOP_ENDLESS;
        q = (x0 - limit) / -s;
        break;
    }
    if (!(q < (double)(1u << 24)))
        return SGX535_LOOP_ENDLESS;
    const uint64_t whole = (uint64_t)q;
    /* GE and LE end at the first round at or past q, GT and LT at the first one past it */
    return t->compare == SGX535_LOOP_GE || t->compare == SGX535_LOOP_LE ? whole + (whole < q)
                                                                        : whole + 1u;
}

static inline uint64_t sgx535_loop_tops_from(const struct sgx535_loop_trips *t, uint32_t *at,
                                             const uint32_t *cb, uint32_t words)
{
    const struct sgx535_loop_trip *l = &t->loop[(*at)++];
    uint64_t inner = 0;
    for (uint32_t k = 0; k < l->inner && *at < t->count; k++)
        inner += sgx535_loop_tops_from(t, at, cb, words);
    const uint64_t n = sgx535_loop_rounds(l, cb, words);
    if (n >= SGX535_LOOP_ENDLESS || inner >= SGX535_LOOP_ENDLESS)
        return SGX535_LOOP_ENDLESS;
    /* n tops that enter the body, their inner loops' tops, and the top that ends the loop; a
     * terminator after the inner loops may enter them in that last round too */
    const uint64_t tops = l->top ? n + 1u + n * inner : (n + 1u) * (1u + inner);
    return tops < SGX535_LOOP_ENDLESS ? tops : SGX535_LOOP_ENDLESS;
}

/* The loop tops a program with KNOWN trips passes, counted as its round counter counts them. */
static inline uint64_t sgx535_loop_tops(const struct sgx535_loop_trips *t, const uint32_t *cb,
                                        uint32_t words)
{
    uint64_t tops = 0;
    for (uint32_t at = 0; at < t->count && tops < SGX535_LOOP_ENDLESS;)
        tops += sgx535_loop_tops_from(t, &at, cb, words);
    return tops < SGX535_LOOP_ENDLESS ? tops : SGX535_LOOP_ENDLESS;
}

/* A loop is cut short when any top, the one that ends it included, passes the cap. */
static inline bool sgx535_loop_truncated(const struct sgx535_loop_trips *t, uint32_t cap,
                                         const uint32_t *cb, uint32_t words)
{
    return t->known && t->count && sgx535_loop_tops(t, cb, words) > cap;
}
#endif
