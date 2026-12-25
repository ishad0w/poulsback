// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* cpu_power_control (docs/hardware/cpu-power.md): whether the CPU acts on an external
 * PROCHOT# request, and lower P-state voltages, both off until written. The module
 * parameter is off by default: without poulsback.cpu_power_control=1 none of this
 * starts and the sysfs directory does not appear.
 *
 * Voltages are written into the P-state table acpi-cpufreq already uses (the
 * acpi_processor_px words it writes on every switch, fast switches and resume
 * included, and matches PERF_STATUS against), not into IA32_PERF_CTL behind
 * its back. acpi-cpufreq registers and frees that table under the policy's
 * rwsem (its ->init and ->exit), so every access here holds that lock; a
 * table read again from _PSS gets the requested words back from the policy
 * notifier (a new policy) or from a work item the CPU-online callback queues
 * (a policy re-initialised as its CPU comes back). Lock order: CPU hotplug
 * lock, policy rwsem, cpu_power_lock. */
#include "poulsback_compat.h"
#include "poulsback_cpu_power_control.h"
#include "poulsback_cpu_power_control_table.h"

#include <asm/cpu_device_id.h>
#include <asm/intel-family.h>
#include <asm/msr.h>
#include <linux/acpi.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include <acpi/processor.h>

static bool cpu_power_control_enabled;
module_param_named(cpu_power_control, cpu_power_control_enabled, bool, 0444);
MODULE_PARM_DESC(
	cpu_power_control,
	"CPU power controls in /sys/devices/system/cpu/poulsback_cpu_power_control; off leaves the CPU as the BIOS set it (default off)");

/* IA32_MISC_ENABLE bit 17 (HW-CPU-001): set, the CPU drops to its lowest
 * thermal-monitor state while an external PROCHOT# is asserted. */
#define CPU_POWER_BD_PROCHOT BIT_ULL(17)

static const struct x86_cpu_id cpu_power_cpus[] = {
	X86_MATCH_VFM(INTEL_ATOM_BONNELL, NULL), X86_MATCH_VFM(INTEL_ATOM_BONNELL_MID, NULL), {}};

static DEFINE_MUTEX(cpu_power_lock); /* guards everything below */
static struct kobject *cpu_power_kobj;
static int cpu_power_hp;
/* The BIOS set bit 17 on every CPU at start: the switch exists. */
static bool cpu_power_prochot_known, cpu_power_prochot_off;
/* The chip's fused top and bottom words; 0 when the CPUs disagree. */
static u16 cpu_power_top, cpu_power_bottom;
/* The first accepted BIOS table; n == 0 until then. */
static struct cpu_power_table cpu_power_bios;
static u8 cpu_power_ceiling = CPU_POWER_NONE, cpu_power_req[CPU_POWER_MAX_STATES],
	  cpu_power_vid[CPU_POWER_MAX_STATES];
/* Per state, bit VID for every VID this module has put in a table: a table
 * word whose VID is neither the BIOS one nor one of these is not ours. */
static u64 cpu_power_written[CPU_POWER_MAX_STATES];
/* A voltage write has been accepted since the module started. */
static bool cpu_power_touched;

/* The requested word of every state, for the CPUs themselves. */
struct cpu_power_words {
	u32 n;
	u16 word[CPU_POWER_MAX_STATES];
};

static void cpu_power_apply_work(struct work_struct *work);
static DECLARE_WORK(cpu_power_work, cpu_power_apply_work);

/* On the CPU itself: bit 17 as cpu_power_prochot_off asks. */
static void cpu_power_prochot_local(void *unused)
{
	u64 v;

	if (rdmsrq_safe(MSR_IA32_MISC_ENABLE, &v) ||
	    !(v & CPU_POWER_BD_PROCHOT) == cpu_power_prochot_off)
		return;
	wrmsrq_safe(MSR_IA32_MISC_ENABLE, v ^ CPU_POWER_BD_PROCHOT);
}

/* A CPU going down, and every CPU as the module stops: bit 17 set again, as
 * the BIOS left it, so a CPU that stays offline past the module's unload
 * comes back obeying PROCHOT#. The online callback clears it again. */
