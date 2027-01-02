// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "../../kernel/debug/poulsback_metrics.c"

#include <stdlib.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

bool poulsback_debug_metrics_active, poulsback_debug_engine_active;
static unsigned sections;

void poulsback_bo_metrics(struct seq_file *m)
{
    sections++;
    seq_printf(m, "bo.used_bytes 0\n");
}

void poulsback_engine_metrics(struct seq_file *m)
{
    sections++;
    seq_printf(m, "gpu.state none\n");
}

void poulsback_video_metrics(struct seq_file *m)
{
    sections++;
    seq_printf(m, "video.state down\n");
}

static int hang_error;
int poulsback_engine_hang_show(struct seq_file *m, void *unused)
{
    (void)unused;
    seq_printf(m, "losses 1\n");
    return hang_error;
}

static void read_file(struct seq_file *m)
{
    memset(m, 0, sizeof(*m));
    CHECK(!mock_file_fops->show(m, NULL));
}

/* The transitions file as a read runs it: open, then its show. */
static int read_transitions(struct seq_file *m)
{
    struct file file = {0};
    memset(m, 0, sizeof(*m));
    CHECK(!mock_transitions_fops->open(NULL, &file) && file.show == transitions_show);
    CHECK(file.size == TRANSITIONS_TEXT_BYTES && mock_transitions_fops->release == single_release);
    return file.show(m, NULL);
}

/* The ring: nothing before the category allocated it at a submission; records
 * in order with their names, a 16-bit aux; the oldest overwritten and counted;
 * kept for a read after the category is cleared; freed with the files. */
static void test_transitions(void)
{
    static struct seq_file m;
    unsigned allocs;
    CHECK(mock_transitions_fops);
    poulsback_transition(POULSBACK_TRANSITION_RUN, 1, 0);
    poulsback_transitions_prepare();
    CHECK(!transitions && !read_transitions(&m) &&
          !strcmp(m.text, "schema 1\nenabled 0\nt_ns 1234\nrecords 0\nkept 0\n"));
    poulsback_debug_engine_active = true;
    poulsback_transition(POULSBACK_TRANSITION_RUN, 1, 0);
    mock_alloc_fails = true;
    poulsback_transitions_prepare();
    CHECK(!transitions && !read_transitions(&m) && strstr(m.text, "enabled 1\n"));
    mock_alloc_fails = false;
    allocs = mock_allocs;
    poulsback_transitions_prepare();
    poulsback_transitions_prepare();
    CHECK(transitions && mock_allocs == allocs + 1);
    mock_ns = 100;
    poulsback_transition(POULSBACK_TRANSITION_SUBMIT3D, 7, 3);
    mock_ns = 200;
    poulsback_transition(POULSBACK_TRANSITION_TA_START, 7, POULSBACK_TRANSITION_MK_CHAIN);
    mock_ns = 300;
    poulsback_transition(POULSBACK_TRANSITION_IRQ, 0x80004000U, 0x12345U);
    CHECK(!mock_locks_held && !read_transitions(&m) && !mock_locks_held);
    CHECK(!strcmp(m.text, "schema 1\nenabled 1\nt_ns 300\nrecords 3\nkept 3\n"
                          "0 100 submit3d 7 3\n1 200 ta_start 7 3\n2 300 irq 2147500032 9029\n"));
    /* The category off: no record, the ring kept. */
    poulsback_debug_engine_active = false;
    poulsback_transition(POULSBACK_TRANSITION_RUN, 8, 0);
    CHECK(!read_transitions(&m) && strstr(m.text, "enabled 0\n") && strstr(m.text, "records 3\n"));
    /* Full: the oldest go, each name once in range. */
    poulsback_debug_engine_active = true;
    for (u32 i = 0; i < TRANSITIONS_RECORDS + 2U; i++) {
        mock_ns = 1000 + i;
        poulsback_transition(POULSBACK_TRANSITION_RUN + i % 8U, i, i);
    }
    CHECK(!read_transitions(&m) &&
          strstr(m.text, "\nrecords 65541\nkept 65536\n5 1002 ta_end 2 2\n") &&
          strstr(m.text, "\n65540 66537 ta_start 65537 1\n") && m.text[m.used - 1] == '\n' &&
          m.used < TRANSITIONS_TEXT_BYTES);
    poulsback_debug_engine_active = false;
}

/* poulsback/hang (root only) is the engine's text alone, whatever the category, and passes on its
 * error; the category's own sections stay out of it. */
static void test_hang(void)
{
    static struct seq_file m;
    unsigned before = sections;
    CHECK(mock_hang_fops && !poulsback_debug_metrics_active);
    CHECK(!mock_hang_fops->show(&m, NULL) && !strcmp(m.text, "losses 1\n") && sections == before);
    hang_error = -ENOMEM;
    CHECK(mock_hang_fops->show(&m, NULL) == -ENOMEM);
}

int main(void)
{
    static struct poulsback_errsite plain = {.err = "-EIO", .where = "/stage/a.c:7"};
    static struct poulsback_errsite refused = {
        .err = "ret ?: -EIO", .where = "/stage/b.c:9", .refused = true};
    static struct seq_file m;

    poulsback_metrics_start();
    CHECK(mock_dir.created && mock_file_fops);

    /* Off: the state alone, no section read, no site before its first hit. */
    read_file(&m);
    CHECK(!strcmp(m.text, "schema 1\nenabled 0\nt_ns 1234\n") && !sections);

    /* A site joins at its first hit and counts whatever the category; a key
     * holds no space. */
    poulsback_errsite_note(&plain);
    poulsback_errsite_note(&plain);
    poulsback_errsite_note(&refused);
    read_file(&m);
    CHECK(!sections);
    CHECK(strstr(m.text, "errsite.a.c:7.-EIO 2\nerrsite_first_ns.a.c:7.-EIO 1234\n"));
    CHECK(strstr(m.text, "refuse.b.c:9.ret_?:_-EIO 1\nrefuse_first_ns.b.c:9.ret_?:_-EIO 1234\n"));

    /* On: the sections once each, and the same sites, each once. */
    poulsback_debug_metrics_active = true;
    poulsback_errsite_note(&plain);
    read_file(&m);
    CHECK(sections == 3 &&
          strstr(m.text,
                 "enabled 1\nt_ns 1234\nbo.used_bytes 0\ngpu.state none\nvideo.state down\n"));
    CHECK(strstr(m.text, "errsite.a.c:7.-EIO 3\n"));
    CHECK(!strstr(strstr(m.text, "errsite.a.c:7.") + 1, "errsite.a.c:7."));

    poulsback_debug_metrics_active = false;
    test_transitions();
    test_hang();
    poulsback_metrics_stop();
    CHECK(mock_dir_removed == 1 && !transitions && mock_frees == mock_allocs);
    return 0;
}
