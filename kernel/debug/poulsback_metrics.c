// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_metrics.h"
#include "poulsback_transition.h"
#include "poulsback_debug.h"

#include <linux/debugfs.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#define METRICS_SCHEMA 1
#define TRANSITIONS_SCHEMA 1
/* A power of two. */
#define TRANSITIONS_RECORDS 65536U
/* A line is at most 20 + 20 + 12 + 10 + 5 bytes and five separators. */
#define TRANSITIONS_TEXT_BYTES (TRANSITIONS_RECORDS * 72U + 256U)

static LLIST_HEAD(errsites);
static struct dentry *metrics_dir;

struct transition_record {
	u64 ns;
	u32 job;
	u16 kind, aux;
};
/* records[seq % TRANSITIONS_RECORDS], head the next seq. Written under transitions_lock; published
 * once by its allocation, freed at module exit, after the engine. */
struct transitions {
	u64 head;
	struct transition_record record[TRANSITIONS_RECORDS];
};
static DEFINE_SPINLOCK(transitions_lock);
static DEFINE_MUTEX(transitions_alloc_lock);
static struct transitions *transitions;
static const char *const transition_names[POULSBACK_TRANSITION_KINDS] = {
	[POULSBACK_TRANSITION_IRQ] = "irq",
	[POULSBACK_TRANSITION_SUBMIT3D] = "submit3d",
	[POULSBACK_TRANSITION_SUBMIT2D] = "submit2d",
	[POULSBACK_TRANSITION_RUN] = "run",
	[POULSBACK_TRANSITION_TA_START] = "ta_start",
	[POULSBACK_TRANSITION_TA_END] = "ta_end",
	[POULSBACK_TRANSITION_RASTER_START] = "raster_start",
	[POULSBACK_TRANSITION_RASTER_END] = "raster_end",
	[POULSBACK_TRANSITION_CHAIN_ARM] = "chain_arm",
	[POULSBACK_TRANSITION_TWOD_START] = "twod_start",
	[POULSBACK_TRANSITION_TWOD_END] = "twod_end",
};

void poulsback_errsite_note(struct poulsback_errsite *site)
{
	if (atomic64_inc_return(&site->hits) == 1) {
		site->first_ns = ktime_get_ns();
		llist_add(&site->link, &errsites);
	}
}

/* A key holds no space. */
static void metrics_errsite_key(struct seq_file *m, const char *kind,
				const struct poulsback_errsite *site)
{
	const char *c;
	seq_printf(m, "%s.%s.", kind, kbasename(site->where));
	for (c = site->err; *c; c++)
		seq_putc(m, *c == ' ' ? '_' : *c);
}

static void metrics_errsite(struct seq_file *m, const struct poulsback_errsite *site)
{
	metrics_errsite_key(m, site->refused ? "refuse" : "errsite", site);
	seq_printf(m, " %lld\n", (long long)atomic64_read(&site->hits));
	metrics_errsite_key(m, site->refused ? "refuse_first_ns" : "errsite_first_ns", site);
	seq_printf(m, " %llu\n", site->first_ns);
}

/* Each section is consistent under its own lock; the file as a whole is not one instant. */
static int metrics_show(struct seq_file *m, void *unused)
{
	const struct poulsback_errsite *site;
	(void)unused;
	seq_printf(m, "schema %u\nenabled %u\nt_ns %llu\n", METRICS_SCHEMA,
		   poulsback_debug_metrics_on(), ktime_get_ns());
	if (poulsback_debug_metrics_on()) {
		poulsback_bo_metrics(m);
		poulsback_engine_metrics(m);
		poulsback_video_metrics(m);
	}
	llist_for_each_entry(site, READ_ONCE(errsites.first), link) metrics_errsite(m, site);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(metrics);

/* The clock is read under the lock, so the sequence orders the times. */
void poulsback_transition_note(u32 kind, u32 job, u32 aux)
{
	struct transitions *t = smp_load_acquire(&transitions);
	struct transition_record *r;
	unsigned long flags;
	if (!t)
		return;
	spin_lock_irqsave(&transitions_lock, flags);
	r = &t->record[t->head++ & (TRANSITIONS_RECORDS - 1U)];
	r->ns = ktime_get_ns();
	r->job = job;
	r->kind = (u16)kind;
	r->aux = (u16)aux;
	spin_unlock_irqrestore(&transitions_lock, flags);
}

void poulsback_transitions_alloc(void)
{
	if (smp_load_acquire(&transitions))
		return;
	mutex_lock(&transitions_alloc_lock);
	if (!transitions) {
		struct transitions *t = kvzalloc(sizeof(*t), GFP_KERNEL);
		if (t)
			smp_store_release(&transitions, t);
	}
	mutex_unlock(&transitions_alloc_lock);
}

/* Copies the ring in one pass under the lock, interrupts off for up to 1 MiB: read it after a
 * measurement. */
static int transitions_show(struct seq_file *m, void *unused)
{
	struct transitions *t = smp_load_acquire(&transitions);
	struct transition_record *copy = NULL;
	u64 head = 0, first, seq;
	(void)unused;
	if (t) {
		copy = kvmalloc(sizeof(t->record), GFP_KERNEL);
		if (!copy)
			return -ENOMEM;
		spin_lock_irq(&transitions_lock);
		head = t->head;
		memcpy(copy, t->record, sizeof(t->record));
		spin_unlock_irq(&transitions_lock);
	}
	first = head > TRANSITIONS_RECORDS ? head - TRANSITIONS_RECORDS : 0;
	seq_printf(m, "schema %u\nenabled %u\nt_ns %llu\nrecords %llu\nkept %llu\n",
		   TRANSITIONS_SCHEMA, poulsback_debug_engine_on(), ktime_get_ns(), head,
		   head - first);
	for (seq = first; seq < head; seq++) {
		const struct transition_record *r = &copy[seq & (TRANSITIONS_RECORDS - 1U)];
		seq_printf(m, "%llu %llu %s %u %u\n", seq, r->ns, transition_names[r->kind], r->job,
			   r->aux);
	}
	kvfree(copy);
	return 0;
}

static int transitions_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open_size(file, transitions_show, NULL, TRANSITIONS_TEXT_BYTES);
}

static const struct file_operations transitions_fops = {
	.owner = THIS_MODULE,
	.open = transitions_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

DEFINE_SHOW_ATTRIBUTE(poulsback_engine_hang);

void poulsback_metrics_start(void)
{
	metrics_dir = debugfs_create_dir("poulsback", NULL);
	debugfs_create_file("metrics", 0444, metrics_dir, NULL, &metrics_fops);
	debugfs_create_file("transitions", 0400, metrics_dir, NULL, &transitions_fops);
	debugfs_create_file("hang", 0400, metrics_dir, NULL, &poulsback_engine_hang_fops);
}

void poulsback_metrics_stop(void)
{
	debugfs_remove(metrics_dir);
	kvfree(transitions);
	transitions = NULL;
}
