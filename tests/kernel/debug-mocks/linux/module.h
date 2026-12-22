// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `debug` host suite's stand-in for <linux/module.h>. */
#include "../debug_kernel_mocks.h"
#define MODULE_VERSION(version) _Static_assert(sizeof(version) > 1, "MODULE_VERSION")
