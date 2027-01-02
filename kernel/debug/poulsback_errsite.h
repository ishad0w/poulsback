/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_ERRSITE_H
#define POULSBACK_ERRSITE_H

/* Logs and counts the source line that produced an error code
 * (docs/internals/kernel/diagnostics.md). One constant string at KERN_NOTICE, below the quiet
 * console level: no device access or allocation. Each site is rate-limited on its own, so a client
 * refused at ioctl rate cannot flood the log; its hits and first time (debugfs poulsback/metrics)
 * are kept whatever the mask. Outside Kbuild objects only the value is left. */
#ifdef KBUILD_MODNAME
#include "poulsback_metrics.h"
#include "poulsback_debug.h"
#include <linux/printk.h>
#include <linux/stringify.h>
#define POULSBACK_ERRSITE_COUNT(text, is_refused)                                                  \
	do {                                                                                       \
		static struct poulsback_errsite site_ = {                                          \
			.err = text,                                                               \
			.where = __FILE__ ":" __stringify(__LINE__),                               \
			.refused = is_refused,                                                     \
		};                                                                                 \
		poulsback_errsite_note(&site_);                                                    \
	} while (0)
#define POULSBACK_ERRSITE(err)                                                                     \
	({                                                                                         \
		POULSBACK_ERRSITE_COUNT(#err, false);                                              \
		printk_ratelimited(KERN_NOTICE "poulsback errsite " #err " " __FILE__              \
					       ":" __stringify(__LINE__) "\n");                    \
		(err);                                                                             \
	})
/* A refused request (a caller's arguments, handles or registers, a full window it may retry):
 * counted always, logged only with the submit debug category. */
#define POULSBACK_REFUSE(err)                                                                      \
	({                                                                                         \
		POULSBACK_ERRSITE_COUNT(#err, true);                                               \
		if (sgx535_debug_on(SGX535_DEBUG_SUBMIT))                                          \
			printk_ratelimited(KERN_NOTICE "poulsback errsite " #err " " __FILE__      \
						       ":" __stringify(__LINE__) "\n");            \
		(err);                                                                             \
	})
#else
#define POULSBACK_ERRSITE(err) (err)
#define POULSBACK_REFUSE(err) (err)
#endif

#endif
