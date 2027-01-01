// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for poulsback_cpu_power_control.c: two CPUs with their own MSRs,
 * the policies and P-state tables acpi-cpufreq registers, the hotplug state, the
 * policy notifier, one sysfs group and one work item. An MSR is reached only on its
 * own CPU; a table word is written only under the policy's rwsem and the module's
 * lock, and the locks nest in the order the file states. */
#ifndef CPU_KERNEL_MOCKS_H
#define CPU_KERNEL_MOCKS_H

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef unsigned short umode_t;
#define BIT_ULL(n) (1ULL << (n))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define GFP_KERNEL 0
#define PAGE_SIZE 4096
#define pr_warn(...) ((void)0)
#define pr_warn_once(...) ((void)0)
#define module_param_named(name, value, type, perm) _Static_assert((perm) == 0444, #name)
#define MODULE_PARM_DESC(name, text) _Static_assert(sizeof(text) > 1, #name)

static unsigned int mock_bad; /* a broken rule of the kernel's; 0 at the end */

/* Locks: held or not, in the order hotplug, policy, module. */
struct mutex {
    bool held;
};
struct rw_semaphore {
    bool write, read;
};
static int mock_hotplug_locked;
static bool mock_module_locked, mock_policy_locked;
#define DEFINE_MUTEX(name) struct mutex name
static inline void mutex_lock(struct mutex *m)
{
    mock_bad += m->held;
    m->held = mock_module_locked = true;
}
static inline void mutex_unlock(struct mutex *m)
{
    mock_bad += !m->held;
    m->held = mock_module_locked = false;
}
static inline void down_write(struct rw_semaphore *s)
{
    mock_bad += s->write || s->read || mock_module_locked;
    s->write = mock_policy_locked = true;
}
static inline void up_write(struct rw_semaphore *s)
{
    mock_bad += !s->write;
    s->write = mock_policy_locked = false;
}
static inline void down_read(struct rw_semaphore *s)
{
    mock_bad += s->write || s->read || mock_module_locked;
    s->read = true;
}
static inline void up_read(struct rw_semaphore *s)
{
    mock_bad += !s->read;
    s->read = false;
}
static inline void cpus_read_lock(void)
{
    mock_bad += mock_hotplug_locked || mock_policy_locked || mock_module_locked;
    mock_hotplug_locked++;
}
static inline void cpus_read_unlock(void)
{
    mock_hotplug_locked--;
}
#define WRITE_ONCE(x, v) ((void)(mock_bad += !mock_policy_locked || !mock_module_locked), (x) = (v))

/* The CPUs. */
#define MOCK_CPUS 2u
#define MSR_IA32_PERF_STATUS 0x198
#define MSR_IA32_PERF_CTL 0x199
#define MSR_IA32_MISC_ENABLE 0x1a0
struct mock_cpu {
    u64 perf_status, perf_ctl, misc_enable;
    bool offline, no_misc_enable;
};
static struct mock_cpu mock_cpus[MOCK_CPUS];
static unsigned int mock_perf_writes, mock_misc_writes;
static int mock_this_cpu = -1; /* the CPU a callback runs on, or -1 */
#define for_each_online_cpu(cpu)                                                                   \
    for ((cpu) = 0; (cpu) < MOCK_CPUS; (cpu)++)                                                    \
        if (!mock_cpus[cpu].offline)
static inline int mock_rdmsr(unsigned int cpu, u32 msr, u64 *v)
{
    if (msr == MSR_IA32_MISC_ENABLE && mock_cpus[cpu].no_misc_enable)
        return -EIO;
    *v = msr == MSR_IA32_PERF_STATUS ? mock_cpus[cpu].perf_status
         : msr == MSR_IA32_PERF_CTL  ? mock_cpus[cpu].perf_ctl
                                     : mock_cpus[cpu].misc_enable;
    return 0;
}
static inline int rdmsrq_safe_on_cpu(unsigned int cpu, u32 msr, u64 *v)
{
    mock_bad += !mock_hotplug_locked || mock_cpus[cpu].offline;
    return mock_rdmsr(cpu, msr, v);
}
static inline unsigned int mock_local(void)
{
    mock_bad += mock_this_cpu < 0;
    return mock_this_cpu < 0 ? 0 : (unsigned int)mock_this_cpu;
}
static inline int rdmsrq_safe(u32 msr, u64 *v)
{
    return mock_rdmsr(mock_local(), msr, v);
}
static inline int wrmsrq_safe(u32 msr, u64 v)
{
    mock_bad += msr != MSR_IA32_MISC_ENABLE;
    mock_misc_writes++;
    mock_cpus[mock_local()].misc_enable = v;
    return 0;
}
#define rdmsr(msr, lo, hi)                                                                         \
    do {                                                                                           \
        u64 v_ = 0;                                                                                \
        mock_rdmsr(mock_local(), msr, &v_);                                                        \
        (lo) = (u32)v_, (hi) = (u32)(v_ >> 32);                                                    \
    } while (0)
