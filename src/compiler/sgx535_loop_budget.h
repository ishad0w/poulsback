// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_LOOP_BUDGET_H
#define SGX535_LOOP_BUDGET_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sgx535_loop_limit.h"

/* A draw's loops and the jobs they take (docs/internals/compiler/index.md#loop-budget): a program's
 * loops share one count of rounds per instance, which a cap from the draw ends. Known gap: a draw
 * that shades a pixel once per layer (blending, discard, no depth write) passes its price by its
 * layers, which the driver does not know. */
#define SGX535_LOOP_RATE 477800000u /* instance-instructions/s, measured on a GMA 500 */
/* 0.75 s at SGX535_LOOP_RATE: what the cap of a loop whose rounds are not known lets a draw run. */
#define SGX535_LOOP_BUDGET 358350000u
/* A job's charges: 1.0 s of code outside loops or of fragment loops of unknown rounds, or 0.5 s of
 * other loops, whose price counts twice. An operation past it starts another job. */
#define SGX535_LOOP_JOB 477800000u
/* The charges of a job with loops of known rounds, an eighth of a second. A frame's next one is
 * submitted when it has ended: another program's picture waits for one of them beside a long
 * draw. */
#define SGX535_LOOP_PART (SGX535_LOOP_JOB / 4u)
#define SGX535_LOOP_JOBS 20u /* the most such jobs one draw's loops take whole: 10 s */
/* The most charges of the loops of an operation that no split makes cheaper, half of it for each
 * program when both have loops: 1.25 s, which leaves the rest of a job's 2 s to the code beside the
 * loops. Also those of a band with loops of unknown rounds: they are charged for their cap, which
 * few reach, so smaller bands would only cost time. */
#define SGX535_LOOP_LEAST (SGX535_LOOP_JOB / 2u * 5u)
/* An operation whose fragment code outside loops passes SGX535_LOOP_BAND draws in bands of rows;
 * from SGX535_LOOP_SUMMED on, that code counts toward the job. */
#define SGX535_LOOP_BAND (SGX535_LOOP_BUDGET / 4u) /* past it: bands */
#define SGX535_LOOP_SUMMED (SGX535_LOOP_BAND / 2u) /* from it on: summed */
/* An operation whose vertex code outside loops passes it draws its indices in smaller slices. */
#define SGX535_LOOP_VERTEX (SGX535_LOOP_BUDGET / 8u)
#define SGX535_LOOP_ROUNDS_MAX 65536u

/* The fewest instances that a cap and the price of vertices, and that the price of pixels count. A
 * draw of few instances leaves the USE mostly idle. Measured on GMA 500: 4 x 4 pixels take as long
 * as 32 at the rate of a full USE, 16 vertices no longer than their share of 4096. */
#define SGX535_LOOP_N_OCC 16u
#define SGX535_LOOP_PRICE_OCC 32u

static inline uint32_t sgx535_loop_cap(uint64_t instances, uint32_t instructions)
{
    const uint64_t counted = instances > SGX535_LOOP_N_OCC ? instances : SGX535_LOOP_N_OCC;
    const uint64_t cost = counted * (instructions ? instructions : 1u);
    const uint64_t cap = SGX535_LOOP_BUDGET / cost;
    /* 0 when one round already passes the budget: the first top ends the loops */
    return cap > SGX535_LOOP_ROUNDS_MAX ? SGX535_LOOP_ROUNDS_MAX : (uint32_t)cap;
}

/* The cap of a fragment loop whose rounds are not known, over PIXELS. A band of as many rows as
 * hold SGX535_LOOP_BAND of code, a round and the STRAIGHT code outside the loops, has the budget to
 * itself; ROWS2 is the pixels of two rows. */
static inline uint32_t sgx535_loop_pixel_cap(uint64_t pixels, uint64_t rows2, uint32_t straight,
                                             uint32_t instructions)
{
    const uint64_t code = (uint64_t)straight + instructions;
    uint64_t band = rows2 && code ? SGX535_LOOP_BAND / code / rows2 * rows2 : pixels;
    band = band ? band : rows2;
    return sgx535_loop_cap(pixels < band ? pixels : band, instructions);
}

/* A round of a fragment program's loops with at most this many reads runs in every draw: its cap is
 * at least 1. The dearest such round is that of a program of local accesses alone, in both faces of
 * a polygon pair 2048 pixels wide beside vertex loops. loop_budget() in test_sgx535_fs.c works its
 * cap out: a change of a price or a limit here may need another number. */
#define SGX535_LOOP_SURE_READS 100u

