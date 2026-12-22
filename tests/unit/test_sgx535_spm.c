// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Partial-render register programs (docs/re/findings/partial-render.md): exact action lists for a
 * 300x300 scene
 * with depth and stencil, depth only and no planes, first and later partial
 * renders, DPM contexts 0 and 1, and the refusals. CPU construction only. */
#include "sgx535_spm.h"
#include "sgx535_zls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define W(o, v) {SGX535_ENGINE121_WRITE, (o), (v), 0}
#define WS(o, m) {SGX535_ENGINE121_WAIT_SET, (o), (m), (m)}
#define WC(o, m) {SGX535_ENGINE121_WAIT_CLEAR, (o), 0, (m)}
#define RB(o) {SGX535_ENGINE121_READBACK, (o), 0, 0}
#define SET(o, v) {SGX535_SPM_SET_BITS, (o), (v), 0}
#define CLR(o, v) {SGX535_SPM_CLEAR_BITS, (o), (v), 0}
#define PAUSE {SGX535_SPM_PAUSE, 0xa74, 1, 0}
#define RELOAD {SGX535_SPM_RELOAD, 0x684, 1, 0}
#define ACK(m) WS(0x12c, m), W(0x134, m), WC(0x12c, m)

/* The 300x300 scene at GPU 0x00100000: region array 0 at +0x1000, the state
 * table at +0x2b50 (words[10]). */
#define SCENE UINT32_C(0x00100000)
#define STATE_TABLE (SCENE + 0x2b50u)
static const struct sgx535_engine121_scene_binding scene = {1, SCENE, 0x5000, 300, 300, 0, 0, 0};

/* The job's raster writes as SUBMIT passes them: D24S8 kept after the render
 * (ZLSCTL extent 19, format 1, store bits), the planes in one BO, IPFMISC and
 * the background object. */
#define DEPTH_BO UINT32_C(0x02000000)
static const struct sgx535_engine121_action client[] = {
    W(0x480, 0x004513d0), W(0x484, DEPTH_BO),   W(0x488, DEPTH_BO),   W(0x48c, DEPTH_BO),
    W(0x490, DEPTH_BO),   W(0x414, 0x000f0000), W(0x4c4, 0x08012340),
};
#define CLIENT                                                                                     \
    W(0x480, 0x004513d0), W(0x484, DEPTH_BO), W(0x488, DEPTH_BO), W(0x48c, DEPTH_BO),              \
        W(0x490, DEPTH_BO), W(0x414, 0x000f0000), W(0x4c4, 0x08012340)
#define CLIENT_COUNT (sizeof(client) / sizeof(client[0]))
#define CONTINUATION UINT32_C(0x08045670)

/* The dummy stencil pair 1 MiB in: two 256 KiB buffers. */
#define DUMMY_BASE UINT32_C(0x00f00000)
static const struct sgx535_spm_dummy dummy = {DUMMY_BASE, DUMMY_BASE + 0x40000,
                                              DUMMY_BASE + 0x80000};
#define DUMMY_PAIR W(0xcb0, DUMMY_BASE), W(0x48c, 0x80040000), W(0x490, 0x80080000), W(0x480, 0x82)

/* engine121's raster tail for the scene; a partial or whole-scene render has
 * it without the 0x65c and 0x658 writes. */
#define CACHES                                                                                     \
    W(0xad4, 1), WS(0x138, 0x44), W(0x140, 0x44), WC(0x138, 0x44), W(0xae0, 1), WS(0x138, 1),      \
        W(0x140, 1), WC(0x138, 1), W(0x804, 0x1000ffff), ACK(0x04000000), W(0x43c, 1),             \
        W(0xa08, 1), RB(0xa08), W(0x428, 1)
#define TAIL_SPM W(0x63c, 3), W(0x408, SCENE + 0x1000), CACHES
#define TAIL_FULL W(0x65c, 0), W(0x63c, 3), W(0x658, 0), W(0x408, SCENE + 0x1000), CACHES

static void same(const struct sgx535_spm_program *p, const struct sgx535_engine121_action *e,
                 size_t n, int line)
{
    size_t i;
    ++checks;
    if (p->count != n) {
        fprintf(stderr, "FAIL line %d: %u actions, expected %zu\n", line, p->count, n);
        exit(1);
    }
    for (i = 0; i < n; i++) {
        const struct sgx535_engine121_action *a = &p->actions[i];
        if (a->kind != e[i].kind || a->offset != e[i].offset || a->value != e[i].value ||
            a->mask != e[i].mask) {
            fprintf(stderr,
                    "FAIL line %d: action %zu is %u %03x %08x %08x, expected %u %03x %08x %08x\n",
                    line, i, a->kind, a->offset, a->value, a->mask, e[i].kind, e[i].offset,
                    e[i].value, e[i].mask);
            exit(1);
        }
    }
}
#define SAME(p, e) same(p, e, sizeof(e) / sizeof(e[0]), __LINE__)

static struct sgx535_spm_program program;

static void te_step_and_abort(void)
{
    static const struct sgx535_engine121_action t[] = {
        PAUSE,  W(0x24c, 1), ACK(0x00100000), W(0x624, 7716), SET(0x218, 0x00400000),
        RELOAD, W(0x69c, 1),
    };
    static const struct sgx535_engine121_action a[] = {
        W(0x24c, 1),
        ACK(0x00100000),
        W(0x69c, 4),
        SET(0xa74, 1),
    };
    CHECK(sgx535_spm_te_step_build(7715, 8188, &program) == SGX535_ENGINE121_OK);
    SAME(&program, t);
    CHECK(sgx535_spm_te_step_build(8187, 8188, &program) == SGX535_ENGINE121_OK);
    CHECK(program.actions[5].value == 8188);
    /* The engine's steps from the base N - 477 up to N - 2 (SPM 0x07f0-0x0808,
     * one page each), the program's checked bound while its 2-page deadlock
     * reserve is unused: 475 steps, the next refused. */
    for (uint32_t zls = 8192 - 477; zls < 8190; zls++) {
        CHECK(sgx535_spm_te_step_build(zls, 8190, &program) == SGX535_ENGINE121_OK);
        CHECK(program.actions[5].value == zls + 1);
    }
    CHECK(sgx535_spm_te_step_build(8190, 8190, &program) == SGX535_ENGINE121_RANGE);
    CHECK(sgx535_spm_abort_build(&program) == SGX535_ENGINE121_OK);
    SAME(&program, a);
}

