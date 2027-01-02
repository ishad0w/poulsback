/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The vblank count of a display pipe (HW-DISP-004). No device access. */
#ifndef POULSBACK_DISPLAY_VBLANK_H
#define POULSBACK_DISPLAY_VBLANK_H

#include "poulsback_types.h"

/* The raw frame counter increments at the start of active, but the vblank interrupt runs in vblank.
 * This count increments at the start of the line before the vblank, or past pixels into it, so
 * every reader, the interrupt included, sees one count, and a base store made before a count was
 * read has latched once the count passes it. past is 0, but for a pipe whose counter waits inside
 * that line for the vblank (HW-TNC-012). frame and pixel come from one PIPExFRAMEPIXEL read;
 * htotal and vblank are raw register words. */
static inline poulsback_u32 poulsback_display_vblank_count(poulsback_u32 frame, poulsback_u32 pixel,
							   poulsback_u32 htotal,
							   poulsback_u32 vblank, poulsback_u32 past)
{
	poulsback_u32 line = vblank & 0x1fff; /* vblank_start - 1 */
	poulsback_u32 width = ((htotal >> 16) & 0x1fff) + 1;
	return (frame + (pixel >= line * width + past)) & 0xffffff;
}

#endif
