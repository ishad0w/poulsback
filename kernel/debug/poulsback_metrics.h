/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Run metrics (docs/internals/kernel/diagnostics.md#run-metrics): debugfs poulsback/metrics. Off, a
 * hot path pays at most the branch on poulsback_debug_metrics_on(). Error sites count whatever the
 * category. */
#ifndef POULSBACK_METRICS_H
#define POULSBACK_METRICS_H

#include <linux/atomic.h>
#include <linux/llist.h>
#include <linux/types.h>

struct seq_file;

/* Static storage; joins the list at its first hit and stays. */
struct poulsback_errsite {
	struct llist_node link;
	atomic64_t hits;
	u64 first_ns;
	const char *err, *where;
	bool refused;
};
/* Any context, including interrupt: lock-free. */
void poulsback_errsite_note(struct poulsback_errsite *site);
/* At module init and exit: the files live with the module, the transition ring too. A failure
 * leaves the module without the files. */
void poulsback_metrics_start(void);
void poulsback_metrics_stop(void);

/* Each takes its own locks and touches no register. */
void poulsback_bo_metrics(struct seq_file *m);
void poulsback_engine_metrics(struct seq_file *m);
void poulsback_video_metrics(struct seq_file *m);
/* The hang dump (docs/internals/kernel/diagnostics.md#hang-dump): debugfs poulsback/hang. */
int poulsback_engine_hang_show(struct seq_file *m, void *unused);
#endif