static int cpu_power_offline(unsigned int cpu)
{
	u64 v;

	if (cpu_power_prochot_known && !rdmsrq_safe(MSR_IA32_MISC_ENABLE, &v) &&
	    !(v & CPU_POWER_BD_PROCHOT))
		wrmsrq_safe(MSR_IA32_MISC_ENABLE, v | CPU_POWER_BD_PROCHOT);
	return 0;
}

/* On the CPU itself: the requested word of the state whose ratio
 * IA32_PERF_CTL holds now, in bits 15:0 as acpi-cpufreq writes it. Picking
 * by the ratio there rather than by acpi-cpufreq's idea of the state keeps
 * the frequency of a switch that lands at the same time. */
static void cpu_power_perf_ctl_local(void *arg)
{
	const struct cpu_power_words *w = arg;
	u32 lo, hi, i;

	rdmsr(MSR_IA32_PERF_CTL, lo, hi);
	for (i = 0; i < w->n; i++) {
		if (CPU_POWER_RATIO(w->word[i]) != CPU_POWER_RATIO(lo))
			continue;
		if ((lo & 0xffffu) != w->word[i])
			wrmsr(MSR_IA32_PERF_CTL, (lo & ~0xffffu) | w->word[i], hi);
		return;
	}
}

/* Under cpu_power_lock: the requested words. */
static void cpu_power_words_now(struct cpu_power_words *w)
{
	u32 i;

	w->n = cpu_power_bios.n;
	for (i = 0; i < w->n; i++)
		w->word[i] = cpu_power_word(&cpu_power_bios, i, cpu_power_vid[i]);
}

/* The table acpi-cpufreq registered for POLICY (on one of its CPUs), or NULL. */
static struct acpi_processor_performance *cpu_power_perf(struct cpufreq_policy *policy)
{
	unsigned int cpu;

	for_each_cpu(cpu, policy->related_cpus)
	{
		struct acpi_processor *pr = per_cpu(processors, cpu);

		if (pr && pr->performance && pr->performance->states)
			return pr->performance;
	}
	return NULL;
}

/* Under POLICY's rwsem and cpu_power_lock: put cpu_power_vid into POLICY's
 * table. Returns 1 when a word changed, 0 when the table holds the requested
 * words, -1 when the table is left alone: no acpi-cpufreq MSR table, or not
 * the accepted BIOS table with each VID the BIOS one or one this module
 * wrote (a CPU whose own _PSS differs from the first CPU's is refused, not
 * raised or lowered to the first CPU's values). */
static int cpu_power_fill(struct cpufreq_policy *policy)
{
	const char *driver = cpufreq_get_current_driver();
	struct acpi_processor_performance *perf = cpu_power_perf(policy);
	struct cpu_power_table t = {0};
	bool changed = false;
	u32 i;

	/* The table's words go to IA32_PERF_CTL only through _PCT's fixed hardware (MSR) space. */
	if (!driver || strcmp(driver, "acpi-cpufreq") || !perf || !perf->state_count ||
	    perf->state_count > CPU_POWER_MAX_STATES ||
	    perf->control_register.space_id != ACPI_ADR_SPACE_FIXED_HARDWARE)
		return -1;
	t.n = perf->state_count;
	for (i = 0; i < t.n; i++) {
		if (perf->states[i].control != perf->states[i].status ||
		    perf->states[i].control > 0xffff)
			goto refuse;
		t.mhz[i] = perf->states[i].core_frequency;
		t.word[i] = perf->states[i].control;
	}
	if (!cpu_power_bios.n) {
		if (!cpu_power_table_ok(&t, cpu_power_top, cpu_power_bottom))
			goto refuse;
		cpu_power_bios = t;
		for (i = 0; i < t.n; i++) {
			cpu_power_vid[i] = CPU_POWER_VID(t.word[i]);
			cpu_power_written[i] = BIT_ULL(cpu_power_vid[i]);
		}
		return 0;
	}
	if (t.n != cpu_power_bios.n)
		goto refuse;
	for (i = 0; i < t.n; i++) {
		u16 bios = cpu_power_bios.word[i];

		if (t.mhz[i] != cpu_power_bios.mhz[i] || (t.word[i] ^ bios) & ~CPU_POWER_VID_MASK ||
		    !(cpu_power_written[i] & BIT_ULL(CPU_POWER_VID(t.word[i]))))
			goto refuse;
	}
	for (i = 0; i < t.n; i++) {
		u16 word = cpu_power_word(&cpu_power_bios, i, cpu_power_vid[i]);

		if (t.word[i] != word) {
			/* acpi-cpufreq's fast switch reads these without the rwsem:
			 * bits 63:16 stay 0, so it sees the old word or the new one. */
			WRITE_ONCE(perf->states[i].control, word);
			WRITE_ONCE(perf->states[i].status, word);
			changed = true;
		}
	}
	return changed;
refuse:
	pr_warn_once(
		"poulsback: cpu_power_control: CPU%u's P-state table is not one it accepts; voltages left as the BIOS set them\n",
		policy->cpu);
	return -1;
}

