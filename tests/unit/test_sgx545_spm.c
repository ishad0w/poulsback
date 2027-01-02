// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's register programs for a scene that runs out of memory (src/raster/sgx545/sgx545_spm.c): each
 * whole program for both contexts, the depth word of every render, and the refusals. CPU only. */
#include "sgx545_engine.h"
#include "sgx545_spm.h"
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
        }                                                                                          \
    } while (0)

#define W(o, v) {SGX535_ENGINE121_WRITE, o, v, 0}
#define ACK(status, ack, m)                                                                        \
    {SGX535_ENGINE121_WAIT_SET, status, m, m}, W(ack, m),                                          \
    {                                                                                              \
        SGX535_ENGINE121_WAIT_CLEAR, status, 0, m                                                  \
    }
#define EVENT(m) ACK(0x12c, 0x134, m)
#define SET(o, v) {SGX535_SPM_SET_BITS, o, v, 0}
#define CLR(o, v) {SGX535_SPM_CLEAR_BITS, o, v, 0}
#define PAUSE {SGX535_SPM_PAUSE, 0xa74, 1, 0}
#define RELOAD {SGX535_SPM_RELOAD, 0x684, 1, 0}

#define TABLE 0x4c033000u
#define SCENE 0x4c000000u

static struct sgx535_spm_program program;

static void same(const struct sgx535_engine121_action *want, size_t n, int line)
{
    size_t i;

    checks++;
    for (i = 0; i < n && i < program.count; i++) {
        const struct sgx535_engine121_action *a = &program.actions[i];

        if (a->kind != want[i].kind || a->offset != want[i].offset || a->value != want[i].value ||
            a->mask != want[i].mask)
            break;
    }
    if (i == n && program.count == n)
        return;
    failures++;
    fprintf(stderr, "FAIL line %d: action %zu of %u, %zu wanted: %u %03x %08x\n", line, i,
            program.count, n, program.actions[i].kind, program.actions[i].offset,
            program.actions[i].value);
}
#define SAME(want) same(want, sizeof(want) / sizeof(want[0]), __LINE__)

static void test_raise(void)
{
    static const struct sgx535_engine121_action up[] = {
        PAUSE,  SET(0x218, 0x500000), W(0x624, 8190), W(0x628, 0x10000 | 8189),
        RELOAD, CLR(0xa74, 1),
    };

    CHECK(!sgx545_spm_raise_build(8188, &program));
    SAME(up);
    CHECK(sgx545_spm_raise_build(0xfffe, &program) == SGX535_ENGINE121_RANGE);
    CHECK(sgx545_spm_raise_build(8188, NULL) == SGX535_ENGINE121_INVALID);
    SAME(up);
}

/* The global list's limit down and back, sgx_spm's. */
static void test_global(void)
{
    static const struct sgx535_engine121_action down[] = {PAUSE, W(0x628, 0x10000 | 549), RELOAD,
                                                          CLR(0xa74, 1)};
    static const struct sgx535_engine121_action back[] = {PAUSE, W(0x628, 0x10000 | 8188), RELOAD};

    CHECK(!sgx535_spm_global_build(0x10000 | 549, 1, &program));
    SAME(down);
    CHECK(!sgx535_spm_global_build(0x10000 | 8188, 0, &program));
    SAME(back);
    CHECK(sgx535_spm_global_build(549, 1, NULL) == SGX535_ENGINE121_INVALID);
}

#define HANDOFF(id, own, other)                                                                    \
    W(0x630, id), W(own, TABLE), CLR(0xc74, 0x200), W(0x694, 1), EVENT(0x10), W(0x694, 2),         \
        EVENT(0x40), W(0x630, (id) ^ 1u), W(other, TABLE), W(0x694, 4), EVENT(0x20), W(0x630, id), \
        W(0x65c, 0)