/* B for context 0 (EMGD's 0x630 values 0x2 and 0x3) and 1 (0x5 and 0x4), with
 * PARTIAL_RENDER first, and without it for the whole-scene render. */
static void handoff(void)
{
#define HANDOFF(id)                                                                                \
    W(0x630, id), W(0x62c, STATE_TABLE), CLR(0xc74, 0x200), W(0x694, 1), ACK(0x10), W(0x694, 2),   \
        ACK(0x40), W(0x630, (id) ^ 1u), W(0x694, 4), ACK(0x20), W(0x630, id), W(0x65c, 0)
    static const struct sgx535_engine121_action c0[] = {W(0x658, 1), HANDOFF(0x2u)};
    static const struct sgx535_engine121_action c1[] = {W(0x658, 1), HANDOFF(0x5u)};
    static const struct sgx535_engine121_action whole[] = {HANDOFF(0x5u)};
    /* At the TA: ALLOC and LS on c, DALLOC on whatever the last raster freed. */
    CHECK(sgx535_spm_handoff_build(0x2, 0, STATE_TABLE, 1, &program) == SGX535_ENGINE121_OK);
    SAME(&program, c0);
    CHECK(sgx535_spm_handoff_build(0x0, 0, STATE_TABLE, 1, &program) == SGX535_ENGINE121_OK);
    SAME(&program, c0);
    CHECK(sgx535_spm_handoff_build(0x5, 1, STATE_TABLE, 1, &program) == SGX535_ENGINE121_OK);
    SAME(&program, c1);
    CHECK(sgx535_spm_handoff_build(0x7, 1, STATE_TABLE, 0, &program) == SGX535_ENGINE121_OK);
    SAME(&program, whole);
    CHECK(SGX535_SPM_HANDOFF_DPM_ID(UINT32_C(0x7), 1u) == 0x5u);
#undef HANDOFF
}

static struct sgx535_spm_render render(uint32_t kind, uint32_t planes, uint32_t done)
{
    struct sgx535_spm_render r = {kind, client,       CLIENT_COUNT, &scene, planes,
                                  done, CONTINUATION, dummy,        {0}};
    return r;
}

static void build(uint32_t kind, uint32_t planes, uint32_t done)
{
    struct sgx535_spm_render r = render(kind, planes, done);
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
}

/* C: the job's writes, the plane bits (LOADMASK from the second partial render
 * on), PROCESSEMPTY, the continuation from the second on, the tail. */
static void partial(void)
{
    static const struct sgx535_engine121_action ds_first[] = {CLIENT, SET(0x480, 0x004000d6),
                                                              SET(0x414, 0x100), TAIL_SPM};
    static const struct sgx535_engine121_action ds_later[] = {
        CLIENT, SET(0x480, 0x006000d6), SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_SPM};
    static const struct sgx535_engine121_action d_first[] = {CLIENT, SET(0x480, 0x00400054),
                                                             SET(0x414, 0x100), TAIL_SPM};
    static const struct sgx535_engine121_action d_later[] = {
        CLIENT, SET(0x480, 0x00600054), SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_SPM};
    static const struct sgx535_engine121_action none_first[] = {CLIENT, DUMMY_PAIR,
                                                                SET(0x414, 0x100), TAIL_SPM};
    static const struct sgx535_engine121_action none_later[] = {
        CLIENT, DUMMY_PAIR, SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_SPM};
    static const struct sgx535_engine121_action stencil[] = {CLIENT, SET(0x480, 0x82),
                                                             SET(0x414, 0x100), TAIL_SPM};
    const uint32_t ds = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    build(SGX535_SPM_RENDER_PARTIAL, ds, 0);
    SAME(&program, ds_first);
    build(SGX535_SPM_RENDER_PARTIAL, ds, 1);
    SAME(&program, ds_later);
    build(SGX535_SPM_RENDER_PARTIAL, ds, 3);
    SAME(&program, ds_later);
    build(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 0);
    SAME(&program, d_first);
    build(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 1);
    SAME(&program, d_later);
    build(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    SAME(&program, none_first);
    build(SGX535_SPM_RENDER_PARTIAL, 0, 2);
    SAME(&program, none_later);
    build(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_STENCIL, 0);
    SAME(&program, stencil);
    /* Route E's render changes the planes as a partial render does. */
    build(SGX535_SPM_RENDER_WHOLE, ds, 0);
    SAME(&program, ds_first);
    build(SGX535_SPM_RENDER_WHOLE, ds, 2);
    SAME(&program, ds_later);
}

/* F: load what the partial renders stored, the job's store bits kept. */
static void final(void)
{
    static const struct sgx535_engine121_action ds[] = {
        CLIENT, SET(0x480, 0x00200006), SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_FULL};
    static const struct sgx535_engine121_action d[] = {
        CLIENT, SET(0x480, 0x00200004), SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_FULL};
    static const struct sgx535_engine121_action none[] = {CLIENT, DUMMY_PAIR, SET(0x414, 0x100),
                                                          W(0x4c4, CONTINUATION), TAIL_FULL};
    static const struct sgx535_engine121_action own_background[] = {CLIENT, SET(0x480, 0x00200004),
                                                                    SET(0x414, 0x100), TAIL_FULL};
    struct sgx535_spm_render r = render(SGX535_SPM_RENDER_FINAL, SGX535_SPM_DEPTH, 1);
    build(SGX535_SPM_RENDER_FINAL, SGX535_SPM_DEPTH | SGX535_SPM_STENCIL, 1);
    SAME(&program, ds);
    build(SGX535_SPM_RENDER_FINAL, SGX535_SPM_DEPTH, 4);
    SAME(&program, d);
    build(SGX535_SPM_RENDER_FINAL, 0, 1);
    SAME(&program, none);
    r.continuation = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, own_background);
}

