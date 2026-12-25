// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* cpu_power_control (poulsback_cpu_power_control.c) on CPU stand-ins (cpu-mocks): off, on
 * another CPU or before a write it writes no MSR; an accepted voltage reaches the P-state
 * table and IA32_PERF_CTL of every CPU with the ratio and the other bits kept, a refused one
 * reaches neither; a switch that wrote an old word is corrected; a table that is not the
 * accepted one, or that another driver or an I/O port uses, is left alone; a table read again
 * from _PSS gets the words back; bit 17 of IA32_MISC_ENABLE follows external_prochot alone;
 * the stop and a CPU going down put back what the BIOS set; a start that fails leaves nothing.
 * The voltage policy itself is cpu-power-control-table's. */
#include "../../kernel/cpu/poulsback_cpu_power_control.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "cpu-power-control check %u line %d: %s\n", checks, __LINE__, #x);     \
        }                                                                                          \
    } while (0)

/* The VAIO P's table: 1600, 1333, 1066 and 800 MHz. */
#define STATES 4u
static const u16 bios[STATES] = {0x0c1f, 0x0a19, 0x0812, 0x060b};
static const u16 mhz[STATES] = {1600, 1333, 1066, 800};
/* Bits beside the word and the switch, which every write keeps. */
#define CTL_REST 0x0000000100000000ULL
#define MISC_REST 0x0000000000850088ULL
#define PROCHOT CPU_POWER_BD_PROCHOT

static struct acpi_processor_px px[MOCK_CPUS][STATES];
static struct acpi_processor_performance perf[MOCK_CPUS];
static struct acpi_processor cpus[MOCK_CPUS];
static struct cpufreq_policy policy[MOCK_CPUS];

static void read_pss(unsigned int table)
{
    for (u32 i = 0; i < STATES; i++)
        px[table][i] = (struct acpi_processor_px){mhz[i], bios[i], bios[i]};
}

static bool table_is(unsigned int table, u16 a, u16 b, u16 c, u16 d)
{
    const u16 want[STATES] = {a, b, c, d};

    for (u32 i = 0; i < STATES; i++)
        if (px[table][i].control != want[i] || px[table][i].status != want[i])
            return false;
    return true;
}

static bool ctl_is(unsigned int cpu, u16 word)
{
    return mock_cpus[cpu].perf_ctl == (CTL_REST | word);
}

/* A boot: both CPUs under one policy, the first at the top state, the second at the bottom. */
static void boot(void)
{
    memset(mock_cpus, 0, sizeof(mock_cpus));
    for (unsigned int cpu = 0; cpu < MOCK_CPUS; cpu++) {
        mock_cpus[cpu].perf_status = 0x060b0c1f00000000ULL;
        mock_cpus[cpu].perf_ctl = CTL_REST | bios[cpu ? 3 : 0];
        mock_cpus[cpu].misc_enable = MISC_REST | PROCHOT;
        read_pss(cpu);
        perf[cpu] =
            (struct acpi_processor_performance){STATES, {ACPI_ADR_SPACE_FIXED_HARDWARE}, px[cpu]};
        cpus[cpu].performance = &perf[cpu];
        policy[cpu] = (struct cpufreq_policy){.cpu = cpu, .governor = &policy};
        processors[cpu] = NULL;
        mock_policy_of[cpu] = &policy[0];
    }
    processors[0] = &cpus[0];
    policy[0].cpus[0] = policy[0].related_cpus[0] = 3;
    mock_driver = "acpi-cpufreq";
    mock_vfm = INTEL_ATOM_BONNELL;
    mock_perf_writes = mock_misc_writes = 0;
    mock_start_fails = 0;
    mock_in_wait = NULL;
    /* The module's own state as it loads. */
    cpu_power_control_enabled = true;
    cpu_power_bios = (struct cpu_power_table){0};
    memset(cpu_power_written, 0, sizeof(cpu_power_written));
    memset(cpu_power_vid, 0, sizeof(cpu_power_vid));
    cpu_power_ceiling = CPU_POWER_NONE;
    cpu_power_touched = cpu_power_prochot_off = false;
}

