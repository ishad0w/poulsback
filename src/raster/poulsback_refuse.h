// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_REFUSE_H
#define POULSBACK_REFUSE_H
#include <stdio.h>

/* Counts a refusal by errno where the Mesa driver is linked (poulsback_metrics.c). */
extern void poulsback_metrics_refused(int e) __attribute__((weak));

/* seen: one bit per errno, those above 158 sharing the last one. */
struct poulsback_refusal_site {
    unsigned seen[5], count;
};
/* The userspace POULSBACK_ERRSITE. A site prints each errno once, then its running count at each
 * power of ten, so a repeating refusal cannot flood the log. */
static inline int poulsback_refused_at(struct poulsback_refusal_site *site, int e,
                                       const char *function, int line)
{
    const unsigned n = (unsigned)-e < 160u ? (unsigned)-e : 159u, bit = 1u << (n & 31u);
    const unsigned count = __atomic_add_fetch(&site->count, 1u, __ATOMIC_RELAXED);
    unsigned ten = 10u;
    if (poulsback_metrics_refused)
        poulsback_metrics_refused(e);
    if (!(__atomic_fetch_or(&site->seen[n / 32u], bit, __ATOMIC_RELAXED) & bit)) {
        fprintf(stderr, "poulsback: refused (%d) in %s:%d\n", e, function, line);
        return e;
    }
    while (ten < count && ten <= 100000000u)
        ten *= 10u;
    if (count == ten)
        fprintf(stderr, "poulsback: refused (%d) in %s:%d, %u calls here\n", e, function, line,
                count);
    return e;
}
#define POULSBACK_REFUSED(e)                                                                       \
    __extension__({                                                                                \
        static struct poulsback_refusal_site site_;                                                \
        poulsback_refused_at(&site_, (e), __func__, __LINE__);                                     \
    })

/* Whether environment variable NAME is nonempty and does not begin with 0, read once into *CACHE
 * (-1 unread). With secure_getenv, so that a setuid or setgid process (an X server that Xorg.wrap
 * starts with root rights, which loads the DDX) takes no switch from its caller. glibc and musl
 * declare it only under _GNU_SOURCE. */
#include <stdlib.h>
char *secure_getenv(const char *name);
static inline int poulsback_env_on(const char *name, int *cache)
{
    int v = __atomic_load_n(cache, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *e = secure_getenv(name);
        v = e && *e && *e != '0';
        __atomic_store_n(cache, v, __ATOMIC_RELAXED);
    }
    return v;
}
static inline int poulsback_trace_on(void)
{
    static int on = -1;
    return poulsback_env_on("POULSBACK_TRACE", &on);
}
#define POULSBACK_TRACE(...)                                                                       \
    do {                                                                                           \
        if (poulsback_trace_on())                                                                  \
            fprintf(stderr, "poulsback trace: " __VA_ARGS__);                                      \
    } while (0)
#endif
