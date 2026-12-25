// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `submit` host suite's stand-in for kernel/compat/poulsback_sched_compat.h. */
#include "submit_kernel_mocks.h"
#define poulsback_sched_job_init(job, entity, file) drm_sched_job_init(job, entity, file)