/* POLICY's table as requested; with a running governor its CPUs take the word
 * of their current ratio at once (target() skips a write when the state does
 * not change): when a word changed, or always with FORCE on an accepted table. */
static void cpu_power_apply_policy(struct cpufreq_policy *policy, bool force)
{
	struct cpu_power_words w;
	int filled;

	down_write(&policy->rwsem);
	mutex_lock(&cpu_power_lock);
	filled = cpu_power_fill(policy);
	cpu_power_words_now(&w);
	mutex_unlock(&cpu_power_lock);
	if ((filled > 0 || (force && !filled)) && policy->governor)
		on_each_cpu_mask(policy->cpus, cpu_power_perf_ctl_local, &w, 1);
	up_write(&policy->rwsem);
}

static void cpu_power_apply_all(bool force)
{
	cpumask_var_t done;
	unsigned int cpu;

	if (!zalloc_cpumask_var(&done, GFP_KERNEL))
		return;
	cpus_read_lock();
	for_each_online_cpu(cpu)
	{
		struct cpufreq_policy *policy;

		if (cpumask_test_cpu(cpu, done))
			continue;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		cpumask_or(done, done, policy->related_cpus);
		cpu_power_apply_policy(policy, force);
		cpufreq_cpu_put(policy);
	}
	mutex_lock(&cpu_power_lock);
	if (cpu_power_prochot_known)
		on_each_cpu(cpu_power_prochot_local, NULL, 1);
	mutex_unlock(&cpu_power_lock);
	cpus_read_unlock();
	free_cpumask_var(done);
}

/* Every policy as requested, then once more for a switch that read a table
 * word before the edit and wrote it after: fast switches finish within an
 * RCU grace period, a governor's own switch (which does not take the policy
 * rwsem) within moments, and the second pass gives every CPU the requested
 * word of its current ratio. A switch delayed beyond that still writes the
 * old word, which the CPU keeps until its next P-state change. */
static void cpu_power_apply(void)
{
	bool touched;

	cpu_power_apply_all(false);
	mutex_lock(&cpu_power_lock);
	touched = cpu_power_touched;
	mutex_unlock(&cpu_power_lock);
	if (!touched)
		return; /* nothing was ever requested: no word to write */
	synchronize_rcu();
	msleep(20);
	cpu_power_apply_all(true);
}

static void cpu_power_apply_work(struct work_struct *work)
{
	cpu_power_apply();
}

/* A CPU coming up (hotplug, and the non-boot CPUs after S3/S4; the boot CPU
 * gets IA32_MISC_ENABLE back from the kernel's own resume), on that CPU.
 * acpi-cpufreq has no ->online: a returning CPU's policy runs ->init again,
 * which reads _PSS, in cpufreq's own online callback, and that callback may
 * come after this one (acpi-cpufreq is a module that can load after
 * poulsback). So the table is put back from a work item, which waits for the
 * hotplug lock and so for the whole bring-up. */
