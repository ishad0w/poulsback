// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The built-in MSVDX firmware image: its upload into the MTX RAM. */

#include "poulsback_msvdx_hw.h"
#include "poulsback_msvdx_hw_io.h"
#include "poulsback_msvdx_fw_image.h"
#include "poulsback_errsite.h"
#include "poulsback_msvdx_regs.h"

#include <drm/drm_device.h>
#include <drm/drm_print.h>

#define MSVDX_SIG_TIMEOUT_US 100000U
#define MSVDX_RAM_TIMEOUT_US 10000U

static int hw_write_mtx_core_reg(struct poulsback_msvdx_hw *hw, u32 reg_id, u32 val)
{
	hw_wr(hw, MSVDX_MTX_RW_DATA, val);
	hw_wr(hw, MSVDX_MTX_RW_REQUEST, reg_id & 0xFFFFU);
	if (hw_poll(hw, MSVDX_MTX_RW_REQUEST, MSVDX_MTX_RW_DREADY, MSVDX_MTX_RW_DREADY,
		    MSVDX_MTX_REG_TIMEOUT_US, false))
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	return 0;
}

static int hw_transfer_word(struct poulsback_msvdx_hw *hw, u32 expected, bool verify)
{
	if (!verify)
		hw_wr(hw, MSVDX_MTX_RAM_DATA, expected);
	if (hw_poll(hw, MSVDX_MTX_RAM_STAT, MSVDX_MTX_RAM_STAT_READY, MSVDX_MTX_RAM_STAT_READY,
		    MSVDX_RAM_TIMEOUT_US, false))
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	return (verify && hw_rd(hw, MSVDX_MTX_RAM_DATA) != expected) ? POULSBACK_ERRSITE(-EIO) : 0;
}

/* Moves COUNT words to byte offset AT of the region whose bank 0 has the bus ID BANK0, or reads
 * them back. The window addresses one RAM bank: each needs its own control word. */
static int hw_transfer_region(struct poulsback_msvdx_hw *hw, u32 bank0, u32 at, const u32 *words,
			      u32 count, bool verify)
{
	u32 i;

	for (i = 0; i < count; i++, at += 4U) {
		int ret;

		if (!i || !(at % hw->ram_bank_bytes))
			hw_wr(hw, MSVDX_MTX_RAM_CTRL,
			      ((bank0 + at / hw->ram_bank_bytes) << MSVDX_MTX_RAM_CTRL_ID_SHIFT) |
				      (at & MSVDX_MTX_RAM_CTRL_ADDR_MASK) |
				      MSVDX_MTX_RAM_CTRL_AUTOINC |
				      (verify ? MSVDX_MTX_RAM_CTRL_READ : 0U));
		ret = hw_transfer_word(hw, words[i], verify);
		if (ret)
			return ret;
	}
	return 0;
}

static int hw_transfer_image(struct poulsback_msvdx_hw *hw, bool verify)
{
	u32 saved = hw_rd(hw, MSVDX_MTX_RAM_CTRL);
	int ret;

	if (hw_poll(hw, MSVDX_MTX_RAM_STAT, MSVDX_MTX_RAM_STAT_READY, MSVDX_MTX_RAM_STAT_READY,
		    MSVDX_RAM_TIMEOUT_US, false))
		ret = POULSBACK_ERRSITE(-ETIMEDOUT);
	else
		ret = hw_transfer_region(hw, MSVDX_MTX_RAM_CODE_BANK0, 0, poulsback_msvdx_fw_text,
					 ARRAY_SIZE(poulsback_msvdx_fw_text), verify);
	if (!ret)
		ret = hw_transfer_region(hw, MSVDX_MTX_RAM_DATA_BANK0,
					 POULSBACK_MSVDX_FW_DATA_ADDR - MSVDX_FW_DATA_BASE,
					 poulsback_msvdx_fw_data,
					 ARRAY_SIZE(poulsback_msvdx_fw_data), verify);
	hw_wr(hw, MSVDX_MTX_RAM_CTRL, saved);
	return ret;
}

/* After poulsback_msvdx_hw_reload_fw's reset and MMU set-up. */
int poulsback_msvdx_fw_upload(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
	u32 bank_reg, bank_exp, off;
	int ret;

	/* The 12-word comms header is cleared and the watchdog limits, which only the host writes,
	 * are seeded before the upload. */
	hw_wr(hw, MSVDX_MTX_SOFT_RESET, MSVDX_MTX_SOFT_RESET_BIT);
	for (off = MSVDX_COMMS_FW_STATUS; off <= MSVDX_COMMS_TO_MTX_WRT; off += 4U)
		hw_wr(hw, off, 0);
	hw_wr(hw, MSVDX_FE_WDT_CM0, MSVDX_FE_WDT_CM0_INIT);
	hw_wr(hw, MSVDX_BE_WDT_CM0, MSVDX_BE_WDT_CM0_INIT);

	bank_reg = hw_rd(hw, MSVDX_MTX_RAM_BANK);
	bank_exp = (bank_reg >> MSVDX_MTX_RAM_BANK_SIZE_SHIFT) & MSVDX_MTX_RAM_BANK_SIZE_MASK;
	if (bank_exp > 13U)
		return POULSBACK_ERRSITE(-EIO);
	hw->ram_bank_bytes = 1U << (bank_exp + 2U);
	/* Eight banks a region. The text ends below the data image (check-msvdx-fw), so the end of
	 * the data decides for both. */
	if (POULSBACK_MSVDX_FW_DATA_ADDR - MSVDX_FW_DATA_BASE + sizeof(poulsback_msvdx_fw_data) >
	    8U * hw->ram_bank_bytes)
		return POULSBACK_ERRSITE(-EINVAL);

	ret = hw_transfer_image(hw, false);
	if (!ret)
		ret = hw_transfer_image(hw, true);
	if (ret)
		return ret;

	ret = hw_write_mtx_core_reg(hw, MSVDX_MTX_REG_PC, MSVDX_FW_CODE_BASE);
	if (ret)
		return ret;
	hw_wr(hw, MSVDX_MTX_ENABLE, MSVDX_MTX_ENABLE_BIT);
	if (hw_poll(hw, MSVDX_COMMS_SIGNATURE, 0xFFFFFFFFU, MSVDX_FW_SIGNATURE,
		    MSVDX_SIG_TIMEOUT_US, true)) {
		drm_err(dev, "MSVDX MTX failed to write signature (got 0x%08x)\n",
			hw_rd(hw, MSVDX_COMMS_SIGNATURE));
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	}
	return 0;
}