/* A job whose own ZLSCTL stores nothing (an EGL swap's discarded window depth): its planes come
 * from the store format, so its partial renders store and reload them; its final render keeps the
 * job's bits, loads and stores nothing. */
static void nostore(void)
{
    static const struct sgx535_engine121_action own[] = {
        W(0x480, 0x00051300), W(0x484, DEPTH_BO),   W(0x488, DEPTH_BO),   W(0x48c, DEPTH_BO),
        W(0x490, DEPTH_BO),   W(0x414, 0x000f0000), W(0x4c4, 0x08012340),
    };
    const uint32_t ds = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    for (uint32_t done = 0; done < 3; done++) {
        const uint32_t kind = done == 2 ? SGX535_SPM_RENDER_FINAL : SGX535_SPM_RENDER_PARTIAL;
        struct sgx535_spm_render r = render(kind, ds, done);
        uint32_t zls = 0;
        r.client = own;
        CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
        for (uint32_t i = 0; i < program.count; i++)
            if (program.actions[i].offset == 0x480)
                zls |= program.actions[i].value;
        /* the partial renders store both planes, the final stores none */
        CHECK((zls & SGX535_ZLS_STORE) ==
              (kind == SGX535_SPM_RENDER_FINAL ? 0u : SGX535_ZLS_STORE));
        /* every render after the first loads both */
        CHECK(!done || (zls & (SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_STENCIL_LOAD)) ==
                           (SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_STENCIL_LOAD));
    }
}

/* A render after the job's first reloads what the scene stored: a split chain's first job loads
 * the previous job's depth (D24S8, base A) and stores F32Z into a scratch (base S), so its later
 * partial renders and the final render load S in F32Z. */
static void reload(void)
{
#define A_BO UINT32_C(0x02000000)
#define S_BO UINT32_C(0x03000000)
#define S_STENCIL UINT32_C(0x03100000)
#define MIXED(zls)                                                                                 \
    W(0x480, zls), W(0x484, A_BO), W(0x488, S_BO), W(0x48c, A_BO), W(0x490, S_STENCIL),            \
        W(0x414, 0x000f0000), W(0x4c4, 0x08012340)
    static const struct sgx535_engine121_action mixed[] = {MIXED(0x00410fd0)};
    static const struct sgx535_engine121_action first[] = {
        MIXED(0x00410fd0), SET(0x480, 0x004000d6), SET(0x414, 0x100), TAIL_SPM};
    static const struct sgx535_engine121_action later[] = {W(0x480, 0x00400fd0),
                                                           W(0x484, S_BO),
                                                           W(0x488, S_BO),
                                                           W(0x48c, S_STENCIL),
                                                           W(0x490, S_STENCIL),
                                                           W(0x414, 0x000f0000),
                                                           W(0x4c4, 0x08012340),
                                                           SET(0x480, 0x006000d6),
                                                           SET(0x414, 0x100),
                                                           W(0x4c4, CONTINUATION),
                                                           TAIL_SPM};
    static const struct sgx535_engine121_action last[] = {W(0x480, 0x00400fd0),
                                                          W(0x484, S_BO),
                                                          W(0x488, S_BO),
                                                          W(0x48c, S_STENCIL),
                                                          W(0x490, S_STENCIL),
                                                          W(0x414, 0x000f0000),
                                                          W(0x4c4, 0x08012340),
                                                          SET(0x480, 0x00200006),
                                                          SET(0x414, 0x100),
                                                          W(0x4c4, CONTINUATION),
                                                          TAIL_FULL};
    /* Depth only: the stencil bases the job does not write stay. */
    static const struct sgx535_engine121_action no_stencil[] = {
        W(0x480, 0x00410f50), W(0x484, A_BO), W(0x488, S_BO), W(0x414, 0x000f0000)};
    static const struct sgx535_engine121_action no_stencil_later[] = {
        W(0x480, 0x00400f50),   W(0x484, S_BO),    W(0x488, S_BO),         W(0x414, 0x000f0000),
        SET(0x480, 0x00600054), SET(0x414, 0x100), W(0x4c4, CONTINUATION), TAIL_SPM};
    /* A stencil load base without a stencil store base has nothing to follow either. */
    static const struct sgx535_engine121_action no_stencil_store[] = {
        W(0x480, 0x00410fd0), W(0x484, A_BO), W(0x488, S_BO), W(0x48c, A_BO), W(0x414, 0x000f0000)};
    static const struct sgx535_engine121_action no_stencil_store_later[] = {
        W(0x480, 0x00400fd0), W(0x484, S_BO),         W(0x488, S_BO),
        W(0x48c, A_BO),       W(0x414, 0x000f0000),   SET(0x480, 0x006000d6),
        SET(0x414, 0x100),    W(0x4c4, CONTINUATION), TAIL_SPM};
    /* A 0x484 write without a 0x488 write has nothing to follow. */
    static const struct sgx535_engine121_action no_store[] = {W(0x480, 0x00410f50), W(0x484, A_BO),
                                                              W(0x414, 0x000f0000)};
    static const struct sgx535_engine121_action no_store_later[] = {W(0x480, 0x00400f50),
                                                                    W(0x484, A_BO),
                                                                    W(0x414, 0x000f0000),
                                                                    SET(0x480, 0x00600054),
                                                                    SET(0x414, 0x100),
                                                                    W(0x4c4, CONTINUATION),
                                                                    TAIL_SPM};
    struct sgx535_spm_render r = {SGX535_SPM_RENDER_PARTIAL,
                                  mixed,
                                  sizeof(mixed) / sizeof(mixed[0]),
                                  &scene,
                                  SGX535_SPM_DEPTH | SGX535_SPM_STENCIL,
                                  0,
                                  CONTINUATION,
                                  dummy,
                                  {0}};
    /* The job's first partial render loads as the job asked. */
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, first);
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, later);
    r.done = 5;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, later);
    r.kind = SGX535_SPM_RENDER_FINAL;
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, last);
    /* A client without a 0x488 or 0x490 write keeps its 0x484 and 0x48c. */
    r.kind = SGX535_SPM_RENDER_PARTIAL;
    r.client = no_stencil;
    r.client_count = sizeof(no_stencil) / sizeof(no_stencil[0]);
    r.planes = SGX535_SPM_DEPTH;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, no_stencil_later);
    r.client = no_store;
    r.client_count = sizeof(no_store) / sizeof(no_store[0]);
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, no_store_later);
    r.client = no_stencil_store;
    r.client_count = sizeof(no_stencil_store) / sizeof(no_stencil_store[0]);
    r.planes = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, no_stencil_store_later);
    /* The whole-scene render after partial renders reloads the same way (done > 0). */
    r.kind = SGX535_SPM_RENDER_WHOLE;
    r.client = mixed;
    r.client_count = sizeof(mixed) / sizeof(mixed[0]);
    r.done = 2;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, later);
    r.kind = SGX535_SPM_RENDER_PARTIAL;
    /* A store format 3 would become a load format 3, which is refused on the client's words: a
     * reload of it is refused, the job's first render and the dummy pair are not. */
    struct sgx535_engine121_action dpm_store[sizeof(mixed) / sizeof(mixed[0])];
    memcpy(dpm_store, mixed, sizeof(dpm_store));
    dpm_store[0].value = 0x004c0fd0; /* load F32Z, store format 3 */
    r.client = dpm_store;
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_UNSUPPORTED);
    r.planes = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    r.planes = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    r.done = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    r.done = 2;
    r.client = mixed;
    /* The dummy pair (no planes) is not a reload. */
    r.client = mixed;
    r.client_count = sizeof(mixed) / sizeof(mixed[0]);
    r.planes = 0;
    r.done = 2;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    CHECK(program.actions[0].value == 0x00410fd0u && program.actions[1].value == A_BO &&
          program.actions[3].value == A_BO);