static void test_handoff(void)
{
    static const struct sgx535_engine121_action first[] = {HANDOFF(2, 0x62c, 0x674), W(0x658, 1)};
    static const struct sgx535_engine121_action second[] = {HANDOFF(5, 0x674, 0x62c), W(0x658, 1)};
    static const struct sgx535_engine121_action whole[] = {HANDOFF(2, 0x62c, 0x674)};

    CHECK(!sgx545_spm_handoff_build(2, 0, TABLE, 1, &program));
    SAME(first);
    CHECK(!sgx545_spm_handoff_build(7, 1, TABLE, 1, &program));
    SAME(second);
    CHECK(!sgx545_spm_handoff_build(0, 0, TABLE, 0, &program));
    SAME(whole);
    CHECK(sgx545_spm_handoff_build(4, 0, TABLE, 1, &program) == SGX535_ENGINE121_STALE &&
          sgx545_spm_handoff_build(4, 1, TABLE, 1, &program) == SGX535_ENGINE121_STALE &&
          sgx545_spm_handoff_build(0, 2, TABLE, 1, &program) == SGX535_ENGINE121_INVALID &&
          sgx545_spm_handoff_build(0, 0, 0, 1, &program) == SGX535_ENGINE121_INVALID &&
          sgx545_spm_handoff_build(0, 0, TABLE + 8, 1, &program) == SGX535_ENGINE121_ALIGNMENT);
    SAME(whole);
}

static void test_lower(void)
{
    static const struct sgx535_engine121_action down[] = {
        PAUSE, W(0x624, 8188), W(0x628, 0x10000 | 8188), RELOAD, CLR(0xa74, 1),
    };

    CHECK(!sgx545_spm_lower_build(8188, &program));
    SAME(down);
    CHECK(sgx545_spm_lower_build(0x10000, &program) == SGX535_ENGINE121_RANGE &&
          sgx545_spm_lower_build(8188, NULL) == SGX535_ENGINE121_INVALID);
    SAME(down);
}

/* A 1280 x 800 scene in its second region array. */
static const struct sgx535_engine121_scene_binding scene = {.storage = 1,
                                                            .gpu_va_bytes = SCENE,
                                                            .allocation_bytes = 0x100000,
                                                            .width = 1280,
                                                            .height = 800,
                                                            .region_array = 1};
#define BACKGROUND 0x08012340u
#define CONTINUATION 0x08045670u

static struct sgx535_engine121_action client[] = {
    W(0x480, 0),         W(0x484, 0x1000000), W(0x488, 0x2000000),  W(0x48c, 0x3000000),
    W(0x490, 0x4000000), W(0x414, 0xf0000),   W(0x4c4, BACKGROUND),
};

static const struct sgx535_engine121_action *find(uint32_t offset)
{
    const struct sgx535_engine121_action *found = NULL;
    uint32_t i;

    for (i = 0; i < program.count; i++)
        if (program.actions[i].kind == SGX535_ENGINE121_WRITE &&
            program.actions[i].offset == offset)
            found = &program.actions[i];
    return found;
}
static uint32_t value(uint32_t offset)
{
    const struct sgx535_engine121_action *a = find(offset);

    CHECK(a != NULL);
    return a ? a->value : 0;
}

