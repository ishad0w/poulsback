/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_ISLAND_H
#define POULSBACK_ISLAND_H
#include <linux/types.h>
struct drm_device;

/* For the first cycle's log line. */
struct poulsback_island_seen {
	u32 gate, gate_up, enable_up, mask_up, identity_up;
	bool unknown;
};

/* Power-cycles the display island, as the GMA600 vendor driver cycles it when its pipes go off; the
 * steps and their order are in docs/internals/kernel/overlay.md "Oak Trail island power cycle".
 * Every pipe is off, and master_mutex and the modeset locks are held. A failure after the
 * power-down request leaves the island unknown and the display gate closed until reboot.
 * users: the caller's and the overlay session's display users. *reason names what refused it. */
int poulsback_island_cycle(struct drm_device *dev, unsigned int users,
			   struct poulsback_island_seen *seen, const char **reason);
#endif
