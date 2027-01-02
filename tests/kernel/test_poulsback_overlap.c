// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The engine's overlap rules: orderings of TA passes, raster passes and 2D
 * jobs, the BANK0 words as literals, refusals, and random event sequences
 * against the invariants. */
#include "../../kernel/engine/poulsback_overlap.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;

/* The jobs that hold a DPM context: the running TA, ready TA jobs, a TA job's raster. */
static unsigned poulsback_overlap_holders(const struct poulsback_overlap *s)
{
    unsigned n = (unsigned)s->ta + s->raster_ctx;
    for (poulsback_u32 ctx = s->ready_ctx; ctx; ctx &= ctx - 1U)
        n++;
    return n;
}
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "overlap check %u line %d: %s\n", checks, __LINE__, #x);               \
        }                                                                                          \
    } while (0)

/* BANK0 words: EDM 3:0, TA 7:4, HOST 11:8, 3D 15:12, 2D 19:16. */
#define IDLE 0x000fffffu
#define TA 0x000f0f0fu          /* a TA pass (beside a raster or not): TA and 3D at slot 0 */
#define RASTER 0x000f0f0fu      /* rasters only: 3D and TA at slot 0 (HW-ADDR-007) */
#define TWOD 0x0001ff1fu        /* a 2D job alone: TA and 2D at slot 1 */
#define RASTER_TWOD 0x00010f1fu /* a 2D job beside a raster */

enum {
    A3 = POULSBACK_OVERLAP_ARRIVE3D,
    A2 = POULSBACK_OVERLAP_ARRIVE2D,
    TAF = POULSBACK_OVERLAP_TA_FINISHED,
    D3 = POULSBACK_OVERLAP_DONE3D,
    D2 = POULSBACK_OVERLAP_DONE2D,
    TAD = POULSBACK_OVERLAP_TA_DEFERRED
};
/* RO: which waiting 3D jobs are raster-only (bit i: the i-th); 0 in the TA -> 3D sequences. */
static poulsback_u32 ro;
static bool event(struct poulsback_overlap *s, int e, bool joins, struct poulsback_overlap_start *o)
{
    return poulsback_overlap_event(s, (enum poulsback_overlap_event)e, joins, ro, o);
}

/* One event that fits: what it starts (raster, TA, 2D) and the BANK0 after it. */
static unsigned want_ready_ro; /* the raster-only jobs the next step moves */
static void step(struct poulsback_overlap *s, int e, bool joins, bool raster, bool ta, bool twod,
                 poulsback_u32 bank0, int line)
{
    struct poulsback_overlap_start o;
    bool fits = event(s, e, joins, &o);
    checks++;
    if (fits)
        ro >>= o.ready_ro + o.ta;
    if (!fits || o.raster != raster || o.ta != ta || o.twod != twod ||
        o.ready_ro != want_ready_ro || poulsback_overlap_bank0(s) != bank0) {
        failures++;
        fprintf(stderr, "overlap line %d: event %d fits %d starts %d %d %d bank0 %08x\n", line, e,
                fits, o.raster, o.ta, o.twod, poulsback_overlap_bank0(s));
    }
}
#define STEP(s, e, j, r, t, d, b) step(s, e, j, r, t, d, b, __LINE__)
/* A raster-only job joins the wait (its bit after the jobs already waiting). */
#define ARRIVE_RO(s) (ro |= 1u << (s)->wait3d)
/* A step that moves N raster-only jobs into the ready slot. */
#define STEP_RO(n, s, e, j, r, t, d, b)                                                            \
    do {                                                                                           \
        want_ready_ro = (n);                                                                       \
        step(s, e, j, r, t, d, b, __LINE__);                                                       \
        want_ready_ro = 0;                                                                         \
    } while (0)