static void test_render(void)
{
    enum { D = SGX535_SPM_DEPTH, S = SGX535_SPM_STENCIL };
    enum {
        PARTIAL = SGX535_SPM_RENDER_PARTIAL,
        FULL = SGX535_SPM_RENDER_WHOLE,
        FINAL = SGX535_SPM_RENDER_FINAL
    };
    static const struct {
        uint32_t kind, planes, done, word, want;
    } rows[] = {
        {PARTIAL, 0, 0, 0, 0},
        {PARTIAL, 0, 1, 0, 0},
        {FINAL, 0, 1, 0, 0},
        {FULL, 0, 0, 0, 0},
        {PARTIAL, D, 0, 0x138, 0xc413c},
        {PARTIAL, D, 1, 0x138, 0xcc13e},
        {PARTIAL, D | S, 0, 0x138, 0xe613c},
        {PARTIAL, D | S, 2, 0x138, 0xee13e},
        {PARTIAL, S, 0, 0x138, 0x2213c},
        {PARTIAL, S, 1, 0x138, 0x2213e},
        {FINAL, D, 1, 0x138, 0xc13a},
        {FINAL, D | S, 3, 0x138, 0xe13a},
        {FULL, D | S, 0, 0x138, 0x138},
        {FULL, D | S, 1, 0x138, 0xe13a},
        /* a load after a store has the store's tiles */
        {PARTIAL, D, 0, 0x1138, 0xc513c},
        {PARTIAL, D, 1, 0x1138, 0xcc13e},
        {PARTIAL, D, 1, 0x10138, 0xdd13e},
    };
    struct sgx535_spm_render r = {.client = client,
                                  .client_count = sizeof(client) / sizeof(client[0]),
                                  .scene = &scene,
                                  .continuation = CONTINUATION};
    struct sgx535_engine121_raster arrays;
    struct sgx535_spm_program before;
    size_t i;

    CHECK(!sgx535_engine121_regions(sgx545_engine_scene_build, &scene, &arrays));
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const int split = rows[i].kind != FINAL;

        r.kind = rows[i].kind;
        r.planes = rows[i].planes;
        r.done = rows[i].done;
        client[0].value = rows[i].word;
        CHECK(!sgx545_spm_render_build(&r, &program));
        if (value(0x480) != rows[i].want)
            fprintf(stderr, "row %zu: %08x\n", i, value(0x480));
        CHECK(value(0x480) == rows[i].want);
        CHECK(value(0x484) == (r.done && (r.planes & D) ? 0x2000000u : 0x1000000u) &&
              value(0x488) == 0x2000000u);
        CHECK(value(0x48c) == (r.done && (r.planes & S) ? 0x4000000u : 0x3000000u) &&
              value(0x490) == 0x4000000u);
        CHECK(value(0x414) == (r.kind == PARTIAL ? 0xf0100u : 0xf0000u));
        CHECK(value(0x4c4) == (r.done ? CONTINUATION : BACKGROUND));
        CHECK(value(0x408) == arrays.regions &&
              value(0x50c) == (split ? arrays.regions : arrays.next_regions));
        /* the handoff's word stays in a split */
        CHECK((find(0x658) == NULL) == split && value(0x63c) == 3 &&
              program.actions[program.count - 1].offset == 0x428);
    }

    before = program;
#define REFUSED(change, error)                                                                     \
    do {                                                                                           \
        struct sgx535_spm_render good = r;                                                         \
        change;                                                                                    \
        CHECK(sgx545_spm_render_build(&r, &program) == SGX535_ENGINE121_##error);                  \
        CHECK(!memcmp(&before, &program, sizeof(program)));                                        \
        r = good;                                                                                  \
    } while (0)
    REFUSED(r.kind = 0, INVALID);
    REFUSED(r.kind = 4, INVALID);
    REFUSED((r.kind = FINAL, r.done = 0), INVALID);
    REFUSED(r.planes = 4, INVALID);
    REFUSED(r.client = NULL, INVALID);
    REFUSED(r.scene = NULL, INVALID);
    REFUSED(r.mask.on = 1, UNSUPPORTED);
    REFUSED(r.client_count = SGX535_SPM_ACTIONS - SGX545_ENGINE_RASTER_ACTIONS, NO_SPACE);
    client[0].value = 0x200000;
    REFUSED((void)0, UNSUPPORTED);
    client[0] = (struct sgx535_engine121_action)SET(0x480, 0);
    REFUSED((void)0, INVALID);
}

int main(void)
{
    test_raise();
    test_global();
    test_handoff();
    test_lower();
    test_render();
    printf("sgx545 spm: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
