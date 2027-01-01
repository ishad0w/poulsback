/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_MSVDX_PLATFORM_H
#define POULSBACK_MSVDX_PLATFORM_H

/* How a chip wires up its MSVDX (docs/internals/video/va-driver.md). The chip's psb_ops name the
 * record; the video code asks it for a value, never which chip it runs on. */

#include <linux/types.h>

struct poulsback_msvdx_platform {
	u32 mmio_base, mmio_size; /* in BAR0 */
	u32 stride_mask;	  /* POULSBACK_VIDEO_STRIDE_* */
	/* The display controller gates the decoder's clocks: each firmware load sets these bits of
	 * PSB_MSVDX_CLOCKGATING, which end that; 0: no such gate. */
	u32 vdc_clock_gate;
	/* That gate answers only with the display and decoder islands on, which the PUnit's ports
	 * report. Without them it opens before the unit's first register access too. */
	bool power_islands;
	bool idle_clocks; /* MSVDX_CLK_MINIMAL while the firmware idles */
	bool kick_drain;  /* a read flushes the posted KICKI */
	/* The reset first stops the output buffer's decode side and pulses every bit of
	 * MSVDX_CONTROL but the core's, which follows alone. Reads left in flight are HOLD. */
	bool reset_pulse;
	/* The output buffer (RENDEC) starts over only with the reset: its registers are programmed
	 * at the load alone. Else also at a change of file. */
	bool rendec_at_load;
	/* The MTX's RAM is as large as MSVDX_MTX_RAM_BANK says with the number of banks and the last
	 * one's size; else only the size of a bank is read, eight to a region. */
	bool ram_banks;
	/* The PCI configuration word of the graphics device whose MSVDX_FUSE_* bits say what the part
	 * was sold without; 0: none. */
	u8 fuses;
};

extern const struct poulsback_msvdx_platform poulsback_msvdx_poulsbo, poulsback_msvdx_oaktrail,
	poulsback_msvdx_tunnel_creek, poulsback_msvdx_cedarview;

#endif
