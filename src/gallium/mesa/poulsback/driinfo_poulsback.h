// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The driver's own driconf options (docs/using/limits.md#depth-after-a-whole-screen-swap); included
 * where Mesa registers the driver (patches/poulsback-driver.patch). */
DRI_CONF_SECTION_PERFORMANCE
DRI_CONF_OPT_B(poulsback_keep_swapped_depth, false,
               "Keep the depth buffer of a GLX window that covers the whole screen at every swap")
DRI_CONF_OPT_B(poulsback_drop_swapped_depth, false,
               "Never store depth at swaps over the whole screen (GLX), if the program needs none")
DRI_CONF_SECTION_END