static inline void wrmsr(u32 msr, u32 lo, u32 hi)
{
    mock_bad += msr != MSR_IA32_PERF_CTL;
    mock_perf_writes++;
    mock_cpus[mock_local()].perf_ctl = (u64)hi << 32 | lo;
}
static inline void mock_on_cpu(unsigned int cpu, void (*fn)(void *), void *arg)
{
    mock_this_cpu = (int)cpu;
    fn(arg);
    mock_this_cpu = -1;
}
static inline void on_each_cpu_mask(const unsigned long *mask, void (*fn)(void *), void *arg,
                                    int wait)
{
    unsigned int cpu;

    mock_bad += !mock_hotplug_locked || !wait;
    for_each_online_cpu(cpu) if (*mask >> cpu & 1) mock_on_cpu(cpu, fn, arg);
}
static inline void on_each_cpu(void (*fn)(void *), void *arg, int wait)
{
    const unsigned long all = ~0UL;

    on_each_cpu_mask(&all, fn, arg, wait);
}

/* CPU masks. */
typedef unsigned long *cpumask_var_t;
static int mock_allocs;
static bool mock_alloc_fails;
static inline bool zalloc_cpumask_var(cpumask_var_t *mask, int gfp)
{
    (void)gfp;
    *mask = mock_alloc_fails ? NULL : calloc(1, sizeof(**mask));
    mock_allocs += !!*mask;
    return *mask;
}
static inline void free_cpumask_var(cpumask_var_t mask)
{
    mock_allocs--;
    free(mask);
}
#define cpumask_test_cpu(cpu, mask) (*(mask) >> (cpu) & 1)
#define cpumask_or(d, a, b) (*(d) = *(a) | *(b))
#define for_each_cpu(cpu, mask)                                                                    \
    for ((cpu) = 0; (cpu) < MOCK_CPUS; (cpu)++)                                                    \
        if (cpumask_test_cpu(cpu, mask))

/* The processor: a match by family and model. */
struct x86_cpu_id {
    int vfm;
};
#define INTEL_ATOM_BONNELL 1
#define INTEL_ATOM_BONNELL_MID 2
#define X86_MATCH_VFM(model, data) {model}
static int mock_vfm;
static inline const struct x86_cpu_id *x86_match_cpu(const struct x86_cpu_id *id)
{
    for (; id->vfm; id++)
        if (id->vfm == mock_vfm)
            return id;
    return NULL;
}

/* ACPI's P-state tables and cpufreq's policies. */
#define ACPI_ADR_SPACE_SYSTEM_IO 1
#define ACPI_ADR_SPACE_FIXED_HARDWARE 0x7f
struct acpi_processor_px {
    u64 core_frequency, control, status;
};
struct acpi_processor_performance {
    unsigned int state_count;
    struct {
        u8 space_id;
    } control_register;
    struct acpi_processor_px *states;
};
struct acpi_processor {
    struct acpi_processor_performance *performance;
};
static struct acpi_processor *processors[MOCK_CPUS];
#define per_cpu(var, cpu) ((var)[cpu])
struct cpufreq_policy {
    unsigned int cpu;
    unsigned long cpus[1], related_cpus[1];
    struct rw_semaphore rwsem;
    const void *governor;
};
static struct cpufreq_policy *mock_policy_of[MOCK_CPUS];
static int mock_policy_refs;
static const char *mock_driver;
static inline const char *cpufreq_get_current_driver(void)
{
    return mock_driver;
}
static inline struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
    mock_policy_refs += !!mock_policy_of[cpu];
    return mock_policy_of[cpu];
}
static inline void cpufreq_cpu_put(struct cpufreq_policy *policy)
{
    (void)policy;
    mock_policy_refs--;
}

/* The start's four registrations, each of which can fail. */
enum { MOCK_KOBJECT = 1, MOCK_GROUP, MOCK_NOTIFIER, MOCK_HOTPLUG };
static int mock_start_fails;

struct notifier_block {
    int (*notifier_call)(struct notifier_block *nb, unsigned long event, void *data);
};
#define NOTIFY_OK 1
#define CPUFREQ_POLICY_NOTIFIER 1
#define CPUFREQ_CREATE_POLICY 0
#define CPUFREQ_REMOVE_POLICY 1
static struct notifier_block *mock_notifier;
static inline int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list)
{
    mock_bad += list != CPUFREQ_POLICY_NOTIFIER || mock_notifier;
    if (mock_start_fails == MOCK_NOTIFIER)
        return -EBUSY;
    mock_notifier = nb;
    return 0;
}
static inline void cpufreq_unregister_notifier(struct notifier_block *nb, unsigned int list)
{
    mock_bad += list != CPUFREQ_POLICY_NOTIFIER || mock_notifier != nb;
    mock_notifier = NULL;
}