#undef MIXED
#undef A_BO
#undef S_BO
#undef S_STENCIL
}

static void end_and_ta_end(void)
{
#define END W(0x698, 2), W(0x658, 0), ACK(0x200), W(0x65c, 0)
    static const struct sgx535_engine121_action restart[] = {CLR(0xa74, 1), END, W(0x69c, 1)};
    static const struct sgx535_engine121_action after_steps[] = {
        W(0x624, 7715), RELOAD, W(0x218, 0x00000003), CLR(0xa74, 1), END, W(0x69c, 1)};
    static const struct sgx535_engine121_action whole[] = {
        CLR(0xa74, 1), END, W(0x694, 2), W(0x698, 2), W(0x24c, 1), ACK(0x00100240)};
    static const struct sgx535_engine121_action ta_end[] = {W(0x624, 7715), RELOAD,
                                                            CLR(0xa74, 0xf)};
    CHECK(sgx535_spm_end_build(SGX535_SPM_END_RESTART, 0, 7715, 3, &program) ==
          SGX535_ENGINE121_OK);
    SAME(&program, restart);
    CHECK(sgx535_spm_end_build(SGX535_SPM_END_RESTART, 2, 7715, 3, &program) ==
          SGX535_ENGINE121_OK);
    SAME(&program, after_steps);
    CHECK(sgx535_spm_end_build(SGX535_SPM_END_WHOLE, 0, 7715, 3, &program) == SGX535_ENGINE121_OK);
    SAME(&program, whole);
    CHECK(sgx535_spm_ta_end_build(1, 7715, &program) == SGX535_ENGINE121_OK);
    SAME(&program, ta_end);
#undef END
}

/* Every refusal leaves the program as it was. */
static void refused(enum sgx535_engine121_status got, enum sgx535_engine121_status want, int line)
{
    static const uint8_t poison = 0xa5;
    size_t i;
    const uint8_t *bytes = (const uint8_t *)&program;
    ++checks;
    if (got != want) {
        fprintf(stderr, "FAIL line %d: status %d, expected %d\n", line, got, want);
        exit(1);
    }
    for (i = 0; i < sizeof(program); i++)
        if (bytes[i] != poison) {
            fprintf(stderr, "FAIL line %d: the refusal wrote the program\n", line);
            exit(1);
        }
}
#define REFUSED(call, want)                                                                        \
    do {                                                                                           \
        memset(&program, 0xa5, sizeof(program));                                                   \
        refused(call, want, __LINE__);                                                             \
    } while (0)

