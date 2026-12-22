// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The process-wide vertex compiler options (poulsback_nir.c) under threads. Every thread makes
 * screens, released together by a spin barrier, and after each one reads the options its screen
 * points to: one set for all threads, equal to its final value on every read, never a half-copied
 * or zeroed one. It needs no sanitizer: barrier interleavings and exact reads. Two phases:
 * - first use: each round forks a process that has made no screen yet and releases one screen per
 *   thread at once, so the threads race to fill the set;
 * - later screens: in one process, the threads make screens in a loop beside each other's reads,
 *   as a second display or an EGL screen does beside a context that compiles.
 * It also checks its own check on a half-copied set.
 *
 * usage: poulsback-threads */
#include "poulsback_nir.h"
#include "sgx535_vertex.h"
#include "nir.h"
#include "nir/nir_to_tgsi.h"
#include "pipe/p_screen.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

enum { THREADS = 8, FIRST_USE_PROCESSES = 300, LATER_ROUNDS = 40, LATER_SCREENS = 2000, READS = 4 };
enum { BAD_SET = 2 }; /* a first-use process's exit status when a read was not the full set */

static unsigned checks;
static nir_shader_compiler_options want; /* the set as poulsback_nir_screen_init leaves it */

/* Whether S's vertex options are the full set, as WANT. The memcmp covers padding, so it holds only
 * while both copies are made from a zero-initialised static, as WANT and the product's are. */
static bool options_complete(const struct pipe_screen *s)
{
    const nir_shader_compiler_options *v = s->nir_options[MESA_SHADER_VERTEX];
    return v && !memcmp(v, &want, sizeof(want));
}

struct round {
    unsigned arrived, released, screens;
};

struct worker {
    pthread_t thread;
    struct round *round;
    struct pipe_screen *screen;
    const nir_shader_compiler_options *seen; /* the vertex options of its first screen */
    unsigned bad;
};

static void *work(void *arg)
{
    struct worker *w = arg;
    struct round *r = w->round;
    __atomic_add_fetch(&r->arrived, 1, __ATOMIC_ACQ_REL);
    for (unsigned spins = 0; !__atomic_load_n(&r->released, __ATOMIC_ACQUIRE); spins++)
        if (spins > 100000)
            sched_yield();
    for (unsigned i = 0; i < r->screens; i++) {
        struct pipe_screen *s = w->screen;
        s->nir_options[MESA_SHADER_VERTEX] = NULL;
        poulsback_nir_screen_init(s);
        w->seen = w->seen ? w->seen : s->nir_options[MESA_SHADER_VERTEX];
        w->bad += s->nir_options[MESA_SHADER_VERTEX] != w->seen;
        for (unsigned k = 0; k < READS; k++)
            w->bad += !options_complete(s);
    }
    return NULL;
}

/* THREADS threads, each making SCREENS screens once released together: the reads that saw
 * anything but the one full set. */
static unsigned run_round(unsigned screens)
{
    struct round round = {.screens = screens};
    struct worker w[THREADS] = {0};
    unsigned bad = 0;
    for (unsigned i = 0; i < THREADS; i++) {
        w[i].round = &round;
        w[i].screen = calloc(1, sizeof(*w[i].screen));
        CHECK(w[i].screen && !pthread_create(&w[i].thread, NULL, work, &w[i]));
    }
    while (__atomic_load_n(&round.arrived, __ATOMIC_ACQUIRE) < THREADS)
        sched_yield();
    __atomic_store_n(&round.released, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < THREADS; i++) {
        CHECK(!pthread_join(w[i].thread, NULL));
        bad += w[i].bad + (w[i].seen != w[0].seen);
        free(w[i].screen);
    }
    return bad;
}

int main(void)
{
    want = nir_to_tgsi_compiler_options;
    want.max_unroll_iterations = 3u; /* pinned apart from the IR cap (poulsback_nir.c) */
    want.lower_bitops = true;

    /* the check refuses what a rewrite in progress leaves: the copy before the two fields */
    nir_shader_compiler_options half = nir_to_tgsi_compiler_options;
    struct pipe_screen s = {.nir_options = {[MESA_SHADER_VERTEX] = &half}};
    CHECK(!options_complete(&s));
    half.max_unroll_iterations = want.max_unroll_iterations;
    CHECK(!options_complete(&s));
    half.lower_bitops = true;
    CHECK(options_complete(&s));
    s.nir_options[MESA_SHADER_VERTEX] = NULL;
    CHECK(!options_complete(&s));

    unsigned failed = 0;
    fflush(stdout);
    for (unsigned p = 0; p < FIRST_USE_PROCESSES; p++) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid)
            _exit(run_round(1) ? BAD_SET : 0); /* a failed CHECK in it exits 1 */
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == BAD_SET));
        failed += WEXITSTATUS(status) == BAD_SET;
    }
    printf(
        "poulsback-threads: first use: %u of %u processes read a set that was not the full one\n",
        failed, FIRST_USE_PROCESSES);

    unsigned bad = 0;
    for (unsigned round = 0; round < LATER_ROUNDS; round++)
        bad += run_round(LATER_SCREENS);
    printf("poulsback-threads: later screens: %u bad reads of %u\n", bad,
           LATER_ROUNDS * THREADS * LATER_SCREENS * (READS + 1));
    CHECK(!failed && !bad);
    printf("poulsback-threads: %u checks\n", checks);
    return 0;
}
