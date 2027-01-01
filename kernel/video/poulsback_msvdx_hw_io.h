/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_MSVDX_HW_IO_H
#define POULSBACK_MSVDX_HW_IO_H

#include "poulsback_errsite.h"
#include "poulsback_msvdx_hw.h"

#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/types.h>

#define MSVDX_MTX_REG_TIMEOUT_US 10000U

static inline u32 hw_rd(const struct poulsback_msvdx_hw *hw, u32 reg)
{
	return readl(hw->regs + reg);
}

static inline void hw_wr(const struct poulsback_msvdx_hw *hw, u32 reg, u32 val)
{
	writel(val, hw->regs + reg);
}

/* Whether VALUE, read from a register that never holds all ones, says that the unit is gone. */
static inline bool hw_gone(struct poulsback_msvdx_hw *hw, u32 value)
{
	if (value == U32_MAX)
		hw->gone = true;
	return value == U32_MAX;
}

/* The load's and the reset's wait for a register: -EIO at once from a unit that is gone, whose all
 * ones would pass for ready. */
static inline int hw_poll_live(struct poulsback_msvdx_hw *hw, u32 reg, u32 mask, u32 want,
			       u32 timeout_us, bool may_sleep)
{
	u32 val;
	int ret;

	if (may_sleep)
		ret = readl_poll_timeout(hw->regs + reg, val,
					 (val & mask) == want || val == U32_MAX, 100, timeout_us);
	else
		ret = readl_poll_timeout_atomic(
			hw->regs + reg, val, (val & mask) == want || val == U32_MAX, 1, timeout_us);
	if (hw_gone(hw, val))
		return POULSBACK_ERRSITE(-EIO);
	return ret ? POULSBACK_ERRSITE(-ETIMEDOUT) : 0;
}

#endif
