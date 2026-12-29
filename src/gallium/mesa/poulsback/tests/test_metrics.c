// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Run metrics over a fake buffer domain: swap timing without a clock. */
#include "poulsback_metrics.c"
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

bool poulsback_resource_buffer_counts(struct pipe_screen *screen, struct poulsback_slab_stats *out)
{
    if (!screen)
        return false;
    *out = (struct poulsback_slab_stats){
        .kept_bytes = 3u << 20, .reclaim_bytes = 2u << 20, .pot_hits = 42u, .pot_rebuilds = 5u};
    return true;
}

int main(void)
{
    uint32_t worst, p99;
    uint64_t now = 1000000u;

    /* No gaps yet: the first swap has none. */
    note_swap(now);
    window_gaps(&worst, &p99);
    CHECK(frames == 1 && !worst && !p99 && !stalls);
    /* 98 gaps of 2 ms, one of 50 ms, one just short of a stall: the 99th of 100 is the 50 ms. */
    for (unsigned i = 0; i < 98u; i++)
        note_swap(now += 2000u);
    note_swap(now += 50000u);
    note_swap(now += STALL_US - 1u);
    window_gaps(&worst, &p99);
    CHECK(frames == 101 && !stalls && worst == STALL_US - 1u && p99 == 50000u);
    note_swap(now += STALL_US);
    CHECK(stalls == 1 && worst_us == STALL_US);

    /* A site names each errno once, then its count at each power of ten. */
    FILE *log = tmpfile();
    const int console = dup(2);
    CHECK(log && console >= 0 && dup2(fileno(log), 2) == 2);
    for (unsigned i = 0; i < 1000u; i++)
        CHECK(POULSBACK_REFUSED(-ENOMEM) == -ENOMEM);
    CHECK(POULSBACK_REFUSED(-EIO) == -EIO);
    CHECK(dup2(console, 2) == 2);
    rewind(log);
    char logged[512];
    size_t logged_bytes = fread(logged, 1, sizeof(logged) - 1u, log);
    logged[logged_bytes] = 0;
    CHECK(strstr(logged, "poulsback: refused (-12) in main:"));
    CHECK(strstr(logged, ", 10 calls here\n") && strstr(logged, ", 100 calls here\n"));
    CHECK(strstr(logged, ", 1000 calls here\n") && !strstr(logged, ", 11 calls"));
    CHECK(strstr(logged, "poulsback: refused (-5) in main:") && refused[ENOMEM] == 1000);
    CHECK(refused[EIO] == 1);
    /* With POULSBACK_TRACE=1 each part rendered whole is named with its count, and a taken one
     * prints nothing. The trace reads its variable once a process, so a child that sets it
     * before the first trace point shows this; the silent case below is this process's. */
    FILE *trace_log = tmpfile();
    CHECK(trace_log);
    const pid_t traced = fork();
    CHECK(traced >= 0);
    if (!traced) {
        if (setenv("POULSBACK_TRACE", "1", 1) || dup2(fileno(trace_log), 2) != 2)
            _exit(2);
        poulsback_metrics_region(true);
        poulsback_metrics_region(false);
        poulsback_metrics_region(true);
        /* a decline is named at its first and every tenfold count */
        for (unsigned i = 0; i < 12u; i++)
            poulsback_metrics_region_declined(POULSBACK_REGION_DECLINE_ZS_LOAD);
        _exit(region_parts[0] == 1u && region_parts[1] == 2u &&
                      region_declined[POULSBACK_REGION_DECLINE_ZS_LOAD] == 12u
                  ? 0
                  : 3);
    }
    int traced_status;
    CHECK(waitpid(traced, &traced_status, 0) == traced && WIFEXITED(traced_status) &&
          !WEXITSTATUS(traced_status));
    rewind(trace_log);
    logged_bytes = fread(logged, 1, sizeof(logged) - 1u, trace_log);
    logged[logged_bytes] = 0;
    CHECK(!strcmp(logged, "poulsback trace: region frame part rendered whole, 1 times\n"
                          "poulsback trace: region frame part rendered whole, 2 times\n"
                          "poulsback trace: region frame part declined (zs_load), 1 times\n"
                          "poulsback trace: region frame part declined (zs_load), 10 times\n") &&
          !fclose(trace_log));
    /* Region parts are counted, whole or taken, and print nothing without POULSBACK_TRACE. */
    FILE *region_log = tmpfile();
    CHECK(!unsetenv("POULSBACK_TRACE") && region_log && dup2(fileno(region_log), 2) == 2);
    for (unsigned i = 0; i < 12u; i++)
        poulsback_metrics_region(true);
    for (unsigned i = 0; i < 30u; i++)
        poulsback_metrics_region(false);
    CHECK(dup2(console, 2) == 2);
    rewind(region_log);
    CHECK(!fread(logged, 1, sizeof(logged) - 1u, region_log) && !fclose(region_log));
    CHECK(region_parts[0] == 30u && region_parts[1] == 12u);
    poulsback_metrics_region_declined(POULSBACK_REGION_DECLINE_COLOUR);
    poulsback_metrics_region_declined(POULSBACK_REGION_DECLINE_FORMAT);
    poulsback_metrics_region_declined(POULSBACK_REGION_DECLINE_FORMAT);
    for (unsigned i = 0; i < 5u; i++)
        poulsback_metrics_zfree(i == 4u);
    CHECK(zfree_parts[0] == 4u && zfree_parts[1] == 1u);
    poulsback_metrics_texture_room(false);
    poulsback_metrics_texture_room(true);
    poulsback_metrics_texture_room(true);
    poulsback_metrics_mixed_frame();
    poulsback_metrics_mixed_frame();
    poulsback_metrics_mixed_frame();
    CHECK(mixed_frames == 3u);
    /* A truncated draw counts each time; its program is named once on stderr. */
    FILE *truncation_log = tmpfile();
    CHECK(truncation_log && dup2(fileno(truncation_log), 2) == 2);
    poulsback_metrics_loop_truncated("fragment program a (source 01020304)");
    poulsback_metrics_loop_truncated("fragment program a (source 01020304)");
    poulsback_metrics_loop_truncated("vertex program b (source 05060708)");
    fflush(stderr);
    CHECK(dup2(console, 2) == 2);
    rewind(truncation_log);
    const size_t truncation_bytes = fread(logged, 1, sizeof(logged) - 1u, truncation_log);
    logged[truncation_bytes] = 0;
    CHECK(!fclose(truncation_log) && loop_truncated == 3u &&
          !strcmp(logged, "poulsback: loop truncated at its round cap: fragment program a (source "
                          "01020304) (counted in loop_truncated)\n"
                          "poulsback: loop truncated at its round cap: vertex program b (source "
                          "05060708) (counted in loop_truncated)\n"));
    /* A body compiled without its witness counts each time. */
    poulsback_metrics_loop_unwitnessed();
    poulsback_metrics_loop_unwitnessed();
    CHECK(loop_unwitnessed == 2u);
    poulsback_metrics_work_given_up();
    /* A refusal counts by errno; a value that is no errno has its own slot. */
    poulsback_metrics_refused(-ENOSPC);
    poulsback_metrics_refused(-ENOSPC);
    poulsback_metrics_refused(7);
    CHECK(refused[ENOSPC] == 2 && refused[0] == 1);

    /* The emitted line: one object, the buffer keys only with a readable screen. */
    char line[LINE_BYTES];
    size_t bytes = format_sample(line, NULL, 5u, true);
    line[bytes] = 0;
    CHECK(!strncmp(line, "{\"frame\":102,\"t_us\":5,", 22) && !strstr(line, "slab_kept_bytes"));
    CHECK(strstr(line, "\"refused_e28\":2,") && strstr(line, "\"refused_total\":1004,"));
    CHECK(strstr(line, "\"frame_stalls\":1,\"final\":1}\n") && !gap_count);
    CHECK(strstr(line, "\"region_parts\":30,\"region_whole\":12,\"region_declined_colour\":1,"
                       "\"region_declined_zs_load\":0,\"region_declined_mixed\":0,"
                       "\"region_declined_msaa\":0,\"region_declined_twiddled\":0,"
                       "\"region_declined_offset\":0,\"region_declined_pitch\":0,"
                       "\"region_declined_format\":2,\"zfree_parts\":4,\"zfree_whole\":1,"
                       "\"texture_room_holds\":1,\"texture_room_deleted\":2,\"mixed_frames\":3,"
                       "\"loop_truncated\":3,\"loop_unwitnessed\":2,\"work_given_up\":1,"));
    bytes = format_sample(line, (struct pipe_screen *)line, 6u, false);
    line[bytes] = 0;
    CHECK(strstr(line, "\"slab_kept_bytes\":3145728,\"slab_reclaim_bytes\":2097152,"));
    CHECK(strstr(line, "\"pot_hits\":42,\"pot_rebuilds\":5,"));

    /* Inactive: route counters and clocks count nothing and print nothing. */
    poulsback_metrics_state = 0;
    poulsback_metrics_draws(1, 3);
    poulsback_metrics_sampled(12, true, 1, 3);
    poulsback_metrics_compiled(POULSBACK_METRICS_FS_BODY);
    CHECK(!poulsback_metrics_clock() && !gpu_draws && !sampled_draws[12][0]);
    bytes = format_sample(line, NULL, 7u, false);
    line[bytes] = 0;
    CHECK(!strstr(line, "draws_gpu") && !strstr(line, "sampled_") && !strstr(line, "compiles"));
    /* Active: per route and per stage. */
    poulsback_metrics_state = 1;
    poulsback_metrics_draws(1, 36);
    poulsback_metrics_draws(1, 6);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_UPLOAD, 0);
    CHECK(!stage_calls[POULSBACK_METRICS_NS_UPLOAD]);
    uint64_t start = poulsback_metrics_clock();
    CHECK(start);
    poulsback_metrics_elapsed(POULSBACK_METRICS_NS_FRAME_WRITER, start);
    CHECK(stage_calls[POULSBACK_METRICS_NS_FRAME_WRITER] == 1);
    poulsback_metrics_rename(POULSBACK_METRICS_RENAMED, 4096);
    poulsback_metrics_rename(POULSBACK_METRICS_RENAME_SIZE, 0);
    poulsback_metrics_texture_move(false, 8192);
    poulsback_metrics_texture_move(false, 4096);
    poulsback_metrics_texture_move(true, 4096);
    poulsback_metrics_shadow_copy(262144);
    poulsback_metrics_shadow_copy(65536);
    /* The linear coordinate bias per unit: taken, none, link refusals, USE maps. */
    poulsback_metrics_bias(POULSBACK_METRICS_BIAS_VERTEX, 2);
    poulsback_metrics_bias(POULSBACK_METRICS_BIAS_NONE, 1);
    poulsback_metrics_bias(POULSBACK_METRICS_BIAS_MAP, 1);
    /* Backend compiles on the draw path: fragment bodies and vertex links, apart. */
    poulsback_metrics_compiled(POULSBACK_METRICS_FS_BODY);
    poulsback_metrics_compiled(POULSBACK_METRICS_FS_BODY);
    poulsback_metrics_compiled(POULSBACK_METRICS_VS_LINK);
    /* Sampled units per hardware format (DOUTT1's five bits); the USE's filter is a subset. */
    poulsback_metrics_sampled(12, false, 1, 36);
    poulsback_metrics_sampled(12, true, 2, 6);
    poulsback_metrics_sampled(0, false, 1, 4);
    bytes = format_sample(line, NULL, 8u, false);
    line[bytes] = 0;
    CHECK(strstr(line, "\"sampled_draws_f0\":1,\"sampled_vertices_f0\":4,\"use_filter_draws_f0\":0,"
                       "\"use_filter_vertices_f0\":0,\"sampled_draws_f12\":3,"
                       "\"sampled_vertices_f12\":42,\"use_filter_draws_f12\":2,"
                       "\"use_filter_vertices_f12\":6,"));
    CHECK(!strstr(line, "_f5\""));
    CHECK(strstr(line, "\"draws_gpu\":2,\"vertices_gpu\":42,\"cpu_ns_vertex_gpu\":"));
    CHECK(strstr(line, "\"texture_renames\":1,\"rename_flush_busy\":0,\"rename_flush_size\":1,"));
    CHECK(strstr(line,
                 "\"rename_flush_other\":0,\"shadow_retires\":0,\"texture_renamed_bytes\":4096,"
                 "\"shadow_copies\":2,\"shadow_copy_bytes\":327680,"
                 "\"texture_moves\":2,\"texture_returns\":1,\"texture_moved_bytes\":12288,"
                 "\"texture_returned_bytes\":4096,"));
    CHECK(strstr(line, "\"cpu_calls_frame_writer\":1,") && strstr(line, "\"cpu_ns_upload\":0,"));
    CHECK(strstr(line, "\"fs_body_compiles\":2,\"vs_links\":1,"));
    CHECK(strstr(line, "\"bias_vertex\":2,\"bias_none\":1,\"bias_link\":0,\"bias_map\":1,"));
    CHECK(line[bytes - 1] == '\n' && line[bytes - 2] == '}');
    /* Exercise the public file and swap path, including the final sample. */
    char directory[] = "/tmp/poulsback-metrics-test-XXXXXX", base[256], path[288];
    CHECK(mkdtemp(directory));
    CHECK(snprintf(base, sizeof(base), "%s/metrics", directory) > 0);
    CHECK(setenv("POULSBACK_METRICS", base, 1) == 0);
    poulsback_metrics_bind((struct pipe_screen *)line, true);
    CHECK(output >= 0);
    /* a second screen: sampled while it lives, then the first again (not none) */
    {
        struct pipe_screen *other = (struct pipe_screen *)base;
        poulsback_metrics_bind(other, true);
        CHECK(bound_count == 2u && bound[1] == other);
        poulsback_metrics_bind(other, false);
        CHECK(bound_count == 1u && bound[0] == (struct pipe_screen *)line);
        poulsback_metrics_bind((struct pipe_screen *)line, true);
        CHECK(bound_count == 1u);
    }
    poulsback_metrics_skipped(POULSBACK_METRICS_DRAW, "a test reason");
    /* per kind and reason: a reason seen again (another buffer, the same text) adds to its row */
    {
        char again[] = "a test reason";
        poulsback_metrics_skipped(POULSBACK_METRICS_BLIT, again);
        poulsback_metrics_skipped(POULSBACK_METRICS_BLIT, again);
        CHECK(skip_reasons == 2 && skip_reason[0].what == POULSBACK_METRICS_DRAW &&
              skip_reason[0].count == 1 && skip_reason[1].what == POULSBACK_METRICS_BLIT &&
              skip_reason[1].count == 2 && !strcmp(skip_reason[1].why, "a test reason"));
    }
    while (frames % GAP_WINDOW != 0)
        poulsback_metrics_swap((struct pipe_screen *)line);
    poulsback_metrics_sample((struct pipe_screen *)line);
    poulsback_metrics_bind((struct pipe_screen *)line, false);
    sample_at_exit();
    CHECK(close(output) == 0);
    output = -1;
    CHECK(snprintf(path, sizeof(path), "%s.%ld", base, (long)getpid()) > 0);
    FILE *samples = fopen(path, "r");
    CHECK(samples);
    char record[LINE_BYTES];
    unsigned records = 0, final = 0;
    while (fgets(record, sizeof(record), samples)) {
        CHECK(strstr(record, "\"skipped_draws\":1,"));
        records++;
        final += strstr(record, "\"final\":1}") != NULL;
    }
    CHECK(records == 3 && final == 1 && fclose(samples) == 0);
    CHECK(unlink(path) == 0 && rmdir(directory) == 0);
    /* no reason, a long reason (rows match on its first 95 characters), the cap of 32 rows: a
     * 33rd reason counts only in its kind's total; then the exit lines */
    {
        char a[128], b[128], line_text[160], lines[4096] = "";
        poulsback_metrics_skipped(POULSBACK_METRICS_CLEAR, NULL);
        CHECK(skip_reasons == 3 && !strcmp(skip_reason[2].why, "no reason"));
        memset(a, 'x', sizeof(a) - 1u), a[sizeof(a) - 1u] = 0;
        memcpy(b, a, sizeof(b)), b[100] = 'y';
        poulsback_metrics_skipped(POULSBACK_METRICS_DRAW, a);
        poulsback_metrics_skipped(POULSBACK_METRICS_DRAW, b);
        CHECK(skip_reasons == 4 && skip_reason[3].count == 2 && strlen(skip_reason[3].why) == 95);
        for (unsigned i = skip_reasons; i < SKIP_REASONS; i++) {
            CHECK(snprintf(line_text, sizeof(line_text), "reason %u", i) > 0);
            poulsback_metrics_skipped(POULSBACK_METRICS_PROGRAM, line_text);
        }
        CHECK(skip_reasons == SKIP_REASONS);
        poulsback_metrics_skipped(POULSBACK_METRICS_PROGRAM, "one reason too many");
        CHECK(skip_reasons == SKIP_REASONS &&
              skipped[POULSBACK_METRICS_PROGRAM] == SKIP_REASONS - 3u);
        FILE *f = tmpfile();
        CHECK(f);
        skip_lines(f);
        rewind(f);
        CHECK(fread(lines, 1, sizeof(lines) - 1u, f) > 0 && fclose(f) == 0);
        CHECK(strstr(lines, "poulsback: skipped_draws 3 in this client\n"));
        CHECK(strstr(lines, "poulsback: programs_refused 29 in this client\n"));
        CHECK(strstr(lines, "poulsback: skipped_blits 2: a test reason\n"));
        CHECK(strstr(lines, "poulsback: skipped_clears 1: no reason\n"));
        CHECK(strstr(lines, "poulsback: programs_refused 1: reason 31\n"));
        CHECK(!strstr(lines, "one reason too many"));
    }
    printf("poulsback-metrics: PASS\n");
    return 0;
}
