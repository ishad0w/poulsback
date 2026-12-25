// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The kernel series whose scheduler the suites model (kernel/compat/poulsback_sched_compat.h). */
#ifndef COMPAT_MOCKS_VERSION_H
#define COMPAT_MOCKS_VERSION_H
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#ifndef LINUX_VERSION_CODE
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 1, 0)
#endif
#endif
