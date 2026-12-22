// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's table of listed GEM handles (src/xorg/poulsback_handles.c): a handle shared by several
 * pixmaps closes with its last reference, a generation's end closes what the pixmaps leaked and
 * counts it, the next generation starts empty, and the line the server logs has the words the
 * log checks read. CPU only. */
#include "poulsback_handles.h"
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

/* The owner's file: the handles it was told to close, in order. */
struct file {
    uint32_t closed[512];
    unsigned count;
};

static void close_in_file(void *owner, uint32_t handle)
{
    struct file *file = owner;
    CHECK(file->count < sizeof(file->closed) / sizeof(file->closed[0]));
    file->closed[file->count++] = handle;
}

static struct file file;
static struct poulsback_handles handles;

static void generation(void)
{
    memset(&file, 0, sizeof(file));
    poulsback_handles_init(&handles, close_in_file, &file);
}

static void counts(struct poulsback_handle_count count, unsigned long opened, unsigned long closed,
                   unsigned long left)
{
    CHECK(count.opened == opened);
    CHECK(count.closed == closed);
    CHECK(count.left == left);
    /* Every listed handle is closed once: by its last release or by the generation's end. */
    CHECK(count.opened == count.closed + count.left);
}

/* A generation that lists nothing says so. */
static void empty(void)
{
    generation();
    counts(poulsback_handles_finish(&handles), 0, 0, 0);
    CHECK(file.count == 0);
}

/* X exports its own BO (listed once), a client imports the dma-buf again (the same GEM handle in
 * X's file): the BO closes with the last of the two pixmaps, not the first. */
static void shared(void)
{
    generation();
    CHECK(poulsback_handles_ref(&handles, 7)); /* the export */
    CHECK(poulsback_handles_ref(&handles, 7)); /* the re-import */
    CHECK(poulsback_handles_release(&handles, 7));
    CHECK(file.count == 0);
    CHECK(poulsback_handles_release(&handles, 7));
    CHECK(file.count == 1 && file.closed[0] == 7);
    /* Gone from the list: a third release is not X's to close. */
    CHECK(!poulsback_handles_release(&handles, 7));
    CHECK(file.count == 1);
    counts(poulsback_handles_finish(&handles), 1, 1, 0);
    CHECK(file.count == 1);
}

/* A handle that was never listed (a pixmap in system memory, a BO X created and never exported)
 * is the caller's to close. */
static void unlisted(void)
{
    generation();
    CHECK(poulsback_handles_ref(&handles, 3));
    CHECK(!poulsback_handles_release(&handles, 4));
    CHECK(file.count == 0);
    CHECK(poulsback_handles_release(&handles, 3));
    CHECK(!poulsback_handles_release(&handles, 3));
    counts(poulsback_handles_finish(&handles), 1, 1, 0);
}

/* A reference nobody released outlives its pixmaps: the generation's end closes it once, whatever
 * its count, and says how many were left. */
static void leaked(void)
{
    generation();
    CHECK(poulsback_handles_ref(&handles, 3));
    CHECK(poulsback_handles_ref(&handles, 4));
    CHECK(poulsback_handles_ref(&handles, 4));
    CHECK(poulsback_handles_ref(&handles, 5));
    CHECK(poulsback_handles_release(&handles, 3)); /* closes at once */
    CHECK(file.count == 1 && file.closed[0] == 3);
    counts(poulsback_handles_finish(&handles), 3, 1, 2);
    /* The leaked ones were closed at the end, each once (the list is newest first). */
    CHECK(file.count == 3);
    CHECK(file.closed[1] == 5 && file.closed[2] == 4);
}

/* A regeneration: the list and the counts start over, an old handle number can come back (the
 * kernel reuses numbers) and the old generation's release finds nothing. */