static int cpu_power_online(unsigned int cpu)
{
	mutex_lock(&cpu_power_lock);
	if (cpu_power_prochot_known)
		cpu_power_prochot_local(NULL);
	mutex_unlock(&cpu_power_lock);
	schedule_work(&cpu_power_work);
	return 0;
}

/* A new policy: acpi-cpufreq has just read _PSS under the rwsem the caller
 * holds, and the governor that starts next writes the table's words. */
static int cpu_power_policy_event(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event == CPUFREQ_CREATE_POLICY) {
		mutex_lock(&cpu_power_lock);
		cpu_power_fill(data);
		mutex_unlock(&cpu_power_lock);
	}
	return NOTIFY_OK;
}

static struct notifier_block cpu_power_policy_nb = {.notifier_call = cpu_power_policy_event};

/* "1100.0": a voltage in mV with one decimal. */
static int cpu_power_print_uv(char *buf, int at, u32 uv)
{
	return sysfs_emit_at(buf, at, "%u.%u", uv / 1000, uv % 1000 / 100);
}

static ssize_t external_prochot_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned int cpu, set = 0, n = 0;
	u64 v;

	cpus_read_lock();
	for_each_online_cpu(cpu)
	{
		n++;
		if (!rdmsrq_safe_on_cpu(cpu, MSR_IA32_MISC_ENABLE, &v) &&
		    (v & CPU_POWER_BD_PROCHOT))
			set++;
	}
	cpus_read_unlock();
	return sysfs_emit(buf, "%s\n", set == n ? "1" : set ? "mixed" : "0");
}

static ssize_t external_prochot_store(struct kobject *kobj, struct kobj_attribute *attr,
				      const char *buf, size_t count)
{
	bool on;

	if (kstrtobool(buf, &on))
		return -EINVAL;
	cpus_read_lock();
	mutex_lock(&cpu_power_lock);
	cpu_power_prochot_off = !on;
	on_each_cpu(cpu_power_prochot_local, NULL, 1);
	mutex_unlock(&cpu_power_lock);
	cpus_read_unlock();
	return count;
}

/* The voltage in use per state: the highest VID any policy's table holds,
 * read from the tables themselves; the requested one where no table is
 * readable (no policy, or a table left alone). */
static ssize_t pstates_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct cpu_power_table bios;
	u8 used[CPU_POWER_MAX_STATES];
	bool seen = false;
	cpumask_var_t done;
	unsigned int cpu;
	int at = 0;
	u32 i;

	if (!zalloc_cpumask_var(&done, GFP_KERNEL))
		return -ENOMEM;
	mutex_lock(&cpu_power_lock);
	bios = cpu_power_bios;
	mutex_unlock(&cpu_power_lock);
	memset(used, 0, sizeof(used));
	cpus_read_lock();
	for_each_online_cpu(cpu)
	{
		struct acpi_processor_performance *perf;
		struct cpufreq_policy *policy;

		if (cpumask_test_cpu(cpu, done))
			continue;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		cpumask_or(done, done, policy->related_cpus);
		down_read(&policy->rwsem);
		perf = cpu_power_perf(policy);
		if (perf && perf->state_count == bios.n) {
			for (i = 0; i < bios.n; i++)
				used[i] =
					max_t(u8, used[i], CPU_POWER_VID(perf->states[i].control));
			seen = true;
		}
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
	cpus_read_unlock();
	free_cpumask_var(done);
	mutex_lock(&cpu_power_lock);
	if (!seen)
		memcpy(used, cpu_power_vid, sizeof(used));
	mutex_unlock(&cpu_power_lock);
	for (i = 0; i < bios.n; i++) {
		at += sysfs_emit_at(buf, at, "%u ", bios.mhz[i] * 1000);
		at += cpu_power_print_uv(buf, at, cpu_power_vid_uv(CPU_POWER_VID(bios.word[i])));
		at += sysfs_emit_at(buf, at, " ");
		at += cpu_power_print_uv(buf, at, cpu_power_vid_uv(used[i]));
		at += sysfs_emit_at(buf, at, "\n");
	}
	return at;
}