/* A second policy with its own table for the second CPU. */
static void split_policies(void)
{
    processors[1] = &cpus[1];
    policy[0].cpus[0] = policy[0].related_cpus[0] = 1;
    policy[1].cpus[0] = policy[1].related_cpus[0] = 2;
    mock_policy_of[1] = &policy[1];
}

static void clean(void)
{
    CHECK(!mock_bad && !mock_hotplug_locked && !mock_module_locked && !mock_policy_locked);
    CHECK(!mock_allocs && !mock_policy_refs && !mock_cpu_root.refs);
    mock_bad = 0;
}

static void stopped(void)
{
    CHECK(!mock_group && !mock_dir.refs && !mock_notifier && !mock_cpu_online);
    CHECK(!cpu_power_work.queued);
    clean();
}

/* The start, with the work its online callbacks queued. */
static void start(void)
{
    poulsback_cpu_power_control_start();
    CHECK(mock_group && mock_notifier && mock_cpu_online && cpu_power_work.queued);
    cpu_power_work.queued = false;
    cpu_power_work.fn(&cpu_power_work);
    clean();
}

static void stop(void)
{
    poulsback_cpu_power_control_stop();
    stopped();
}

static struct kobj_attribute *file(const char *name)
{
    for (int i = 0; mock_group && mock_group->attrs[i]; i++)
        if (!strcmp(mock_group->attrs[i]->name, name) &&
            mock_group->is_visible(&mock_dir, mock_group->attrs[i], i))
            return (struct kobj_attribute *)mock_group->attrs[i];
    return NULL;
}

static int store(const char *name, const char *text)
{
    const int ret = (int)file(name)->store(&mock_dir, file(name), text, strlen(text));

    clean();
    return ret == (int)strlen(text) ? 0 : ret;
}

static bool shows(const char *name, const char *text)
{
    static char page[PAGE_SIZE];
    const ssize_t n = file(name)->show(&mock_dir, file(name), page);

    clean();
    return n == (ssize_t)strlen(text) && !memcmp(page, text, (size_t)n);
}

