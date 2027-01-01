// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the engine does to an SGX535, access by access: the register accesses of a set of the engine
 * suite's scenarios and of jobs of several sizes, host-driven and with the microkernel, and those
 * jobs' quads, equal to engine-sgx535.golden. A change that serves another core leaves the file as
 * it is. After a change that means to alter the SGX535's accesses, `engine-record --write FILE`
 * writes the new record.
 *
 * A line is a write (offset, value) or a read (offset). Every write stands. Of the reads between two
 * writes each register stands once and the lowest first: the number of polls is the model's, and C
 * leaves the order of reads within one statement to the compiler. Not recorded: the reads for debugfs,
 * what a read answered, delays and locks. */
#define main engine_suite
#include "test_poulsback_engine.c"
#undef main

static FILE *record;

static int by_offset(const void *a, const void *b)
{
    const u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return (x > y) - (x < y);
}

static void record_accesses(void)
{
    static u32 reads[MMIO_LOG];
    unsigned n = 0;
    for (unsigned i = 0; i <= mmio_n; i++) {
        const struct mmio *m = &mmio_log[i];
        if (i < mmio_n && !m->write) {
            if (!mmio_debugfs[i])
                reads[n++] = m->offset;
            continue;
        }
        qsort(reads, n, sizeof(reads[0]), by_offset);
        for (unsigned k = 0; k < n; k++)
            if (!k || reads[k] != reads[k - 1U])
                fprintf(record, "%04x\n", reads[k]);
        n = 0;
        if (i < mmio_n)
            fprintf(record, "%04x %08x\n", m->offset, m->value);
    }
    mmio_n = 0;
}

static void record_job(struct poulsback_engine *e, struct file_parts *f, u32 width, u32 height,
                       u32 query)
{
    struct poulsback_job *job = job3d_size(f, 1, width, height);
    const struct poulsback_mk_quad *q;
    if (query) {
        job->query_mask = query;
        if (mk)
            pack(job);
    }
    record_accesses();
    fprintf(record, "job %ux%u query %u\n", width, height, query);
    q = job->mk_quads;
    for (u32 i = 0; mk && i < job->mk_ta_quads + job->mk_r3d_quads; i++)
        fprintf(record, "quad %08x %08x %08x %08x\n", q[i].w0, q[i].w1, q[i].w2, q[i].w3);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play_3d();
    CHECK(engine_sched_done(&e->sched) == 1);
}

static void sizes(void)
{
    static const u16 size[][2] = {{64, 64}, {256, 256}, {640, 448}, {1024, 600}, {2048, 2048}};
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    for (unsigned i = 0; i < ARRAY_SIZE(size); i++)
        record_job(e, &f, size[i][0], size[i][1], i % 2 ? 5 : 0);
    close_file(&f);
    unload_clean(pages, heap);
}

/* Two spaces in turn, each with a free list of its own: a list made, the other made, the first shown
 * and loaded again, a raster-only job that hides the links, then the first space once more. The turn
 * shows the entries before the INVALDC and loads each list by what its space left. */
static void two_clients(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct file_parts a, b;
    CHECK(e != NULL);
    if (!e)
        return;
    dpm_model = true;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    run_3d_alone(e, &b);
    run_3d_alone(e, &a);
    run_ro_alone(e, &b);
    run_3d_alone(e, &a);
    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    dpm_model = false;
    unload_clean(pages, heap);
}

static const struct {
    const char *name;
    void (*run)(void);
    bool host, mk;
} scenarios[] = {
    {"overlapping jobs", test_job_3d, true, false}, /* first: it counts the jobs released */
    {"sizes", sizes, true, true},
    {"chained jobs", test_mk_chain_run, true, false}, /* it switches the microkernel on itself */
    {"2D", test_job_2d, true, false},
    {"raster-only", test_raster_only, true, true},
    {"out of memory", test_oom, true, true},
    {"split, whole scene", test_split_whole, true, true},
    {"split, partial renders", test_split_partial, true, true},
    {"power-down", test_idle_power, true, true},
    {"recovery after a timeout", test_recover_timeout, true, true},
    {"recovery after a fault", test_recover_fault, true, true},
    {"recovery with late faults", test_recover_drain, true, true},
    {"two clients", two_clients, true, false},
};

static void run(void (*wrapper)(void (*)(void)), unsigned i)
{
    record_accesses();
    fprintf(record, "== %s%s\n", scenarios[i].name, wrapper ? ", microkernel" : "");
    if (wrapper)
        wrapper(scenarios[i].run);
    else
        scenarios[i].run();
    record_accesses();
}

/* The first line in which the record and the golden file part, below its scenario. */
static void compare(FILE *golden)
{
    char want[128], got[128], scenario[128] = "";
    unsigned line = 0;
    bool more, same;
    rewind(record);
    do {
        const bool a = fgets(want, sizeof(want), golden), b = fgets(got, sizeof(got), record);
        line++;
        more = a && b;
        same = a == b && (!a || !strcmp(want, got));
        if (more && got[0] == '=')
            memcpy(scenario, got, sizeof(got));
        if (!same)
            printf("line %u, in %s  golden %s  record %s", line, scenario, a ? want : "(end)\n",
                   b ? got : "(end)\n");
    } while (more && same);
    CHECK(same);
}

int main(int argc, char **argv)
{
    const bool write = argc == 3 && !strcmp(argv[1], "--write");
    FILE *golden = write ? NULL : fopen(ENGINE_GOLDEN, "r");
    record = write ? fopen(argv[2], "w") : tmpfile();
    if (!record || (!write && !golden)) {
        perror(write ? argv[2] : ENGINE_GOLDEN);
        return 2;
    }
    mk = gpu_recovery = false;
    mmio_log_hook = record_accesses;
    for (unsigned i = 0; i < ARRAY_SIZE(scenarios); i++) {
        if (scenarios[i].host)
            run(NULL, i);
        if (scenarios[i].mk)
            run(with_mk, i);
    }
    if (golden) {
        compare(golden);
        fclose(golden);
    }
    CHECK(!ferror(record) && !fclose(record));
    printf("engine-record: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
