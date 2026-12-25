// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The built-in MSVDX firmware image: its name, parse and upload into the MTX RAM. */

#include "poulsback_msvdx_hw.h"
#include "poulsback_msvdx_hw_io.h"
#include "poulsback_msvdx_fw_image.h"
#include "poulsback_compat.h"
#include "poulsback_errsite.h"
#include "poulsback_msvdx_regs.h"

#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <linux/minmax.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/string.h>

/* The only name that boots (docs/hardware/video-firmware.md); sysfs shows it. Read at the first
 * load of a bound device. */
static char *video_fw = "poulsback";
module_param(video_fw, charp, 0444);
MODULE_PARM_DESC(video_fw, "MSVDX firmware: poulsback, the image built into the module");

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

static int hw_transfer_chunks(struct poulsback_msvdx_hw *hw, const struct msvdx_fw_plan *plan,
			      const u8 *blob, bool verify)
{
	u32 saved = hw_rd(hw, MSVDX_MTX_RAM_CTRL);
	u32 c, i;
	int ret = 0;

	if (hw_poll(hw, MSVDX_MTX_RAM_STAT, MSVDX_MTX_RAM_STAT_READY, MSVDX_MTX_RAM_STAT_READY,
		    MSVDX_RAM_TIMEOUT_US, false)) {
		ret = POULSBACK_ERRSITE(-ETIMEDOUT);
		goto restore;
	}
	for (c = 0; c < plan->count; c++) {
		const struct msvdx_fw_chunk *ch = &plan->chunks[c];
		/* ch->bank already carries MTX_MCMID (0x10+idx code, 0x18+idx data). */
		u32 ctrl = (ch->bank << MSVDX_MTX_RAM_CTRL_ID_SHIFT) |
			   (ch->region_byte_offset & MSVDX_MTX_RAM_CTRL_ADDR_MASK) |
			   MSVDX_MTX_RAM_CTRL_AUTOINC | (verify ? MSVDX_MTX_RAM_CTRL_READ : 0U);
		hw_wr(hw, MSVDX_MTX_RAM_CTRL, ctrl);
		for (i = 0; i < ch->words; i++) {
			u32 word = get_unaligned_le32(blob + ch->source_offset + (size_t)i * 4U);
			ret = hw_transfer_word(hw, word, verify);
			if (ret)
				goto restore;
		}
	}
restore:
	hw_wr(hw, MSVDX_MTX_RAM_CTRL, saved);
	return ret;
}

static int hw_resolve_rings(struct poulsback_msvdx_hw *hw, const struct msvdx_fw_profile *prof)
{
	struct msvdx_fw_rings rings;
	u32 mtx_reg = hw_rd(hw, MSVDX_COMMS_TO_MTX_SIZE(hw->comms_base));
	u32 host_reg = hw_rd(hw, MSVDX_COMMS_TO_HOST_SIZE(hw->comms_base));

	if (msvdx_fw_resolve_rings(prof, mtx_reg, host_reg, &rings) != MSVDX_FW_OK)
		return POULSBACK_ERRSITE(-EIO);
	hw->to_mtx_off = rings.to_mtx_off;
	hw->to_mtx_words = rings.to_mtx_words;
	hw->to_host_off = rings.to_host_off;
	hw->to_host_words = rings.to_host_words;
	return 0;
}
/* After poulsback_msvdx_hw_reload_fw's reset and MMU set-up. */
int poulsback_msvdx_fw_upload(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
			      const struct msvdx_fw_profile *prof)
{
	struct msvdx_fw_geometry geom;
	struct msvdx_fw_plan *plan = &hw->fw_plan;
	u32 bank_reg, bank_exp, off;
	int ret;

	/* The 12-word comms header is cleared and the watchdog limits, which only the host writes,
	 * are seeded before the upload. */
	hw_wr(hw, MSVDX_MTX_SOFT_RESET, MSVDX_MTX_SOFT_RESET_BIT);
	for (off = MSVDX_COMMS_FW_STATUS(hw->comms_base);
	     off <= MSVDX_COMMS_TO_MTX_WRT(hw->comms_base); off += 4U)
		hw_wr(hw, off, 0);
	hw_wr(hw, MSVDX_FE_WDT_CM0, MSVDX_FE_WDT_CM0_INIT);
	hw_wr(hw, MSVDX_BE_WDT_CM0, MSVDX_BE_WDT_CM0_INIT);

	bank_reg = hw_rd(hw, MSVDX_MTX_RAM_BANK);
	bank_exp = (bank_reg >> MSVDX_MTX_RAM_BANK_SIZE_SHIFT) & MSVDX_MTX_RAM_BANK_SIZE_MASK;
	if (bank_exp > 13U)
		return POULSBACK_ERRSITE(-EIO);
	hw->ram_bank_bytes = 1U << (bank_exp + 2U);
	geom.bank_bytes = hw->ram_bank_bytes;
	geom.code_bytes = min_t(u32, MSVDX_FW_MAX_REGION_BYTES, 8U * hw->ram_bank_bytes);
	geom.data_bytes = geom.code_bytes;

	if (msvdx_fw_plan_ours(hw->fw_blob, hw->fw_blob_bytes, &geom, plan) != MSVDX_FW_OK)
		return POULSBACK_ERRSITE(-EINVAL);
	ret = hw_transfer_chunks(hw, plan, hw->fw_blob, false);
	if (!ret)
		ret = hw_transfer_chunks(hw, plan, hw->fw_blob, true);
	if (ret)
		return ret;

	ret = hw_write_mtx_core_reg(hw, MSVDX_MTX_REG_PC, MSVDX_FW_CODE_BASE);
	if (ret)
		return ret;
	hw_wr(hw, MSVDX_MTX_ENABLE, MSVDX_MTX_ENABLE_BIT);
	if (hw_poll(hw, MSVDX_COMMS_SIGNATURE(hw->comms_base), 0xFFFFFFFFU, MSVDX_FW_SIGNATURE,
		    MSVDX_SIG_TIMEOUT_US, true)) {
		drm_err(dev, "MSVDX MTX failed to write signature (got 0x%08x)\n",
			hw_rd(hw, MSVDX_COMMS_SIGNATURE(hw->comms_base)));
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	}
	ret = hw_resolve_rings(hw, prof);
	if (ret)
		return ret;
	return 0;
}