static void left_alone(void)
{
    CHECK(!cpu_power_control_enabled); /* the parameter as the module loads */
    boot();
    cpu_power_control_enabled = false;
    poulsback_cpu_power_control_start();
    stopped();
    boot();
    mock_vfm = 99;
    poulsback_cpu_power_control_start();
    stopped();
    boot();
    mock_vfm = INTEL_ATOM_BONNELL_MID;
    start();
    CHECK(shows("pstates", "1600000 1100.0 1100.0\n1333000 1025.0 1025.0\n"
                           "1066000 937.5 937.5\n800000 850.0 850.0\n"));
    CHECK(shows("voltage_max_mV", "0\n") && shows("external_prochot", "1\n"));
    stop();
    CHECK(!mock_perf_writes && !mock_misc_writes && table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
}

static void voltages(void)
{
    boot();
    start();
    CHECK(!store("voltage_max_mV", "950\n") && shows("voltage_max_mV", "950.0\n"));
    CHECK(table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    CHECK(ctl_is(0, 0x0c13) && ctl_is(1, 0x060b) && mock_perf_writes == 1);
    CHECK(shows("pstates", "1600000 1100.0 950.0\n1333000 1025.0 950.0\n"
                           "1066000 937.5 937.5\n800000 850.0 850.0\n"));
    CHECK(!store("pstate_mV", "1066000 900") && table_is(0, 0x0c13, 0x0a13, 0x080f, 0x060b));
    /* Below the chip's lowest, above the BIOS, no such state, not a number: nothing moves. */
    mock_perf_writes = 0;
    CHECK(store("voltage_max_mV", "837.5") == -EINVAL && store("voltage_max_mV", "5") == -EINVAL);
    CHECK(store("pstate_mV", "1066000 950") == -EINVAL);
    CHECK(store("pstate_mV", "1200000 900") == -EINVAL);
    CHECK(store("pstate_mV", "1066000") == -EINVAL && store("voltage_max_mV", "x") == -EINVAL);
    CHECK(!mock_perf_writes && table_is(0, 0x0c13, 0x0a13, 0x080f, 0x060b));
    CHECK(shows("voltage_max_mV", "950.0\n"));
    /* The ceiling and a state's request stand apart: a new ceiling, none, and a lower one. */
    CHECK(!store("voltage_max_mV", "1000") && table_is(0, 0x0c17, 0x0a17, 0x080f, 0x060b));
    CHECK(!store("voltage_max_mV", "0") && table_is(0, 0x0c1f, 0x0a19, 0x080f, 0x060b));
    CHECK(shows("voltage_max_mV", "0\n") && ctl_is(0, 0x0c1f));
    CHECK(!store("voltage_max_mV", "950") && table_is(0, 0x0c13, 0x0a13, 0x080f, 0x060b));
    /* One request cleared, then all. */
    CHECK(!store("pstate_mV", "1066000 0") && table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    CHECK(!store("pstate_mV", "1600000 1000") && table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    CHECK(!store("pstate_mV", "reset\n") && table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
    CHECK(ctl_is(0, 0x0c1f) && ctl_is(1, 0x060b) && shows("voltage_max_mV", "0\n"));
    /* Without a running governor the table changes and the CPUs wait for their next switch. */
    policy[0].governor = NULL;
    mock_perf_writes = 0;
    CHECK(!store("voltage_max_mV", "950") && table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    CHECK(!mock_perf_writes);
    stop();
}

/* A switch to 1333 MHz that read the BIOS word before the edit. */
static void late_switch(void)
{
    mock_cpus[1].perf_ctl = CTL_REST | bios[1];
}

static void switch_race(void)
{
    boot();
    start();
    mock_in_wait = late_switch;
    CHECK(!store("voltage_max_mV", "950") && ctl_is(0, 0x0c13) && ctl_is(1, 0x0a13));
    mock_in_wait = NULL;
    stop();
    CHECK(ctl_is(0, 0x0c1f) && ctl_is(1, 0x0a19) && table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
}

static void other_tables(void)
{
    static struct acpi_processor_px longer[CPU_POWER_MAX_STATES + 1];

    /* The second CPU's own table differs: only the first CPU's is lowered. */
    boot();
    split_policies();
    px[1][1].control = px[1][1].status = 0x0a18;
    px[1][2].control = px[1][2].status = 0x0811;
    start();
    mock_cpus[1].perf_ctl = CTL_REST | 0x0c1f;
    CHECK(!store("voltage_max_mV", "950") && table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    CHECK(table_is(1, 0x0c1f, 0x0a18, 0x0811, 0x060b) && ctl_is(0, 0x0c13) && ctl_is(1, 0x0c1f));
    /* pstates shows the tables themselves, and of words that differ the higher voltage. */
    CHECK(shows("pstates", "1600000 1100.0 1100.0\n1333000 1025.0 1012.5\n"
                           "1066000 937.5 937.5\n800000 850.0 850.0\n"));
    stop();
    /* No accepted table: no request is either. */
    for (int i = 0; i < 7; i++) {
        boot();
        if (i == 0)
            mock_driver = "p4-clockmod";
        if (i == 1)
            perf[0].control_register.space_id = ACPI_ADR_SPACE_SYSTEM_IO;
        if (i == 2)
            px[0][2].status = 0x0811;
        if (i == 3)
            mock_cpus[1].perf_status = 0x060b0c1e00000000ULL; /* another top word */
        if (i == 4)
            processors[0] = NULL;
        if (i == 5)
            px[0][0].control = px[0][0].status = 0x10c1f;
        if (i == 6)
            perf[0] = (struct acpi_processor_performance){
                CPU_POWER_MAX_STATES + 1, {ACPI_ADR_SPACE_FIXED_HARDWARE}, longer};
        start();
        CHECK(store("voltage_max_mV", "950") == -ENODEV && shows("pstates", ""));
        CHECK(store("pstate_mV", "reset") == -ENODEV && !mock_perf_writes);
        CHECK(store("pstate_mV", "1600000 1000") == -EINVAL);
        stop();
        CHECK(!mock_perf_writes);
    }
}

static void hotplug(void)
{
    boot();
    start();
    CHECK(!store("voltage_max_mV", "950") && !store("external_prochot", "0"));
    /* Down: the BIOS's bit 17. Up: cleared again, and _PSS read anew gets the words back. */
    CHECK(!mock_hotplug(1, mock_cpu_offline));
    CHECK(mock_cpus[1].misc_enable == (MISC_REST | PROCHOT));
    mock_cpus[1].offline = true;
    CHECK(shows("external_prochot", "0\n"));
    mock_cpus[1].offline = false;
    read_pss(0);
    mock_cpus[1].perf_ctl = CTL_REST | bios[0];
    CHECK(!mock_hotplug(1, mock_cpu_online) && mock_cpus[1].misc_enable == MISC_REST);
    CHECK(cpu_power_work.queued && table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
    cpu_power_work.queued = false;
    cpu_power_work.fn(&cpu_power_work);
    CHECK(table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b) && ctl_is(0, 0x0c13) && ctl_is(1, 0x0c13));
    /* A new policy, under the rwsem its caller holds: before its governor starts. */
    read_pss(0);
    down_write(&policy[0].rwsem);
    mock_notifier->notifier_call(mock_notifier, CPUFREQ_REMOVE_POLICY, &policy[0]);
    CHECK(table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
    mock_notifier->notifier_call(mock_notifier, CPUFREQ_CREATE_POLICY, &policy[0]);
    up_write(&policy[0].rwsem);
    CHECK(table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b));
    /* The stop drops the work a CPU's return has just queued. */
    CHECK(!mock_hotplug(1, mock_cpu_online) && cpu_power_work.queued);
    stop();
    for (unsigned int cpu = 0; cpu < MOCK_CPUS; cpu++)
        CHECK(ctl_is(cpu, 0x0c1f) && mock_cpus[cpu].misc_enable == (MISC_REST | PROCHOT));
    CHECK(table_is(0, 0x0c1f, 0x0a19, 0x0812, 0x060b));
}

static void prochot(void)
{
    boot();
    start();
    CHECK(!store("external_prochot", "0") && shows("external_prochot", "0\n"));
    CHECK(mock_cpus[0].misc_enable == MISC_REST && mock_cpus[1].misc_enable == MISC_REST);
    CHECK(store("external_prochot", "x") == -EINVAL && mock_misc_writes == 2);
    CHECK(!store("external_prochot", "0") && mock_misc_writes == 2);
    mock_cpus[1].misc_enable |= PROCHOT;
    CHECK(shows("external_prochot", "mixed\n"));
    CHECK(!store("external_prochot", "1") && shows("external_prochot", "1\n"));
    CHECK(!mock_perf_writes);
    stop();
    /* A CPU the BIOS left without the bit, or without the register: no switch. */
    for (int i = 0; i < 2; i++) {
        boot();
        mock_cpus[1].misc_enable = MISC_REST;
        mock_cpus[1].no_misc_enable = i;
        start();
        CHECK(!file("external_prochot") && file("pstates"));
        CHECK(!mock_hotplug(1, mock_cpu_offline));
        stop();
        CHECK(!mock_misc_writes);
    }
}

static void start_failures(void)
{
    for (int step = MOCK_KOBJECT; step <= MOCK_HOTPLUG; step++) {
        boot();
        mock_start_fails = step;
        poulsback_cpu_power_control_start();
        stopped();
        stop();
        CHECK(!mock_perf_writes && !mock_misc_writes);
    }
}

/* Without memory for a mask the request is kept and a later pass applies it. */
static void no_memory(void)
{
    boot();
    start();
    mock_alloc_fails = true;
    CHECK(!store("voltage_max_mV", "950") && !mock_perf_writes);
    CHECK(file("pstates")->show(&mock_dir, file("pstates"), NULL) == -ENOMEM);
    mock_alloc_fails = false;
    cpu_power_work.fn(&cpu_power_work);
    CHECK(table_is(0, 0x0c13, 0x0a13, 0x0812, 0x060b) && ctl_is(0, 0x0c13));
    stop();
}

int main(void)
{
    left_alone();
    voltages();
    switch_race();
    other_tables();
    hotplug();
    prochot();
    start_failures();
    no_memory();
    printf("cpu-power-control: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
