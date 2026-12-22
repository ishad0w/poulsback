/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_MSVDX_HW_IO_H
#define POULSBACK_MSVDX_HW_IO_H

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

static int hw_poll(const struct poulsback_msvdx_hw *hw, u32 reg, u32 mask, u32 want, u32 timeout_us,
		   bool may_sleep)
{
	u32 val;
	if (may_sleep)
		return readl_poll_timeout(hw->regs + reg, val, (val & mask) == want, 100,
					  timeout_us);
	return readl_poll_timeout_atomic(hw->regs + reg, val, (val & mask) == want, 1, timeout_us);
}

#endif