/* Copies the image to little-endian bytes for the parser and later reloads. No hash: it is the
 * module's own data. */
static int hw_load_ours(struct drm_device *dev, struct poulsback_msvdx_hw *hw, bool vdc_owned,
			bool *hw_touched)
{
	const size_t words = ARRAY_SIZE(poulsback_msvdx_fw_image);
	u8 *copy = kmalloc_array(words, 4, GFP_KERNEL);
	struct msvdx_fw_view view;
	enum msvdx_fw_status st;
	size_t i;
	int ret;

	if (!copy)
		return POULSBACK_ERRSITE(-ENOMEM);
	for (i = 0; i < words; ++i)
		put_unaligned_le32(poulsback_msvdx_fw_image[i], copy + 4 * i);
	/* Checked before any register write: a bad image refuses. */
	st = msvdx_fw_parse_ours(copy, words * 4, &view);
	if (st != MSVDX_FW_OK) {
		drm_err(dev, "MSVDX built-in firmware rejected (status=%u size=%zu B); refusing\n",
			(unsigned)st, words * 4);
		kfree(copy);
		return POULSBACK_REFUSE(-EINVAL);
	}
	hw->fw_blob = copy;
	hw->fw_blob_bytes = words * 4;
	if (hw_touched)
		*hw_touched = true;
	ret = poulsback_msvdx_hw_reload_fw(dev, hw, vdc_owned);
	if (!ret)
		drm_info(
			dev,
			"MSVDX poulsback firmware (built in) verified & booted (bank=%u B rings=%u@0x%x/%u@0x%x w)\n",
			hw->ram_bank_bytes, hw->to_mtx_words, hw->to_mtx_off, hw->to_host_words,
			hw->to_host_off);
	return ret;
}

int poulsback_msvdx_hw_load_fw(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
			       bool vdc_owned, bool *hw_touched)
{
	if (hw_touched)
		*hw_touched = false;
	if (!msvdx_fw_profile(hw->chip) || !hw->mapped)
		return POULSBACK_REFUSE(-ENODEV);
	if (hw->fw_blob) {
		if (hw_touched)
			*hw_touched = true;
		return poulsback_msvdx_hw_reload_fw(dev, hw, vdc_owned);
	}
	if (strcmp(video_fw, "poulsback")) {
		drm_err_once(
			dev,
			"MSVDX video_fw=%s unknown (poulsback is the only one); video disabled\n",
			video_fw);
		return POULSBACK_REFUSE(-EINVAL);
	}
	return hw_load_ours(dev, hw, vdc_owned, hw_touched);
}