static void refusals(void)
{
    struct sgx535_engine121_action bad[CLIENT_COUNT];
    struct sgx535_engine121_scene_binding small = scene;
    struct sgx535_spm_render r = render(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 0);
    static struct sgx535_engine121_action many[SGX535_SPM_ACTIONS];
    size_t i;
    /* T: the step past the ceiling, a ceiling beyond 16 bits. */
    REFUSED(sgx535_spm_te_step_build(8188, 8188, &program), SGX535_ENGINE121_RANGE);
    REFUSED(sgx535_spm_te_step_build(7715, 0x10000, &program), SGX535_ENGINE121_RANGE);
    CHECK(sgx535_spm_te_step_build(1, 2, NULL) == SGX535_ENGINE121_INVALID);
    CHECK(sgx535_spm_abort_build(NULL) == SGX535_ENGINE121_INVALID);
    /* B: an unaligned state table, c > 1, a shadow whose ALLOC or LS is not c, no
     * table. */
    REFUSED(sgx535_spm_handoff_build(0x2, 0, STATE_TABLE + 8u, 1, &program),
            SGX535_ENGINE121_ALIGNMENT);
    REFUSED(sgx535_spm_handoff_build(0x2, 0, STATE_TABLE + 4u, 0, &program),
            SGX535_ENGINE121_ALIGNMENT);
    REFUSED(sgx535_spm_handoff_build(0x7, 2, STATE_TABLE, 1, &program), SGX535_ENGINE121_INVALID);
    REFUSED(sgx535_spm_handoff_build(0x5, 0, STATE_TABLE, 1, &program), SGX535_ENGINE121_STALE);
    REFUSED(sgx535_spm_handoff_build(0x4, 1, STATE_TABLE, 1, &program), SGX535_ENGINE121_STALE);
    REFUSED(sgx535_spm_handoff_build(0x1, 1, STATE_TABLE, 1, &program), SGX535_ENGINE121_STALE);
    REFUSED(sgx535_spm_handoff_build(0x2, 0, 0, 1, &program), SGX535_ENGINE121_INVALID);
    /* C, route E's render, F. */
    r.kind = 0;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    r.kind = SGX535_SPM_RENDER_FINAL + 1u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    r = render(SGX535_SPM_RENDER_FINAL, SGX535_SPM_DEPTH, 0); /* F needs a partial render */
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    r = render(SGX535_SPM_RENDER_PARTIAL, 4, 0);
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    r = render(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 0);
    r.client = NULL;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    memcpy(bad, client, sizeof(bad));
    bad[2].kind = SGX535_ENGINE121_WAIT_SET; /* SUBMIT passes writes only */
    r.client = bad;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    memcpy(bad, client, sizeof(bad));
    bad[0].value |= 0x30000u; /* ZLOADFORMAT 3: the DPM's own depth buffer */
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_UNSUPPORTED);
    for (i = 0; i < SGX535_SPM_ACTIONS; i++)
        many[i] = client[1];
    r = render(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 0);
    r.client = many;
    r.client_count = SGX535_SPM_ACTIONS - 6u - SGX535_ENGINE121_RASTER_ACTIONS;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK &&
          program.count == SGX535_SPM_ACTIONS - 6u);
    r.client_count++;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_NO_SPACE);
    /* The dummy pair: base 1 MiB aligned, 16-byte offsets above it, inside the
     * 28-bit window, the two buffers apart. */
    r = render(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    r.dummy.base += 0x1000u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r = render(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    r.dummy.load = DUMMY_BASE - 0x40000u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r = render(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    r.dummy.store += 8u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r = render(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    r.dummy.store = r.dummy.load + 0x3fff0u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r = render(SGX535_SPM_RENDER_PARTIAL, 0, 0);
    r.dummy.store = DUMMY_BASE + 0x0ffc0000u + 0x10u;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r.dummy.store = DUMMY_BASE + 0x0ffc0000u; /* the last that fits */
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK &&
          program.actions[CLIENT_COUNT + 2].value == 0x8ffc0000u);
    /* With planes the pair is not looked at. */
    r = render(SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_DEPTH, 0);
    r.dummy.base = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    /* engine121's own refusal of the scene passes through. */
    small.allocation_bytes = 0x1000;
    r.scene = &small;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_RANGE);
    r.scene = NULL;
    REFUSED(sgx535_spm_render_build(&r, &program), SGX535_ENGINE121_INVALID);
    /* D, route E's start. */
    REFUSED(sgx535_spm_end_build(0, 0, 7715, 3, &program), SGX535_ENGINE121_INVALID);
    REFUSED(sgx535_spm_end_build(SGX535_SPM_END_WHOLE, 1, 7715, 3, &program),
            SGX535_ENGINE121_INVALID);
    REFUSED(sgx535_spm_end_build(SGX535_SPM_END_RESTART, 1, 0x10000, 3, &program),
            SGX535_ENGINE121_RANGE);
    REFUSED(sgx535_spm_ta_end_build(0, 7715, &program), SGX535_ENGINE121_INVALID);
    REFUSED(sgx535_spm_ta_end_build(1, 0x10000, &program), SGX535_ENGINE121_RANGE);
}

/* M: the both-denied route. The handoff without its last steps, the state
 * operations, the region whose tail is the MTE's page, the walk and the unlink
 * (SPM 0x1d48-0x1ea0, 0x1ea8-0x2268). */
static uint32_t pt[16];
static uint32_t read_pt(void *ctx, uint32_t page)
{
    (void)ctx;
    return pt[page];
}

static void both_denied(void)
{
    static const struct sgx535_engine121_action head[] = {W(0x658, 1), W(0x630, 0x5),
                                                          W(0x62c, STATE_TABLE), CLR(0xc74, 0x200)};
    static const struct sgx535_engine121_action store[] = {W(0x694, 1), ACK(0x10)};
    static const struct sgx535_engine121_action clear[] = {W(0x694, 2), ACK(0x40)};
    static const struct sgx535_engine121_action load[] = {W(0x694, 4), ACK(0x20)};
    uint32_t table[2 * SGX535_SPM_RGNS] = {0};
    struct sgx535_spm_mte_unlink u;
    CHECK(sgx535_spm_handoff_head_build(5, 1, STATE_TABLE, &program) == SGX535_ENGINE121_OK);
    SAME(&program, head);
    REFUSED(sgx535_spm_handoff_head_build(0, 1, STATE_TABLE, &program), SGX535_ENGINE121_STALE);
    CHECK(sgx535_spm_state_build(SGX535_SPM_STATE_STORE, &program) == SGX535_ENGINE121_OK);
    SAME(&program, store);
    CHECK(sgx535_spm_state_build(SGX535_SPM_STATE_CLEAR, &program) == SGX535_ENGINE121_OK);
    SAME(&program, clear);
    CHECK(sgx535_spm_state_build(SGX535_SPM_STATE_LOAD, &program) == SGX535_ENGINE121_OK);
    SAME(&program, load);
    REFUSED(sgx535_spm_state_build(3, &program), SGX535_ENGINE121_INVALID);
    CHECK(sgx535_spm_state_build(1, NULL) == SGX535_ENGINE121_INVALID);

    /* Region 3: 7 -> 2 -> 9 (count 3); the global list (16): 4 alone. A
     * zero-count region with tail 9 does not count. */
    table[2 * 3] = 3u << 16 | 7u;
    table[2 * 3 + 1] = 0xabcd0000u | 9u;
    table[2 * 16] = 1u << 16 | 4u;
    table[2 * 16 + 1] = 4u;
    table[2 * 5 + 1] = 9u;
    CHECK(sgx535_spm_mte_rgn(table, 9) == 3);
    CHECK(sgx535_spm_mte_rgn(table, 4) == 16);
    CHECK(sgx535_spm_mte_rgn(table, 2) == SGX535_SPM_NO_PAGE); /* not a tail */
    CHECK(sgx535_spm_mte_rgn(NULL, 9) == SGX535_SPM_NO_PAGE);
    pt[7] = 0xffffu << 16 | 2u;
    pt[2] = 7u << 16 | 9u;
    pt[9] = 2u << 16 | 0xffffu;
    pt[4] = 0xffffffffu;
    CHECK(sgx535_spm_mte_reachable(&table[6], 9, 16, read_pt, NULL));
    CHECK(sgx535_spm_mte_reachable(&table[6], 2, 16, read_pt, NULL));
    CHECK(sgx535_spm_mte_reachable(&table[32], 4, 16, read_pt, NULL));
    CHECK(!sgx535_spm_mte_reachable(&table[6], 4, 16, read_pt, NULL));
    CHECK(!sgx535_spm_mte_reachable(&table[6], 9, 9, read_pt, NULL)); /* past the pages */
    pt[2] = 6u << 16 | 9u;                                            /* a wrong prev link */
    CHECK(!sgx535_spm_mte_reachable(&table[6], 9, 16, read_pt, NULL));
    pt[2] = 7u << 16 | 9u;
    table[6] = 2u << 16 | 7u; /* the count ends before the page */
    CHECK(!sgx535_spm_mte_reachable(&table[6], 9, 16, read_pt, NULL));
    table[6] = 3u << 16 | 7u;
    CHECK(!sgx535_spm_mte_reachable(NULL, 9, 16, read_pt, NULL));

    /* The tail out: the previous page ends the list, the tail moves back. */
    u = (struct sgx535_spm_mte_unlink){pt[9], pt[2], 0x12345678u, {table[6], table[7]}};
    sgx535_spm_mte_unlink(&u);
    CHECK(u.word == 0xffffffffu && u.prev_word == (7u << 16 | 0xffffu));
    CHECK(u.next_word == 0x12345678u);
    CHECK(u.rgn[0] == (2u << 16 | 7u) && u.rgn[1] == (0xabcd0000u | 2u));
    /* The head out: the next page has no prev, the head moves on. */
    u = (struct sgx535_spm_mte_unlink){pt[7], 0x12345678u, pt[2], {table[6], table[7]}};
    sgx535_spm_mte_unlink(&u);
    CHECK(u.prev_word == 0x12345678u && u.next_word == (0xffffu << 16 | 9u));
    CHECK(u.rgn[0] == (2u << 16 | 2u) && u.rgn[1] == (0xabcd0000u | 9u));
    /* A middle page: both neighbours relinked, head and tail kept. */
    u = (struct sgx535_spm_mte_unlink){pt[2], pt[7], pt[9], {table[6], table[7]}};
    sgx535_spm_mte_unlink(&u);
    CHECK(u.prev_word == (0xffffu << 16 | 9u) && u.next_word == (7u << 16 | 0xffffu));
    CHECK(u.rgn[0] == (2u << 16 | 7u) && u.rgn[1] == table[7]);
    /* The only page: the region empties (count 0; the DPM ignores head and tail). */
    u = (struct sgx535_spm_mte_unlink){pt[4], 1, 2, {table[32], table[33]}};
    sgx535_spm_mte_unlink(&u);
    CHECK(u.word == 0xffffffffu && u.prev_word == 1 && u.next_word == 2);
    CHECK(u.rgn[0] == 0xffffu && u.rgn[1] == 0xffffu);
}

/* The idle-abort route (as the vendor driver takes it): the CSM flush program,
 * the CSM's first valid entry, and the page moved from the free list to its region's end. */
static void idle_route(void)
{
    struct sgx535_spm_program p;
    struct sgx535_spm_reissue r;
    uint32_t csm[SGX535_SPM_RGNS] = {0}, page = 0;
    CHECK(sgx535_spm_csm_flush_build(0x4c0fe200u, &p) == SGX535_ENGINE121_OK && p.count == 5);
    CHECK(p.actions[0].offset == 0x230 && p.actions[0].value == 0x4c0fe200u);
    CHECK(p.actions[1].offset == 0x24c && p.actions[1].value == 4);
    CHECK(p.actions[2].kind == SGX535_ENGINE121_WAIT_SET && p.actions[2].mask == 0x80000u);
    CHECK(p.actions[3].offset == 0x134 && p.actions[3].value == 0x80000u);
    CHECK(sgx535_spm_csm_flush_build(2, &p) == SGX535_ENGINE121_INVALID);
    CHECK(sgx535_spm_csm_find(csm, &page) == SGX535_SPM_NO_PAGE);
    csm[3] = 0x03fffc00u; /* page bits without VALID */
    csm[5] = 0x04000000u | 123u << 10 | 7u;
    csm[9] = 0x04000000u | 99u << 10;
    CHECK(sgx535_spm_csm_find(csm, &page) == 5 && page == 123);
    /* free list 10, 20, 30 (head 10, tail 30, previous 20): page 20 joins empty region 4 */
    r = (struct sgx535_spm_reissue){
        20, 10u << 16 | 30u, 0xffffu << 16 | 20u, 20u << 16 | 0xffffu, 10, 30, 20, {0, 0}, 0};
    sgx535_spm_reissue(&r);
    CHECK(r.prev_word == (0xffffu << 16 | 30u) && r.next_word == (10u << 16 | 0xffffu));
    CHECK(r.head == 10 && r.tail == 30 && r.previous == 10);
    CHECK(r.word == 0xffffffffu && r.rgn[0] == (1u << 16 | 20u) && (r.rgn[1] & 0xffffu) == 20);
    /* the page is the head (no prev): the head moves; region 2 holds 5 then 6: the page after 6 */
    r = (struct sgx535_spm_reissue){10,
                                    0xffffu << 16 | 20u,
                                    0,
                                    10u << 16 | 30u,
                                    10,
                                    30,
                                    20,
                                    {2u << 16 | 5u, 0xabcd0000u | 6u},
                                    5u << 16 | 0xffffu};
    sgx535_spm_reissue(&r);
    CHECK(r.head == 20 && r.next_word == (0xffffu << 16 | 30u) && r.tail == 30 && r.previous == 20);
    CHECK(r.tail_word == (5u << 16 | 10u) && r.word == (6u << 16 | 0xffffu));
    CHECK(r.rgn[0] == (3u << 16 | 5u) && r.rgn[1] == (0xabcd0000u | 10u));
    /* the page is the tail: the tail moves back and previous is the new tail's prev */
    r = (struct sgx535_spm_reissue){30, 20u << 16 | 0xffffu, 10u << 16 | 30u, 0, 10, 30, 20, {0, 0},
                                    0};
    sgx535_spm_reissue(&r);
    CHECK(r.tail == 20 && r.prev_word == (10u << 16 | 0xffffu) && r.previous == 10 && r.head == 10);
}

/* The draw-mask scratch (M, stencil plane MS): a partial render stores F32Z there and every render
 * after the first loads it, so STOREMASK and LOADMASK keep the draw mask in the sign bit; the
 * job's first render loads as the job asked and its last render stores as the job asked. D24S8
 * takes the stencil plane with ENABLE; D16 has none, so its F32Z side loads and stores no stencil. */
static void mask_scratch(void)
{
#define M UINT32_C(0x02200000)
#define MS UINT32_C(0x02290000)
#define MSE (MS | SGX535_SPM_DUMMY_ENABLE)
    static const struct sgx535_engine121_action first[] = {
        W(0x480, 0x004113d0), W(0x484, DEPTH_BO),
        W(0x488, M),          W(0x48c, DEPTH_BO),
        W(0x490, MSE),        W(0x414, 0x000f0000),
        W(0x4c4, 0x08012340), SET(0x480, 0x004000d6),
        SET(0x414, 0x100),    TAIL_SPM};
    static const struct sgx535_engine121_action later[] = {W(0x480, 0x004013d0),
                                                           W(0x484, M),
                                                           W(0x488, M),
                                                           W(0x48c, MSE),
                                                           W(0x490, MSE),
                                                           W(0x414, 0x000f0000),
                                                           W(0x4c4, 0x08012340),
                                                           SET(0x480, 0x006000d6),
                                                           SET(0x414, 0x100),
                                                           W(0x4c4, CONTINUATION),
                                                           TAIL_SPM};
    static const struct sgx535_engine121_action last[] = {W(0x480, 0x004413d0),
                                                          W(0x484, M),
                                                          W(0x488, DEPTH_BO),
                                                          W(0x48c, MSE),
                                                          W(0x490, DEPTH_BO),
                                                          W(0x414, 0x000f0000),
                                                          W(0x4c4, 0x08012340),
                                                          SET(0x480, 0x00200006),
                                                          SET(0x414, 0x100),
                                                          W(0x4c4, CONTINUATION),
                                                          TAIL_FULL};
    static const struct sgx535_engine121_action whole[] = {W(0x480, 0x004413d0),
                                                           W(0x484, M),
                                                           W(0x488, DEPTH_BO),
                                                           W(0x48c, MSE),
                                                           W(0x490, DEPTH_BO),
                                                           W(0x414, 0x000f0000),
                                                           W(0x4c4, 0x08012340),
                                                           SET(0x480, 0x006000d6),
                                                           SET(0x414, 0x100),
                                                           W(0x4c4, CONTINUATION),
                                                           TAIL_SPM};
    static const struct sgx535_engine121_action d16[] = {
        W(0x480, 0x004a13d0), W(0x484, DEPTH_BO), W(0x488, DEPTH_BO),
        W(0x48c, DEPTH_BO),   W(0x490, DEPTH_BO), W(0x414, 0x000f0000)};
    static const struct sgx535_engine121_action d16_first[] = {
        W(0x480, 0x00421350),   W(0x484, DEPTH_BO), W(0x488, M),
        W(0x48c, DEPTH_BO),     W(0x490, DEPTH_BO), W(0x414, 0x000f0000),
        SET(0x480, 0x00400054), SET(0x414, 0x100),  TAIL_SPM};
    static const struct sgx535_engine121_action d16_later[] = {W(0x480, 0x00401350),
                                                               W(0x484, M),
                                                               W(0x488, M),
                                                               W(0x48c, DEPTH_BO),
                                                               W(0x490, DEPTH_BO),
                                                               W(0x414, 0x000f0000),
                                                               SET(0x480, 0x00600054),
                                                               SET(0x414, 0x100),
                                                               W(0x4c4, CONTINUATION),
                                                               TAIL_SPM};
    static const struct sgx535_engine121_action d16_last[] = {
        W(0x480, 0x004813d0),   W(0x484, M),
        W(0x488, DEPTH_BO),     W(0x48c, DEPTH_BO),
        W(0x490, DEPTH_BO),     W(0x414, 0x000f0000),
        SET(0x480, 0x00200004), SET(0x414, 0x100),
        W(0x4c4, CONTINUATION), TAIL_FULL};
    struct sgx535_spm_render r = {SGX535_SPM_RENDER_PARTIAL,
                                  client,
                                  CLIENT_COUNT,
                                  &scene,
                                  SGX535_SPM_DEPTH | SGX535_SPM_STENCIL,
                                  0,
                                  CONTINUATION,
                                  dummy,
                                  {1, M, MS}};
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, first);
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, later);
    r.done = 4;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, later);
    r.kind = SGX535_SPM_RENDER_FINAL;
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, last);
    /* The whole-scene render after partial renders is the scene's last: it stores as the job. */
    r.kind = SGX535_SPM_RENDER_WHOLE;
    r.done = 2;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, whole);
    /* With none before it, it is the job's first and last: nothing goes through the scratch. */
    r.done = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    CHECK(program.actions[0].value == 0x004513d0u && program.actions[1].value == DEPTH_BO &&
          program.actions[2].value == DEPTH_BO && program.actions[4].value == DEPTH_BO);
    r.kind = SGX535_SPM_RENDER_PARTIAL;
    r.client = d16;
    r.client_count = sizeof(d16) / sizeof(d16[0]);
    r.planes = SGX535_SPM_DEPTH;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, d16_first);
    r.done = 3;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, d16_later);
    r.kind = SGX535_SPM_RENDER_FINAL;
    r.done = 1;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    SAME(&program, d16_last);
    /* Without the scratch the job reloads its own store side, as before. */
    r.mask.on = 0, r.mask.depth = r.mask.stencil = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    CHECK(program.actions[0].value == 0x004a13d0u && program.actions[1].value == DEPTH_BO);
    /* The dummy pair (no planes) never takes the scratch. */
    r = (struct sgx535_spm_render){SGX535_SPM_RENDER_PARTIAL,
                                   client,
                                   CLIENT_COUNT,
                                   &scene,
                                   0,
                                   1,
                                   CONTINUATION,
                                   dummy,
                                   {1, M, MS}};
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
    CHECK(program.actions[0].value == 0x004513d0u && program.actions[2].value == DEPTH_BO);
    /* Refused: a base outside the 256 MiB window or unaligned, bases without ON, ON above 1. */
    r.planes = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    r.mask.depth = UINT32_C(0x10000000);
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_RANGE);
    r.mask.depth = M + 8u;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_RANGE);
    r.mask.depth = M, r.mask.stencil = MS | SGX535_SPM_DUMMY_ENABLE;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_RANGE);
    r.mask.stencil = MS, r.mask.on = 0;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_INVALID);
    r.mask.on = 2;
    CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_INVALID);
