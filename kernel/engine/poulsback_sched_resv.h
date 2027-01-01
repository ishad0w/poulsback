/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SCHED_RESV_H
#define POULSBACK_SCHED_RESV_H

#include <drm/gpu_scheduler.h>
#include <linux/dma-resv.h>

/* Makes JOB, not armed yet, wait for the fences in RESV, whose lock is held: a WRITE for all of
 * them, a read for the writers'. Left out are the fences that cannot hold it up and that the
 * scheduler would only drop later: the signalled ones and those of the job's own entity (its
 * scheduled and finished contexts), whose jobs run in order. So a job that waits for nothing
 * allocates nothing. On failure drm_sched_job_cleanup drops what was added. */
static inline int poulsback_sched_job_add_resv(struct drm_sched_job *job, struct dma_resv *resv,
					       bool write)
{
	const u64 own = job->entity->fence_context;
	struct dma_resv_iter cursor;
	struct dma_fence *fence;
	int ret;

	dma_resv_for_each_fence(&cursor, resv, dma_resv_usage_rw(write), fence)
	{
		if (fence->context == own || fence->context == own + 1 ||
		    dma_fence_is_signaled(fence))
			continue;
		ret = drm_sched_job_add_dependency(job, dma_fence_get(fence));
		if (ret)
			return ret;
	}
	return 0;
}
#endif