/* What a round costs an instance in a job's charges, twice its time at SGX535_LOOP_RATE. Measured
 * on a GMA 500: loops of pixels run 390 million instructions a second, a read that misses the cache
 * takes as long as 60 of them, and the slowest loop of a vertex program, over an array in local
 * memory, runs 148 million. 5/2 is 2 * 477.8 / 390, 13/2 is 2 * 477.8 / 148, both rounded up. */
#define SGX535_LOOP_READ 60u
static inline uint64_t sgx535_loop_pixel_price(uint32_t instructions, uint32_t reads)
{
    return (((uint64_t)instructions + (uint64_t)SGX535_LOOP_READ * reads) * 5u + 1u) / 2u;
}
static inline uint64_t sgx535_loop_vertex_price(uint32_t instructions)
{
    return ((uint64_t)instructions * 13u + 1u) / 2u;
}
/* The most loops whose rounds the CPU can know (docs/internals/compiler/index.md#known-bounds). */
#define SGX535_LOOP_TRIPS 16u
enum sgx535_loop_compare { /* the loop ends when the counter is ... the limit */
                           SGX535_LOOP_GE,
                           SGX535_LOOP_GT,
                           SGX535_LOOP_LT,
                           SGX535_LOOP_LE
};
struct sgx535_loop_trip {
    uint8_t inner;   /* the loops directly inside it, which follow it in the array */
    uint8_t top;     /* terminator first: the last round enters no inner loop */
    uint8_t compare; /* sgx535_loop_compare */
    uint8_t value;   /* 1 + the number of the limit in the program's values, 0: LIMIT */
    float init, step, limit;
};
struct sgx535_loop_trips {
    uint8_t count; /* each loop before the loops inside it */
    bool known;
    uint8_t values;
    struct sgx535_loop_trip loop[SGX535_LOOP_TRIPS];
    struct sgx535_loop_value value[SGX535_LOOP_VALUES]; /* each behind its operands */
};

/* Past any cap: a loop that never ends, or whose counter may leave F32's exact integers. */
#define SGX535_LOOP_ENDLESS (UINT64_C(1) << 40)
static inline bool sgx535_loop_ends(uint8_t compare, double counter, double limit)
{
    return compare == SGX535_LOOP_GE   ? counter >= limit
           : compare == SGX535_LOOP_GT ? counter > limit
           : compare == SGX535_LOOP_LT ? counter < limit
                                       : counter <= limit;
}
/* The bodies loop T enters, at most, where the program's values have the ranges R. */
static inline uint64_t sgx535_loop_rounds(const struct sgx535_loop_trip *t,
                                          const struct sgx535_loop_range *r)
{
    const double x0 = t->init, s = t->step;
    const bool up = t->compare == SGX535_LOOP_GE || t->compare == SGX535_LOOP_GT;
    const double limit = !t->value ? t->limit : up ? r[t->value - 1u].hi : r[t->value - 1u].lo;
    double q;
    if (limit != limit) /* NaN: no compare ends it */
        return SGX535_LOOP_ENDLESS;
    if (sgx535_loop_ends(t->compare, x0, limit))
        return 0;
    if (up ? s <= 0 : s >= 0)
        return SGX535_LOOP_ENDLESS;
    q = (limit - x0) / s;
    if (!(q < (double)(1u << 24)))
        return SGX535_LOOP_ENDLESS;
    /* Q is rounded: the first round near it whose counter ends the loop */
    uint64_t n = q < 1.0 ? 0 : (uint64_t)q - 1u;
    while (!sgx535_loop_ends(t->compare, x0 + s * (double)n, limit))
        n++;
    const double end = x0 + s * (double)n;
    return x0 < -SGX535_LOOP_EXACT || x0 > SGX535_LOOP_EXACT || end < -SGX535_LOOP_EXACT ||
                   end > SGX535_LOOP_EXACT
               ? SGX535_LOOP_ENDLESS
               : n;
}

static inline uint64_t sgx535_loop_tops_from(const struct sgx535_loop_trips *t, uint32_t *at,
                                             const struct sgx535_loop_range *r)
{
    const struct sgx535_loop_trip *l = &t->loop[(*at)++];
    uint64_t inner = 0;
    for (uint32_t k = 0; k < l->inner && *at < t->count; k++)
        inner += sgx535_loop_tops_from(t, at, r);
    const uint64_t n = sgx535_loop_rounds(l, r);
    /* so many inner tops a round that all of them pass it, or 64 bits */
    if (n >= SGX535_LOOP_ENDLESS || inner >= SGX535_LOOP_ENDLESS / (n ? n : 1u))
        return SGX535_LOOP_ENDLESS;
    /* n tops that enter the body, their inner loops' tops, and the top that ends the loop; a
     * terminator after the inner loops may enter them in that last round too */
    const uint64_t tops = l->top ? n + 1u + n * inner : (n + 1u) * (1u + inner);
    return tops < SGX535_LOOP_ENDLESS ? tops : SGX535_LOOP_ENDLESS;
}