#undef MSE
#undef MS
#undef M
}

/* A job of tiled planes (ZLSCTL LOADTILED 0 and STORETILED 3, SGX535_ZLS_TILED): every partial,
 * final and whole render keeps both bits, through the job's own store side (reload_from_store) and
 * through the draw-mask scratch (through_mask), so no render of the scene reads a layout another
 * wrote. */
static void tiled_bits(void)
{
    struct sgx535_engine121_action tiled[CLIENT_COUNT];
    static const uint32_t kinds[] = {SGX535_SPM_RENDER_PARTIAL, SGX535_SPM_RENDER_FINAL,
                                     SGX535_SPM_RENDER_WHOLE};
    unsigned zls = 0;
    memcpy(tiled, client, sizeof(tiled));
    CHECK(tiled[0].offset == 0x480);
    tiled[0].value |= SGX535_ZLS_TILED;
    for (unsigned mask = 0; mask < 2; mask++)
        for (unsigned k = 0; k < 3; k++)
            for (uint32_t done = 0; done < 3; done++) {
                struct sgx535_spm_render r = {
                    kinds[k],
                    tiled,
                    CLIENT_COUNT,
                    &scene,
                    SGX535_SPM_DEPTH | SGX535_SPM_STENCIL,
                    done,
                    CONTINUATION,
                    dummy,
                    {mask, mask ? UINT32_C(0x02200000) : 0, mask ? UINT32_C(0x02290000) : 0}};
                if (kinds[k] == SGX535_SPM_RENDER_FINAL && !done)
                    continue; /* a final render follows a partial one */
                CHECK(sgx535_spm_render_build(&r, &program) == SGX535_ENGINE121_OK);
                for (uint32_t i = 0; i < program.count; i++)
                    if (program.actions[i].kind == SGX535_ENGINE121_WRITE &&
                        program.actions[i].offset == 0x480) {
                        CHECK((program.actions[i].value & SGX535_ZLS_TILED) == SGX535_ZLS_TILED);
                        zls++;
                    }
            }
    CHECK(zls == 16);
}

int main(void)
{
    te_step_and_abort();
    tiled_bits();
    handoff();
    partial();
    final();
    nostore();
    reload();
    mask_scratch();
    end_and_ta_end();
    refusals();
    both_denied();
    idle_route();
    printf("sgx535 spm programs: %lu checks\n", checks);
    return 0;
}