#define CPUHP_AP_ONLINE_DYN 7
static int (*mock_cpu_online)(unsigned int), (*mock_cpu_offline)(unsigned int);
/* A callback runs on its CPU with the hotplug lock held by who brings it up or down. */
static inline int mock_hotplug(unsigned int cpu, int (*fn)(unsigned int))
{
    int ret;

    mock_hotplug_locked++;
    mock_this_cpu = (int)cpu;
    ret = fn(cpu);
    mock_this_cpu = -1;
    mock_hotplug_locked--;
    return ret;
}
static inline int cpuhp_setup_state(int state, const char *name, int (*online)(unsigned int),
                                    int (*offline)(unsigned int))
{
    unsigned int cpu;

    mock_bad += state != CPUHP_AP_ONLINE_DYN || !name || mock_hotplug_locked;
    if (mock_start_fails == MOCK_HOTPLUG)
        return -ENOSPC; /* no free state: no callback runs */
    for_each_online_cpu(cpu) mock_bad += mock_hotplug(cpu, online) != 0;
    mock_cpu_online = online;
    mock_cpu_offline = offline;
    return 42;
}
static inline void cpuhp_remove_state_nocalls(int state)
{
    mock_bad += state != 42 || mock_hotplug_locked;
    mock_cpu_online = mock_cpu_offline = NULL;
}

/* The module's one work item. */
struct work_struct {
    void (*fn)(struct work_struct *);
    bool queued;
};
#define DECLARE_WORK(name, f) struct work_struct name = {.fn = (f)}
static inline void schedule_work(struct work_struct *work)
{
    work->queued = true;
}
/* For good only once no callback can queue it again. */
static inline void cancel_work_sync(struct work_struct *work)
{
    mock_bad += mock_module_locked || mock_hotplug_locked || mock_cpu_online;
    work->queued = false;
}

/* The wait between the two passes: a switch that read a table word before the
 * edit writes it now. */
static void (*mock_in_wait)(void);
static bool mock_grace_period;
static inline void synchronize_rcu(void)
{
    mock_bad += mock_hotplug_locked || mock_module_locked;
    mock_grace_period = true;
}
static inline void msleep(unsigned int ms)
{
    mock_bad += !mock_grace_period || ms < 20;
    mock_grace_period = false;
    if (mock_in_wait)
        mock_in_wait();
}

/* sysfs: one directory with one group. */
struct kobject {
    int refs;
};
struct device {
    struct kobject kobj;
    int refs;
};
static struct device mock_cpu_root;
static struct kobject mock_dir;
static const int cpu_subsys;
static inline struct device *bus_get_dev_root(const int *bus)
{
    mock_bad += bus != &cpu_subsys;
    mock_cpu_root.refs++;
    return &mock_cpu_root;
}
static inline void put_device(struct device *dev)
{
    dev->refs--;
}
static inline struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
    mock_bad += strcmp(name, "poulsback_cpu_power_control") != 0 || parent != &mock_cpu_root.kobj;
    if (mock_start_fails == MOCK_KOBJECT)
        return NULL;
    mock_dir.refs = 1;
    return &mock_dir;
}
static inline void kobject_put(struct kobject *kobj)
{
    kobj->refs--;
}
struct attribute {
    const char *name;
    umode_t mode;
};
struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject *, struct kobj_attribute *, char *);
    ssize_t (*store)(struct kobject *, struct kobj_attribute *, const char *, size_t);
};
#define __ATTR_RW(n) {{#n, 0644}, n##_show, n##_store}
#define __ATTR_RO(n) {{#n, 0444}, n##_show, NULL}
#define __ATTR_WO(n) {{#n, 0200}, NULL, n##_store}
struct attribute_group {
    struct attribute **attrs;
    umode_t (*is_visible)(struct kobject *, struct attribute *, int);
};
static const struct attribute_group *mock_group;
static inline int sysfs_create_group(struct kobject *kobj, const struct attribute_group *group)
{
    mock_bad += kobj != &mock_dir || mock_group;
    if (mock_start_fails == MOCK_GROUP)
        return -ENOMEM;
    mock_group = group;
    return 0;
}
static inline void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *group)
{
    mock_bad += kobj != &mock_dir || mock_group != group || mock_module_locked;
    mock_group = NULL;
}
__attribute__((format(printf, 3, 4))) static inline int sysfs_emit_at(char *buf, int at,
                                                                      const char *format, ...)
{
    va_list args;
    int n;

    va_start(args, format);
    n = vsnprintf(buf + at, (size_t)(PAGE_SIZE - at), format, args);
    va_end(args);
    return n;
}
#define sysfs_emit(buf, ...) sysfs_emit_at(buf, 0, __VA_ARGS__)
static inline bool sysfs_streq(const char *a, const char *b)
{
    size_t n = strcspn(a, "\n");

    return n == strlen(b) && !strncmp(a, b, n) && (!a[n] || !a[n + 1]);
}
static inline int kstrtobool(const char *s, bool *value)
{
    if (*s != '0' && *s != '1')
        return -EINVAL;
    *value = *s == '1';
    return 0;
}

#endif