/* The loop tops a program with KNOWN trips passes with the uniform dwords CB (WORDS of them),
 * counted as its round counter counts them. */
static inline uint64_t sgx535_loop_tops(const struct sgx535_loop_trips *t, const uint32_t *cb,
                                        uint32_t words)
{
    struct sgx535_loop_range r[SGX535_LOOP_VALUES];
    uint64_t tops = 0;
    for (uint32_t k = 0; k < t->values; k++) {
        const struct sgx535_loop_value *v = &t->value[k];
        /* operands that V has not are the first value's, or nothing's before there is one */
        r[k] = sgx535_loop_any();
        r[k] = sgx535_loop_value(v, r[v->a], r[v->b], r[v->c], cb, words);
    }
    for (uint32_t at = 0; at < t->count && tops < SGX535_LOOP_ENDLESS;)
        tops += sgx535_loop_tops_from(t, &at, r);
    return tops < SGX535_LOOP_ENDLESS ? tops : SGX535_LOOP_ENDLESS;
}

/* The loops of one draw. */
struct sgx535_loop_draw {
    uint32_t cap;    /* the rounds its program's count ends at */
    uint32_t passes; /* the most tops an instance passes */
    uint64_t price;  /* of a pass for an instance */
    uint32_t few;    /* the instances that fewer cost as much as */
    bool known;      /* the tops are those of a known bound that ends */
    bool cut;        /* the cap ends loops of a known bound */
};
/* The charges that known loops of a fragment program may take beside vertex loops charged VERTEX,
 * 0: none. Each band runs the vertex loops again and each slice of the indices the fragment loops,
 * so the parts of V and F jobs together charge about 4 V F jobs, here near SGX535_LOOP_JOBS. */
static inline uint64_t sgx535_loop_room(uint64_t vertex)
{
    const uint64_t most = (uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB;
    const uint64_t beside = vertex ? most / 4u * SGX535_LOOP_JOB / vertex : most;
    return beside < most ? beside : most;
}
/* What an operation of INSTANCES is charged for the loops L. */
static inline uint64_t sgx535_loop_charge(const struct sgx535_loop_draw *l, uint64_t instances)
{
    return l->passes * l->price * (instances > l->few ? instances : l->few);
}
/* The loops T, with the uniform dwords CB (WORDS of them), of a draw of INSTANCES at PRICE, of
 * which FEW are the fewest that count. Loops of a known bound run whole, or as many rounds of it
 * as ROOM charges hold; the others get UNKNOWN rounds, which a known bound has at least. An
 * operation of LEAST instances, which no split makes smaller, stays within SGX535_LOOP_LEAST, or
 * half of it when BOTH programs have loops. */
static inline struct sgx535_loop_draw sgx535_loop_draw(const struct sgx535_loop_trips *t,
                                                       const uint32_t *cb, uint32_t words,
                                                       uint64_t instances, uint64_t least,
                                                       uint32_t few, uint64_t price,
                                                       uint32_t unknown, uint64_t room, bool both)
{
    struct sgx535_loop_draw l = {.passes = 1u, .price = price ? price : 1u, .few = few};
    const uint64_t tops = t->known ? sgx535_loop_tops(t, cb, words) : SGX535_LOOP_ENDLESS;
    const uint64_t whole = room / sgx535_loop_charge(&l, instances);
    uint64_t most = SGX535_LOOP_LEAST / (both ? 2u : 1u) / sgx535_loop_charge(&l, least);
    uint64_t cap = unknown;
    if (tops <= whole && tops > cap)
        cap = tops;
    else if (tops > whole && tops < SGX535_LOOP_ENDLESS && whole > cap)
        cap = whole - 1u;
    /* the round past the cap runs, too */
    most = most ? most - 1u : 0;
    l.cap = (uint32_t)(cap < most ? cap : most);
    l.known = tops < SGX535_LOOP_ENDLESS;
    l.cut = t->known && tops > l.cap;
    l.passes = tops <= l.cap ? (uint32_t)tops : l.cap + 1u;
    return l;
}
#endif