/* Under cpu_power_lock: CEILING and REQ become the state only when every
 * state resolves. Each store reads, changes and commits the requests under
 * one hold of the lock, so two writers cannot lose each other's change. */
static int cpu_power_commit_locked(u8 ceiling, const u8 req[CPU_POWER_MAX_STATES])
{
	u8 vid[CPU_POWER_MAX_STATES];
	u32 i;

	if (!cpu_power_bios.n)
		return -ENODEV;
	if (!cpu_power_resolve(&cpu_power_bios, ceiling, req, vid))
		return -EINVAL;
	cpu_power_ceiling = ceiling;
	memcpy(cpu_power_req, req, sizeof(cpu_power_req));
	memcpy(cpu_power_vid, vid, sizeof(cpu_power_vid));
	for (i = 0; i < cpu_power_bios.n; i++)
		cpu_power_written[i] |= BIT_ULL(vid[i]);
	cpu_power_touched = true;
	return 0;
}

static ssize_t voltage_max_mV_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	int at;

	mutex_lock(&cpu_power_lock);
	at = cpu_power_ceiling == CPU_POWER_NONE
		     ? sysfs_emit(buf, "0")
		     : cpu_power_print_uv(buf, 0, cpu_power_vid_uv(cpu_power_ceiling));
	mutex_unlock(&cpu_power_lock);
	return at + sysfs_emit_at(buf, at, "\n");
}

static ssize_t voltage_max_mV_store(struct kobject *kobj, struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	u8 req[CPU_POWER_MAX_STATES], ceiling = CPU_POWER_NONE;
	u32 uv;
	int ret;

	if (!cpu_power_parse_mv(buf, &uv) || (uv && !cpu_power_uv_vid(uv, &ceiling)))
		return -EINVAL;
	mutex_lock(&cpu_power_lock);
	memcpy(req, cpu_power_req, sizeof(req));
	ret = cpu_power_commit_locked(ceiling, req);
	mutex_unlock(&cpu_power_lock);
	if (ret)
		return ret;
	cpu_power_apply();
	return count;
}

/* "KHZ MV" sets one state ("KHZ 0" clears it); "reset" clears every request
 * and the ceiling. */
static ssize_t pstate_mV_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf,
			       size_t count)
{
	u8 req[CPU_POWER_MAX_STATES], ceiling = CPU_POWER_NONE, vid = CPU_POWER_NONE;
	u32 khz, uv, i;
	int ret;

	if (sysfs_streq(buf, "reset")) {
		memset(req, CPU_POWER_NONE, sizeof(req));
	} else if (!cpu_power_parse_state(buf, &khz, &uv) || (uv && !cpu_power_uv_vid(uv, &vid))) {
		return -EINVAL;
	}
	mutex_lock(&cpu_power_lock);
	if (sysfs_streq(buf, "reset")) {
		ret = cpu_power_commit_locked(CPU_POWER_NONE, req);
	} else {
		memcpy(req, cpu_power_req, sizeof(req));
		ceiling = cpu_power_ceiling;
		for (i = 0; i < cpu_power_bios.n && cpu_power_bios.mhz[i] * 1000 != khz; i++)
			;
		ret = -EINVAL;
		if (i < cpu_power_bios.n) {
			req[i] = vid;
			ret = cpu_power_commit_locked(ceiling, req);
		}
	}
	mutex_unlock(&cpu_power_lock);
	if (ret)
		return ret;
	cpu_power_apply();
	return count;
}

static struct kobj_attribute cpu_power_attr_prochot = __ATTR_RW(external_prochot);
static struct kobj_attribute cpu_power_attr_pstates = __ATTR_RO(pstates);
static struct kobj_attribute cpu_power_attr_vmax = __ATTR_RW(voltage_max_mV);
static struct kobj_attribute cpu_power_attr_pstate = __ATTR_WO(pstate_mV);

static struct attribute *cpu_power_attrs[] = {
	&cpu_power_attr_prochot.attr,
	&cpu_power_attr_pstates.attr,
	&cpu_power_attr_vmax.attr,
	&cpu_power_attr_pstate.attr,
	NULL,
};