/* An event that does not fit: refused, the state unchanged. */
static void refused(struct poulsback_overlap *s, int e, int line)
{
    struct poulsback_overlap before = *s;
    struct poulsback_overlap_start o;
    checks++;
    if (event(s, e, true, &o) || memcmp(&before, s, sizeof(before))) {
        failures++;
        fprintf(stderr, "overlap line %d: event %d not refused\n", line, e);
    }
}
#define REFUSED(s, e) refused(s, e, __LINE__)

/* Raster-only jobs in the raster queue. */
static unsigned queued_ro(const struct poulsback_overlap *s)
{
    unsigned n = s->ready;
    for (poulsback_u32 c = s->ready_ctx; c; c &= c - 1u)
        n--;
    return n;
}

static unsigned rng = 1;
static unsigned next_random(void)
{
    rng = rng * 1103515245u + 12345u;
    return rng >> 16;
}

int main(void)
{
    struct poulsback_overlap s = {0};
    CHECK(poulsback_overlap_bank0(&s) == IDLE);
    CHECK(POULSBACK_OVERLAP_BANK0_IDLE == IDLE);

    /* Frames with the next TA inside the raster: frame N's raster, N+1's TA,
     * then the copy of N-1 once the TA finished (docs/internals/kernel/engine.md). */
    STEP(&s, A3, true, false, true, false, TA);
    STEP(&s, A3, true, false, false, false, TA); /* N+1 waits for the TA unit */
    STEP(&s, TAF, true, true, true, false, TA);  /* N's raster, N+1's TA beside it */
    STEP(&s, A2, true, false, false, false, TA); /* the copy waits for the TA */
    STEP(&s, A3, true, false, false, false, TA); /* N+2 waits for the TA unit */
    REFUSED(&s, A2);
    STEP(&s, TAF, true, false, false, true, RASTER_TWOD); /* N+1 ready; both contexts held */
    CHECK(s.ready == 1 && s.raster && s.wait3d == 1 && poulsback_overlap_holders(&s) == 2);
    STEP(&s, D3, true, true, false, false, RASTER_TWOD); /* N+1's raster; N+2 waits for the copy */
    STEP(&s, D2, true, false, true, false, TA);          /* then N+2's TA */
    STEP(&s, A2, true, false, false, false, TA);
    STEP(&s, TAF, true, false, false, true, RASTER_TWOD);
    STEP(&s, D2, true, false, false, false, RASTER);
    STEP(&s, D3, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);
    CHECK(!s.ta && !s.ready && !s.raster && !s.wait3d && !s.run2d && !s.wait2d);

    /* A 2D job that waited through a TA pass starts at its end, before the
     * next waiting TA: TA-first starved it behind back-to-back TA passes until
     * its job timeout. The next TA waits for the copy. */
    STEP(&s, A3, true, false, true, false, TA);
    STEP(&s, A2, true, false, false, false, TA);
    STEP(&s, A3, true, false, false, false, TA);
    STEP(&s, TAF, true, true, false, true, RASTER_TWOD);
    STEP(&s, D3, true, false, false, false, TWOD);
    STEP(&s, D2, true, false, true, false, TA);
    STEP(&s, A2, true, false, false, false, TA);
    STEP(&s, A3, true, false, false, false, TA);
    STEP(&s, TAF, true, true, false, true, RASTER_TWOD);
    STEP(&s, D2, true, false, true, false, TA); /* the next TA beside the raster */
    STEP(&s, TAF, true, false, false, false, RASTER);
    STEP(&s, D3, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);

    /* A TA that may not join (another directory, or the raster's region
     * array) waits until no job holds a context. */
    STEP(&s, A3, false, false, true, false, TA);
    STEP(&s, TAF, false, true, false, false, RASTER);
    STEP(&s, A3, false, false, false, false, RASTER);
    STEP(&s, A2, false, false, false, true, RASTER_TWOD);
    STEP(&s, D3, false, false, false, false, TWOD); /* nothing holds, but the copy runs */
    STEP(&s, D2, false, false, true, false, TA);
    STEP(&s, TAF, false, true, false, false, RASTER);
    STEP(&s, D3, false, false, false, false, IDLE);

    /* 2D alone; 3D jobs arriving during it wait, in order. */
    STEP(&s, A2, true, false, false, true, TWOD);
    STEP(&s, A3, true, false, false, false, TWOD);
    STEP(&s, A3, true, false, false, false, TWOD);
    STEP(&s, A3, true, false, false, false, TWOD);
    CHECK(s.wait3d == 3);
    STEP(&s, D2, true, false, true, false, TA);
    STEP(&s, TAF, true, true, true, false, TA);
    STEP(&s, TAF, true, false, false, false, RASTER); /* ready behind the raster */
    REFUSED(&s, TAF);
    STEP(&s, D3, true, true, true, false, TA);
    STEP(&s, TAF, true, false, false, false, RASTER);
    STEP(&s, D3, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);

    /* Refusals from idle and per phase. */
    REFUSED(&s, TAF);
    REFUSED(&s, D3);
    REFUSED(&s, D2);
    STEP(&s, A3, true, false, true, false, TA);
    REFUSED(&s, D3); /* no raster before the TA finished */
    REFUSED(&s, D2);
    STEP(&s, TAF, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);

    /* Raster-only jobs (no TA, no DPM context): in order with the TA -> 3D
     * jobs. One alone goes straight to the raster; the next queues behind it;
     * a TA job behind them starts beside their rasters (no context held), and
     * its raster comes after them; a raster-only job behind a running TA
     * waits for its end. */
    ARRIVE_RO(&s);
    STEP_RO(1, &s, A3, true, true, false, false, RASTER);
    ARRIVE_RO(&s);
    STEP_RO(1, &s, A3, true, false, false, false, RASTER); /* queued behind the raster */
    STEP(&s, A3, true, false, true, false, TA);            /* the TA beside R1, R2 queued */
    CHECK(s.ready == 1 && !s.ready_ctx && poulsback_overlap_holders(&s) == 1);
    STEP(&s, D3, true, true, false, false, TA); /* R2's raster beside the TA */
    ARRIVE_RO(&s);
    STEP(&s, A3, true, false, false, false, TA);           /* R3 behind the TA */
    STEP(&s, D3, true, false, false, false, TA);           /* R2 done; R3 still behind the TA */
    STEP_RO(1, &s, TAF, true, true, false, false, RASTER); /* the TA's raster, R3 behind it */
    CHECK(s.raster_ctx && s.ready == 1);
    STEP(&s, D3, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);
    /* A TA that may not join a queued or running raster-only raster (another
     * directory) waits until the 3D core and the queue are empty. */
    ARRIVE_RO(&s);
    STEP_RO(1, &s, A3, false, true, false, false, RASTER);
    ARRIVE_RO(&s);
    STEP_RO(1, &s, A3, false, false, false, false, RASTER);
    STEP(&s, A3, false, false, false, false, RASTER);
    STEP(&s, D3, false, true, false, false, RASTER);
    STEP(&s, D3, false, false, true, false, TA);
    STEP(&s, TAF, false, true, false, false, RASTER);
    STEP(&s, D3, false, false, false, false, IDLE);
    /* No TA in the event that moved a raster-only job (JOINS was for it); the
     * next event starts it. */
    STEP(&s, A3, true, false, true, false, TA);
    ARRIVE_RO(&s);
    STEP(&s, A3, true, false, false, false, TA);
    STEP(&s, A3, true, false, false, false, TA);
    STEP_RO(1, &s, TAF, true, true, false, false, RASTER); /* TA job's raster, R1 queued */
    STEP(&s, D3, true, true, true, false, TA);             /* R1's raster, the TA beside it */
    STEP(&s, D3, true, false, false, false, TA);
    STEP(&s, TAF, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);
    CHECK(!ro && !s.ta && !s.ready && !s.raster && !s.wait3d && !s.run2d && !s.wait2d);

    /* No TA while a TA job is queued, even one that may join: a TA job's
     * raster (its DALLOC write) never starts during a TA. T1's TA beside R1,
     * T1 queued behind R1, T2 waits; R1's end starts T1's raster, then T2's
     * TA beside it. */
    ARRIVE_RO(&s);
    STEP_RO(1, &s, A3, true, true, false, false, RASTER);
    STEP(&s, A3, true, false, true, false, TA);
    STEP(&s, TAF, true, false, false, false, RASTER);
    CHECK(s.ready == 1 && s.ready_ctx == 1u && poulsback_overlap_holders(&s) == 1);
    STEP(&s, A3, true, false, false, false, RASTER);
    STEP(&s, D3, true, true, true, false, TA);
    CHECK(s.raster_ctx && !s.ready);
    STEP(&s, TAF, true, false, false, false, RASTER);
    STEP(&s, D3, true, true, false, false, RASTER);
    STEP(&s, D3, true, false, false, false, IDLE);
    CHECK(!ro && !s.ta && !s.ready && !s.raster && !s.wait3d);

    /* A lava frame: A's TA, A's ten raster-only jobs, B's TA, B's ten, then W.
     * W's TA starts once B's raster started (no TA job queued), beside B's
     * queued raster-only rasters; at most two jobs ever hold a context. */
    {
        unsigned w_beside = 0, max_holders = 0, d3 = 0;
        STEP(&s, A3, true, false, true, false, TA); /* A.part */
        for (int i = 0; i < 10; i++) {
            ARRIVE_RO(&s);
            STEP(&s, A3, true, false, false, false, TA);
        }
        STEP(&s, A3, true, false, false, false, TA); /* B.part */
        for (int i = 0; i < 10; i++) {
            ARRIVE_RO(&s);
            STEP(&s, A3, true, false, false, false, TA);
        }
        STEP(&s, A3, true, false, false, false, TA); /* W */
        CHECK(s.wait3d == 22);
        STEP_RO(10, &s, TAF, true, true, false, false,
                RASTER);                           /* A.part's raster, A's ten queued */
        STEP(&s, D3, true, true, true, false, TA); /* A.copy's raster, B.part's TA */
        d3 = 1;
        while (s.wait3d || s.ta || s.ready || s.raster) {
            struct poulsback_overlap_start o;
            int e = s.ta && s.ready < 4 ? TAF : D3;
            bool fits = event(&s, e, true, &o);
            CHECK(fits);
            if (!fits)
                break;
            ro >>= o.ready_ro + o.ta;
            d3 += e == D3;
            if (o.ta && queued_ro(&s) + (s.raster && !s.raster_ctx) >= 10u)
                w_beside++;
            if (poulsback_overlap_holders(&s) > max_holders)
                max_holders = poulsback_overlap_holders(&s);
        }
        /* W started beside raster-only rasters, ten or more of them still to run */
        CHECK(w_beside == 1 && max_holders == 2 && d3 == 23 && !ro);
    }

    /* Admission: POULSBACK_OVERLAP_JOBS_3D jobs in the engine, then refused
     * (behind a 2D job and a TA head, all of them wait). */
    STEP(&s, A2, true, false, false, true, TWOD);
    for (int i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++) {
        if (i & 1)
            ARRIVE_RO(&s);
        STEP(&s, A3, true, false, false, false, TWOD);
    }
    CHECK(s.wait3d == POULSBACK_OVERLAP_JOBS_3D);
    REFUSED(&s, A3);
    {
        struct poulsback_overlap_start o;
        while (s.run2d || s.wait3d || s.ta || s.ready || s.raster) {
            int e = s.run2d ? D2 : s.ta ? TAF : D3;
            bool fits = event(&s, e, true, &o);
            CHECK(fits);
            if (!fits)
                break;
            ro >>= o.ready_ro + o.ta;
        }
        CHECK(!ro);
    }

    /* A TA started beside a raster is deferred (its 3D's USSE did not
     * drain): it waits again at the head, the engine's JOINS false for it while
     * a raster runs or waits; a 2D job may start beside the raster meanwhile;
     * the TA starts alone at the raster's end. TA_DEFERRED needs a running TA. */
    {
        struct poulsback_overlap d = {0};
        REFUSED(&d, TAD);
        STEP(&d, A3, true, false, true, false, TA);
        STEP(&d, TAF, true, true, false, false, RASTER);
        STEP(&d, A3, true, false, true, false, TA); /* beside the raster */
        STEP(&d, TAD, false, false, false, false, RASTER);
        CHECK(!d.ta && d.wait3d == 1 && d.raster && !d.ready && poulsback_overlap_holders(&d) == 1);
        REFUSED(&d, TAD);
        STEP(&d, A2, false, false, false, true, RASTER_TWOD);
        STEP(&d, D2, false, false, false, false, RASTER);
        STEP(&d, D3, true, false, true, false, TA); /* alone */
        CHECK(d.ta && !d.wait3d && !d.raster);
        STEP(&d, TAF, true, true, false, false, RASTER);
        STEP(&d, D3, true, false, false, false, IDLE);
    }

    /* Random sequences of events the schedulers and the GPU can produce,
     * beside an identity model: job ids in submission order through the wait,
     * the TA unit, the raster queue and the 3D core, moved as the starts say. */
    for (unsigned run = 0; run < 4000; run++) {
        struct poulsback_overlap r = {0};
        unsigned in3d = 0, next_id = 0, last_raster = 0, last_ta = 0;
        unsigned wq[POULSBACK_OVERLAP_JOBS_3D], rq[POULSBACK_OVERLAP_JOBS_3D];
        unsigned nw = 0, nr = 0, ta_id = 0, raster_id = 0;
        bool is_ro[201] = {false}; /* by id: at most one arrival per step */
        ro = 0;
        for (unsigned n = 0; n < 200; n++) {
            struct poulsback_overlap_start o;
            int e = (int)(next_random() % 5u);
            bool joins = (next_random() & 3u) != 0, id_bad = false;
            poulsback_u32 ro_before = ro;
            if (e == A3 && in3d < (unsigned)POULSBACK_OVERLAP_JOBS_3D && next_random() % 3u != 0)
                ARRIVE_RO(&r);
            /* now and then a TA is deferred instead of finishing: its job, no
             * raster-only one, heads the wait again (its RO bit 0) */
            if (e == TAF && r.ta && next_random() % 4u == 0) {
                e = TAD;
                joins = joins && !r.raster && !r.ready;
                ro <<= 1;
            }
            bool legal = e == TAD   ? r.ta
                         : e == A3  ? in3d < (unsigned)POULSBACK_OVERLAP_JOBS_3D
                         : e == A2  ? !r.wait2d && !r.run2d
                         : e == TAF ? r.ta
                         : e == D3  ? r.raster
                                    : r.run2d;
            struct poulsback_overlap before = r;
            bool fits = event(&r, e, joins, &o);
            int held;
            if (fits != legal) {
                CHECK(fits == legal);
                break;
            }
            if (!fits) {
                CHECK(!memcmp(&before, &r, sizeof(r)) && ro == ro_before);
                continue;
            }
            /* the identity model: the event, then the starts in order */
            if (e == A3) {
                wq[nw++] = ++next_id;
                is_ro[next_id] = ro != ro_before; /* ARRIVE_RO set its bit */
            } else if (e == TAF) {
                rq[nr++] = ta_id;
                ta_id = 0;
            } else if (e == D3) {
                raster_id = 0;
            } else if (e == TAD) {
                memmove(wq + 1, wq, nw++ * sizeof(*wq));
                wq[0] = ta_id;
                last_ta = ta_id - 1u; /* it starts again, still in order */
                ta_id = 0;
            }
            for (unsigned k = 0; k < o.ready_ro; k++) {
                id_bad |= !nw || !is_ro[wq[0]];
                rq[nr++] = wq[0];
                memmove(wq, wq + 1, --nw * sizeof(*wq));
            }
            if (o.raster) {
                /* rasters in submission order; beside a running TA (not one
                 * this event starts after it) only a raster-only one, queued
                 * before that TA started (its USE cache invalidate covers it) */
                id_bad |= !nr || raster_id || rq[0] <= last_raster ||
                          (before.ta && e != TAF && !is_ro[rq[0]]) || (ta_id && rq[0] >= ta_id);
                raster_id = last_raster = rq[0];
                memmove(rq, rq + 1, --nr * sizeof(*rq));
            }
            if (o.ta) {
                id_bad |= !nw || ta_id || is_ro[wq[0]] || wq[0] <= last_ta;
                ta_id = last_ta = wq[0];
                memmove(wq, wq + 1, --nw * sizeof(*wq));
            }
            /* the counts agree with the model, and RO with its wait */
            id_bad |= nw != r.wait3d || nr != r.ready || !!ta_id != r.ta ||
                      !!raster_id != r.raster || (raster_id && r.raster_ctx == is_ro[raster_id]);
            for (unsigned k = 0; k < nr; k++)
                id_bad |= !(r.ready_ctx >> k & 1u) != is_ro[rq[k]];
            for (unsigned k = 0; k < nw && k < 32u; k++)
                id_bad |= !((ro >> (o.ready_ro + o.ta)) >> k & 1u) != !is_ro[wq[k]];
            ro >>= o.ready_ro + o.ta;
            in3d += e == A3;
            in3d -= e == D3;
            held = r.ready || r.raster;
            checks++;
            /* The model's order and roles; no TA job queued during a TA pass;
             * never a TA pass beside a 2D job; at most two context holders; a
             * queued job only behind a raster; context bits only for queued
             * jobs; a waiting 2D job only behind a TA; a waiting raster-only
             * head only behind a TA; a waiting TA head only behind what blocks
             * it (or a raster-only job that moved in the same event); no TA
             * start in that event; a waiting 2D job starts at the TA's end;
             * starts as the state says; BANK0 by the formula. */
            if (id_bad || (r.ta && r.ready_ctx) || (r.ta && r.run2d) ||
                poulsback_overlap_holders(&r) > 2 || (r.ready && !r.raster) ||
                (r.ready < 32 && (r.ready_ctx >> r.ready)) || (r.raster_ctx && !r.raster) ||
                (r.wait2d && !r.ta) || (e == TAF && before.wait2d && !o.twod) ||
                (r.wait3d && (ro & 1u) && !r.ta) ||
                (r.wait3d && !(ro & 1u) && !o.ready_ro && !r.ta && !r.run2d && !r.ready_ctx &&
                 ((!r.raster && !r.ready) || joins)) ||
                (o.ta && o.ready_ro) || (o.ta && o.twod) || (o.ta && !r.ta) ||
                (o.twod && !r.run2d) || (o.raster && !r.raster) ||
                (unsigned)(r.wait3d + r.ta + r.ready + r.raster) != in3d ||
                poulsback_overlap_bank0(&r) != (r.run2d ? (r.ta || held ? RASTER_TWOD : TWOD)
                                                : r.ta  ? TA
                                                : held  ? RASTER
                                                        : IDLE)) {
                failures++;
                fprintf(stderr,
                        "overlap random run %u step %u event %d: ta %d ready %u raster %d "
                        "run2d %d wait3d %u wait2d %d bank0 %08x\n",
                        run, n, e, r.ta, r.ready, r.raster, r.run2d, r.wait3d, r.wait2d,
                        poulsback_overlap_bank0(&r));
                break;
            }
        }
    }

    printf("overlap: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
