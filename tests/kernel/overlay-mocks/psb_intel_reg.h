// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `overlay` host suite's stand-in for <psb_intel_reg.h>: the pipe
 * registers the overlay reads (gma500's offsets). */
#define PIPEACONF 0x70008
#define PIPEACONF_ENABLE (1u << 31)
#define PIPEASTAT 0x70024
#define PIPEAFRAMEHIGH 0x70040
#define PIPEAFRAMEPIXEL 0x70044
#define PIPEBCONF 0x71008
#define PIPEBSTAT 0x71024
#define PIPEBFRAMEHIGH 0x71040
#define PIPEBFRAMEPIXEL 0x71044
#define PIPE_FRAME_HIGH_MASK 0x0000ffff
#define PIPE_FRAME_LOW_SHIFT 24