static void next_generation(void)
{
    struct poulsback_handle_count count;
    generation();
    CHECK(poulsback_handles_ref(&handles, 9));
    count = poulsback_handles_finish(&handles);
    counts(count, 1, 0, 1);
    CHECK(file.count == 1 && file.closed[0] == 9);
    CHECK(!poulsback_handles_release(&handles, 9));
    CHECK(file.count == 1);
    CHECK(poulsback_handles_ref(&handles, 9));
    CHECK(poulsback_handles_release(&handles, 9));
    CHECK(file.count == 2 && file.closed[1] == 9);
    counts(poulsback_handles_finish(&handles), 1, 1, 0);
    /* A second end of the same generation has nothing left to close. */
    counts(poulsback_handles_finish(&handles), 0, 0, 0);
    CHECK(file.count == 2);
}

/* The release order does not matter: the head, the middle and the tail of the list close alike. */
static void order(void)
{
    static const uint32_t release[] = {3, 5, 1, 4};
    generation();
    for (uint32_t h = 1; h <= 5; h++)
        CHECK(poulsback_handles_ref(&handles, h));
    for (unsigned i = 0; i < sizeof(release) / sizeof(release[0]); i++) {
        CHECK(poulsback_handles_release(&handles, release[i]));
        CHECK(file.count == i + 1 && file.closed[i] == release[i]);
    }
    counts(poulsback_handles_finish(&handles), 5, 4, 1);
    CHECK(file.count == 5 && file.closed[4] == 2);
}

/* Many handles with many references, released in a scrambled order: every BO closes exactly once
 * and none is left. */
static void many(void)
{
    enum { HANDLES = 200, REFS = 3 };
    uint32_t order[HANDLES * REFS], seed = 12345;
    unsigned seen[HANDLES + 1] = {0};
    generation();
    for (unsigned i = 0; i < HANDLES * REFS; i++) {
        order[i] = 1 + i % HANDLES;
        CHECK(poulsback_handles_ref(&handles, order[i]));
    }
    for (unsigned i = HANDLES * REFS - 1; i > 0; i--) {
        unsigned j;
        uint32_t t;
        seed = seed * 1103515245u + 12345u;
        j = (seed >> 8) % (i + 1);
        t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    for (unsigned i = 0; i < HANDLES * REFS; i++)
        CHECK(poulsback_handles_release(&handles, order[i]));
    CHECK(file.count == HANDLES);
    for (unsigned i = 0; i < file.count; i++) {
        CHECK(file.closed[i] >= 1 && file.closed[i] <= HANDLES);
        CHECK(++seen[file.closed[i]] == 1);
    }
    counts(poulsback_handles_finish(&handles), HANDLES, HANDLES, 0);
}

/* The words of the log line: the form the server's log is read back in. */
static void line(void)
{
    const struct poulsback_handle_count clean = {.opened = 2, .closed = 2, .left = 0};
    const struct poulsback_handle_count leak = {.opened = 12, .closed = 9, .left = 3};
    unsigned long opened = 0, closed = 0, left = 0;
    char text[96], small[8];
    int n = poulsback_handles_line(&clean, text, sizeof(text));
    CHECK(!strcmp(text, "BO handles: 2 opened, 2 closed, 0 left open"));
    CHECK(n == (int)strlen(text));
    n = poulsback_handles_line(&leak, text, sizeof(text));
    CHECK(!strcmp(text, "BO handles: 12 opened, 9 closed, 3 left open"));
    CHECK(sscanf(text, "BO handles: %lu opened, %lu closed, %lu left open", &opened, &closed,
                 &left) == 3);
    CHECK(opened == 12 && closed == 9 && left == 3);
    /* A generation lists at most one handle per 32-bit number, so the longest line fits the
     * server's buffer (96 bytes); a short buffer still gets the text's length and ends in a NUL. */
    {
        const struct poulsback_handle_count big = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
        CHECK(poulsback_handles_line(&big, text, sizeof(text)) < (int)sizeof(text));
    }
    CHECK(poulsback_handles_line(&leak, small, sizeof(small)) == n);
    CHECK(strlen(small) == sizeof(small) - 1);
}

int main(void)
{
    empty();
    shared();
    unlisted();
    leaked();
    next_generation();
    order();
    many();
    line();
    printf("PASS: DDX handle table (%lu checks)\n", checks);
    return 0;
}
