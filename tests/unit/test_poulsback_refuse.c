// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The refusal log (src/raster/poulsback_refuse.h): a site names each errno once, then its running
 * count at each power of ten, every call is returned and counted for the metrics, and the macro
 * names its function and line. CPU only. */
#define _POSIX_C_SOURCE 200809L
/* secure_getenv as in a setuid process (secure_mode): no environment */
#define secure_getenv mock_secure_getenv
#include "poulsback_refuse.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned long checks, metric_calls;
static int metric_last;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static int secure_mode;
char *mock_secure_getenv(const char *name)
{
    return secure_mode ? NULL : getenv(name);
}

/* The Mesa driver's counter; the weak declaration then resolves here. */
void poulsback_metrics_refused(int e)
{
    ++metric_calls, metric_last = e;
}

static int macro_site(int *line)
{
    *line = __LINE__ + 1;
    return POULSBACK_REFUSED(-EIO);
}

int main(void)
{
    static struct poulsback_refusal_site site, wide;
    char log[1024] = "", expected[1024];
    int line = 0, saved = dup(2), returned = 1;
    /* A switch reads through secure_getenv: a setuid process takes none, others read it once. */
    {
        int cache = -1;
        CHECK(!setenv("POULSBACK_TEST_SWITCH", "1", 1));
        secure_mode = 1;
        CHECK(!poulsback_env_on("POULSBACK_TEST_SWITCH", &cache) && !cache);
        cache = -1, secure_mode = 0;
        CHECK(poulsback_env_on("POULSBACK_TEST_SWITCH", &cache) == 1);
        CHECK(!setenv("POULSBACK_TEST_SWITCH", "0", 1) &&
              poulsback_env_on("POULSBACK_TEST_SWITCH", &cache) == 1);
    }
    FILE *capture = tmpfile();
    fflush(stderr);
    dup2(fileno(capture), 2);
    for (int i = 1; i <= 1000; i++)
        returned &= poulsback_refused_at(&site, i <= 100 ? -EINVAL : -ENOMEM, "site", 3) ==
                    (i <= 100 ? -EINVAL : -ENOMEM);
    /* Every errno from 159 up shares one bit. */
    poulsback_refused_at(&wide, -1000, "wide", 4);
    poulsback_refused_at(&wide, -159, "wide", 4);
    CHECK(macro_site(&line) == -EIO);
    fflush(stderr);
    dup2(saved, 2);
    rewind(capture);
    log[fread(log, 1, sizeof(log) - 1, capture)] = 0;
    snprintf(expected, sizeof(expected),
             "poulsback: refused (-22) in site:3\n"
             "poulsback: refused (-22) in site:3, 10 calls here\n"
             "poulsback: refused (-22) in site:3, 100 calls here\n"
             "poulsback: refused (-12) in site:3\n"
             "poulsback: refused (-12) in site:3, 1000 calls here\n"
             "poulsback: refused (-1000) in wide:4\n"
             "poulsback: refused (-5) in macro_site:%d\n",
             line);
    CHECK(returned);
    CHECK(!strcmp(log, expected));
    CHECK(metric_calls == 1003 && metric_last == -EIO);
    CHECK(site.count == 1000 && wide.count == 2);
    printf("PASS: poulsback refusal log (%lu checks)\n", checks);
    return 0;
}