static umode_t cpu_power_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	return attr == &cpu_power_attr_prochot.attr && !cpu_power_prochot_known ? 0 : attr->mode;
}

static const struct attribute_group cpu_power_group = {
	.attrs = cpu_power_attrs,
	.is_visible = cpu_power_visible,
};

void poulsback_cpu_power_control_start(void)
{
	unsigned int cpu;
	bool prochot = true;
	struct device *root;
	u64 status = 0, v;
	int ret;

	if (!cpu_power_control_enabled || !x86_match_cpu(cpu_power_cpus))
		return;
	cpus_read_lock();
	for_each_online_cpu(cpu)
	{
		if (rdmsrq_safe_on_cpu(cpu, MSR_IA32_PERF_STATUS, &v) ||
		    (status && v >> 32 != status >> 32))
			status = BIT_ULL(63); /* the CPUs disagree: no table passes */
		else if (!status)
			status = v;
		if (rdmsrq_safe_on_cpu(cpu, MSR_IA32_MISC_ENABLE, &v) ||
		    !(v & CPU_POWER_BD_PROCHOT))
			prochot = false;
	}
	cpus_read_unlock();
	cpu_power_top = status >> 32 & 0xffff;
	cpu_power_bottom = status >> 48 & 0xffff;
	cpu_power_prochot_known = prochot;
	memset(cpu_power_req, CPU_POWER_NONE, sizeof(cpu_power_req));

	root = bus_get_dev_root(&cpu_subsys);
	if (!root)
		return;
	cpu_power_kobj = kobject_create_and_add("poulsback_cpu_power_control", &root->kobj);
	put_device(root);
	if (!cpu_power_kobj)
		return;
	if (sysfs_create_group(cpu_power_kobj, &cpu_power_group))
		goto put;
	if (cpufreq_register_notifier(&cpu_power_policy_nb, CPUFREQ_POLICY_NOTIFIER))
		goto group;
	/* Runs cpu_power_online on every CPU now. Nothing is requested yet, so the
	 * pass below only takes the policies' tables and writes nothing. */
	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "poulsback/cpu_power_control:online",
				cpu_power_online, cpu_power_offline);
	if (ret >= 0) {
		cpu_power_hp = ret;
		cpu_power_apply_all(false);
		return;
	}
	cancel_work_sync(&cpu_power_work);
	cpufreq_unregister_notifier(&cpu_power_policy_nb, CPUFREQ_POLICY_NOTIFIER);
group:
	sysfs_remove_group(cpu_power_kobj, &cpu_power_group);
put:
	kobject_put(cpu_power_kobj);
	cpu_power_kobj = NULL;
	pr_warn("poulsback: cpu_power_control not started\n");
}

void poulsback_cpu_power_control_stop(void)
{
	u32 i;

	if (!cpu_power_kobj)
		return;
	/* No store runs once the group is gone. */
	sysfs_remove_group(cpu_power_kobj, &cpu_power_group);
	kobject_put(cpu_power_kobj);
	cpu_power_kobj = NULL;
	mutex_lock(&cpu_power_lock);
	cpu_power_ceiling = CPU_POWER_NONE;
	memset(cpu_power_req, CPU_POWER_NONE, sizeof(cpu_power_req));
	for (i = 0; i < cpu_power_bios.n; i++)
		cpu_power_vid[i] = CPU_POWER_VID(cpu_power_bios.word[i]);
	cpu_power_prochot_off = false;
	mutex_unlock(&cpu_power_lock);
	/* BIOS words and bit 17 on every online CPU, with the callbacks still in
	 * place for a CPU that changes state meanwhile; an offline CPU got bit 17
	 * back as it went down and reads _PSS again when it returns. */
	cpu_power_apply();
	cpuhp_remove_state_nocalls(cpu_power_hp);
	cancel_work_sync(&cpu_power_work);
	cpufreq_unregister_notifier(&cpu_power_policy_nb, CPUFREQ_POLICY_NOTIFIER);
}
