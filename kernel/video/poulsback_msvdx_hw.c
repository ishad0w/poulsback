// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_msvdx_hw.h"
#include "poulsback_msvdx_hw_io.h"
#include "msvdx_proto.h"
#include "msvdx_validate.h"
#include "poulsback_compat.h"
#include "poulsback_errsite.h"
#include "poulsback_msvdx_regs.h"
#include "poulsback_video_uapi.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "sgx535_debug.h"

#include <asm/cacheflush.h>
#include <drm/drm_print.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

#define MSVDX_RESET_TIMEOUT_US 100000U
#define MSVDX_DRAIN_TIMEOUT_US 1000U
#define MSVDX_DRAIN_ZERO_READS 10U

static void hw_free_page_array(struct page ***arr, u32 count)
{
	u32 i;
	if (!*arr)
		return;
	for (i = 0; i < count; i++)
		if ((*arr)[i])
			__free_page((*arr)[i]);
	kvfree(*arr);
	*arr = NULL;
}

static void hw_free_rendec(struct poulsback_msvdx_hw *hw)
{
	u32 s;

	for (s = 0; s < 2; s++) {
		hw_free_page_array(&hw->cmd_set[s], MSVDX_SHADOW_CMD_PAGES);
		if (hw->pt_set[s]) {
			__free_page(hw->pt_set[s]);
			hw->pt_set[s] = NULL;
		}
		if (hw->pd_set[s]) {
			__free_page(hw->pd_set[s]);
			hw->pd_set[s] = NULL;
		}
		hw->pd_phys_set[s] = 0;
		hw->rendec_pde_set[s] = 0;
		hw->cmd_stale[s] = false;
	}
	hw_free_page_array(&hw->rendec_pages, MSVDX_RENDEC_TOTAL_PAGES);
	hw->bound = 0;
	hw->msvdx_pd_phys = 0;
}

static int hw_alloc_pt_pages(struct page ***out, u32 count, u32 *pt, u32 pt_base)
{
	u32 i;
	*out = kvcalloc(count, sizeof(**out), GFP_KERNEL);
	if (!*out)
		return POULSBACK_ERRSITE(-ENOMEM);
	for (i = 0; i < count; i++) {
		struct page *pg = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
		if (!pg)
			return POULSBACK_ERRSITE(-ENOMEM);
		(*out)[i] = pg;
		clflush_cache_range(page_address(pg), PAGE_SIZE);
		if (poulsback_vm_pte(page_to_phys(pg), 0, &pt[pt_base + i]))
			return POULSBACK_ERRSITE(-EFAULT);
	}
	return 0;
}

static int hw_alloc_rendec(struct poulsback_msvdx_hw *hw)
{
	u32 *pt, *pd, word = 0, s;
	int ret;

	for (s = 0; s < 2; s++) {
		hw->pd_set[s] = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
		hw->pt_set[s] = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
		if (!hw->pd_set[s] || !hw->pt_set[s]) {
			ret = POULSBACK_ERRSITE(-ENOMEM);
			goto fail;
		}
	}
	/* The RENDEC pages, shared: set 1's table gets set 0's PTEs. */
	pt = page_address(hw->pt_set[0]);
	ret = hw_alloc_pt_pages(&hw->rendec_pages, MSVDX_RENDEC_TOTAL_PAGES, pt, 0);
	if (ret)
		goto fail;
	memcpy(page_address(hw->pt_set[1]), pt, MSVDX_RENDEC_TOTAL_PAGES * sizeof(*pt));
	hw->rendec_pde_index = poulsback_vm_pde_index(POULSBACK_VM_MSVDX_RENDEC_VA);
	for (s = 0; s < 2; s++) {
		pt = page_address(hw->pt_set[s]);
		ret = hw_alloc_pt_pages(&hw->cmd_set[s], MSVDX_SHADOW_CMD_PAGES, pt,
					MSVDX_RENDEC_TOTAL_PAGES);
		if (ret)
			goto fail;
		clflush_cache_range(pt, PAGE_SIZE);
		if (poulsback_vm_pde(page_to_phys(hw->pt_set[s]), &word)) {
			ret = POULSBACK_ERRSITE(-EFAULT);
			goto fail;
		}
		hw->rendec_pde_set[s] = word;
		hw->pd_phys_set[s] = (u32)page_to_phys(hw->pd_set[s]);
		pd = page_address(hw->pd_set[s]);
		pd[hw->rendec_pde_index] = word;
		clflush_cache_range(pd, PAGE_SIZE);
	}
	hw->bound = 0;
	hw->msvdx_pd_phys = hw->pd_phys_set[0];
	return 0;
fail:
	hw_free_rendec(hw);
	return ret;
}

/* Safety rule S4 (docs/hardware/video-firmware.md): stops what can still write before the unit is
 * reset; the MSVDX soft reset resets neither the MTX nor the DMA controller. An MTX thread turned
 * off must read back off, with TOFF or TSTOPPED set (an off thread can show TOFF alone), and every
 * DMA channel's enables must read back clear. The directory is untouched, so a transfer cut short
 * stays inside the job's mappings. A stop that does not take is a failed reset (HOLD). */
static int hw_stop_writers(struct poulsback_msvdx_hw *hw)
{
	const u32 busy = MSVDX_DMAC_COUNT_EN | MSVDX_DMAC_COUNT_LIST_EN;
	u32 ch, off, count;
	int ret = 0;

	count = hw_rd(hw, MSVDX_MTX_ENABLE);
	if (count & MSVDX_MTX_ENABLE_BIT) {
		hw_wr(hw, MSVDX_MTX_ENABLE, MSVDX_MTX_ENABLE_TOFF);
		if (readl_poll_timeout_atomic(
			    hw->regs + MSVDX_MTX_ENABLE, count,
			    !(count & MSVDX_MTX_ENABLE_BIT) &&
				    (count & (MSVDX_MTX_ENABLE_TOFF | MSVDX_MTX_ENABLE_TSTOPPED)),
			    1, MSVDX_MTX_REG_TIMEOUT_US))
			ret = POULSBACK_ERRSITE(-ETIMEDOUT);
	}
	hw_wr(hw, MSVDX_MTX_SOFT_RESET, MSVDX_MTX_SOFT_RESET_BIT);
	for (ch = 0; ch < MSVDX_DMAC_CHANNELS; ch++) {
		off = ch * MSVDX_DMAC_CHANNEL_SPAN;
		count = hw_rd(hw, MSVDX_DMAC_COUNT_CH0 + off);
		hw_wr(hw, MSVDX_DMAC_COUNT_CH0 + off, count | MSVDX_DMAC_COUNT_SRST);
		(void)hw_rd(hw, MSVDX_DMAC_COUNT_CH0 + off);
		udelay(10);
		hw_wr(hw, MSVDX_DMAC_COUNT_CH0 + off, count & ~(busy | MSVDX_DMAC_COUNT_SRST));
		hw_wr(hw, MSVDX_DMAC_IRQ_STAT_CH0 + off, 0);
		if (!ret && (hw_rd(hw, MSVDX_DMAC_COUNT_CH0 + off) & busy))
			ret = POULSBACK_ERRSITE(-EIO);
	}
	return ret;
}

/* MMU_MEM_REQ bits 7:0 count the unit's memory reads still in flight (msvdx_core_regs_io2.h,
 * CR_MEM_REQ_STAT_READS). The MMU is paused (hw_soft_reset): reads already issued finish, and
 * the writer stop can still start a few that finish too (2-12 within 35 us measured). The wait ends when MSVDX_DRAIN_ZERO_READS reads in a row show none, as the Medfield
 * reset repeats its zero wait 10 times (Cedarview 50 times), or after MSVDX_DRAIN_TIMEOUT_US. A
 * count that went below 0 (8 bits, seen as 0xf5) waits like any other. Returns the last raw
 * MMU_MEM_REQ; *seen is the most reads any read showed. */
static u32 hw_wait_reads(struct poulsback_msvdx_hw *hw, u32 *seen)
{
	ktime_t t0 = ktime_get();
	u32 zeros = 0, raw, left;

	*seen = 0;
	for (;;) {
		raw = hw_rd(hw, MSVDX_MMU_MEM_REQ);
		left = raw & MSVDX_MMU_MEM_REQ_READS;
		if (left > *seen)
			*seen = left;
		zeros = left ? 0 : zeros + 1;
		if (zeros == MSVDX_DRAIN_ZERO_READS ||
		    ktime_us_delta(ktime_get(), t0) > MSVDX_DRAIN_TIMEOUT_US)
			return raw;
		if (left)
			usleep_range(10, 20);
	}
}

/* Observed on one Poulsbo machine (vendor firmware, garbled MPEG-4): the job after the reset that
 * followed a firmware panic hung with 11 reads outstanding and no MMU fault. So any count found is
 * logged (STAGE names the drain); a drain that does not end is no HOLD. */
static void hw_drain_reads(struct drm_device *dev, struct poulsback_msvdx_hw *hw, const char *stage)
{
	static DEFINE_RATELIMIT_STATE(drained, DEFAULT_RATELIMIT_INTERVAL, DEFAULT_RATELIMIT_BURST);
	ktime_t t0 = ktime_get();
	u32 first, raw = hw_wait_reads(hw, &first), left = raw & MSVDX_MMU_MEM_REQ_READS;

	if (!first)
		return;
	if (left)
		hw->drain_left++;
	/* Reads left are the evidence for a later stall: never rate-limited. A corrupt stream
	 * repeats drains that end at zero. */
	if (left || __ratelimit(&drained))
		drm_warn(dev,
			 "MSVDX reset with %u memory reads in flight%s: %u left after %lld us "
			 "(MMU_MEM_REQ 0x%08x, drains left %u)\n",
			 first, stage, left, ktime_us_delta(ktime_get(), t0), raw, hw->drain_left);
}

static int hw_s3_after_drain(struct drm_device *dev, struct poulsback_msvdx_hw *hw);

static int hw_soft_reset(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
	u32 raw;
	int ret;

	/* As the vendor resets that drain do (Cedarview and Medfield psb_msvdxinit.c
	 * psb_msvdx_reset), the MMU is paused and its reads drained before any unit is reset, while
	 * every requester is intact. Hypothesis: a DMA channel reset with reads in flight leaves
	 * reads the count no longer shows (it fell below 0 after such resets), and the next job's
	 * first DMA stalls. Then the S4 stop, the pause again (a running image could write
	 * MMU_CONTROL0), a second drain, the S3 re-read of a register left unread
	 * (hw_s3_after_drain), and the reset. The directory stays; hw_setup_mmu_rendec ends the
	 * pause. */
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	hw_wr(hw, MSVDX_MMU_CONTROL0, MSVDX_MMU_CTRL0_PAUSE);
	hw_drain_reads(dev, hw, "");
	ret = hw_stop_writers(hw);
	if (ret)
		return ret;
	hw_wr(hw, MSVDX_MMU_CONTROL0, MSVDX_MMU_CTRL0_PAUSE);
	hw_drain_reads(dev, hw, " after the writer stop");
	ret = hw_s3_after_drain(dev, hw);
	if (ret)
		return ret;
	hw_wr(hw, MSVDX_CONTROL, MSVDX_CONTROL_SW_RESET_ALL);
	ret = hw_poll(hw, MSVDX_CONTROL, MSVDX_CONTROL_SOFT_RESET, 0, MSVDX_RESET_TIMEOUT_US, true);
	if (ret)
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	/* Reads that return after the reset show here, or a count it keeps: never rate-limited
	 * either. */
	raw = hw_rd(hw, MSVDX_MMU_MEM_REQ);
	if (raw & MSVDX_MMU_MEM_REQ_READS)
		drm_warn(dev, "MSVDX reset: MMU_MEM_REQ 0x%08x after the soft reset (%u resets)\n",
			 raw, ++hw->reset_memreq_left);
	hw_wr(hw, MSVDX_HOST_INTERRUPT_ENABLE, 0);
	hw_wr(hw, MSVDX_INTERRUPT_CLEAR, 0xFFFFFFFFU);
	(void)hw_rd(hw, MSVDX_INTERRUPT_CLEAR);
	return 0;
}

int poulsback_msvdx_hw_invaldc(struct poulsback_msvdx_hw *hw)
{
	u32 base = hw_rd(hw, MSVDX_MMU_CONTROL0) & ~0x0FU;
	hw_wr(hw, MSVDX_MMU_CONTROL0, base | MSVDX_MMU_CTRL0_FLUSH_INVALDC);
	(void)hw_rd(hw, MSVDX_MMU_CONTROL0);
	hw_wr(hw, MSVDX_MMU_CONTROL0, base);
	return (hw_rd(hw, MSVDX_MMU_CONTROL0) & 0x0FU) == 0 ? 0 : POULSBACK_ERRSITE(-EIO);
}

static void hw_write_all_dir_bases(struct poulsback_msvdx_hw *hw, u32 pd)
{
	hw_wr(hw, MSVDX_MMU_DIR_LIST_BASE0, pd);
	hw_wr(hw, MSVDX_MMU_DIR_LIST_BASE1, pd);
	hw_wr(hw, MSVDX_MMU_DIR_LIST_BASE2, pd);
	hw_wr(hw, MSVDX_MMU_DIR_LIST_BASE3, pd);
}

static int poulsback_msvdx_hw_bind_pd(struct poulsback_msvdx_hw *hw, u32 pd)
{
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	hw_write_all_dir_bases(hw, pd);
	return poulsback_msvdx_hw_invaldc(hw);
}

static void hw_program_rendec_regs(struct poulsback_msvdx_hw *hw)
{
	u32 i;
	hw_wr(hw, MSVDX_RENDEC_BASE_ADDR0, POULSBACK_VM_MSVDX_RENDEC_A_VA);
	hw_wr(hw, MSVDX_RENDEC_BASE_ADDR1, POULSBACK_VM_MSVDX_RENDEC_B_VA);
	hw_wr(hw, MSVDX_RENDEC_BUFFER_SIZE, (MSVDX_RENDEC_B_PAGES << 16) | MSVDX_RENDEC_A_PAGES);
	hw_wr(hw, MSVDX_RENDEC_CONTROL1, MSVDX_RENDEC_CONTROL1_INIT);
	for (i = 0; i < MSVDX_RENDEC_CONTEXT_COUNT; i++)
		hw_wr(hw, MSVDX_RENDEC_CONTEXT0 + i * 4U, MSVDX_RENDEC_CONTEXT_INIT);
	hw_wr(hw, MSVDX_RENDEC_CONTROL0, 1U);
}

static int hw_setup_mmu_rendec(struct poulsback_msvdx_hw *hw)
{
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	hw_wr(hw, MSVDX_MMU_BANK_INDEX, 0);
	hw_write_all_dir_bases(hw, hw->msvdx_pd_phys);
	hw_wr(hw, MSVDX_MMU_CONTROL0, 0);
	if (poulsback_msvdx_hw_invaldc(hw))
		return POULSBACK_ERRSITE(-EIO);
	hw_program_rendec_regs(hw);
	return 0;
}

/* Disables the VED's hardware auto-clock-gating on Lincroft; otherwise a single-envelope KICKI can
 * lose the MTX clocks mid-dispatch. Only while the caller holds the display's power (VDC_OWNED) and
 * both islands report awake. */
static void hw_disable_lincroft_clock_gating(struct drm_device *dev,
					     const struct poulsback_msvdx_hw *hw, bool vdc_owned)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 display, decoder, before, after;

	if (hw->chip != MSVDX_FW_CHIP_LINCROFT)
		return;
	if (!vdc_owned || !dev_priv->vdc_reg || !hw->power_on || !dev_priv->ospm_base ||
	    !dev_priv->apm_base) {
		drm_warn(dev, "MSVDX VDC clock gating skipped (owned=%u power=%u)\n",
			 (unsigned)vdc_owned, (unsigned)hw->power_on);
		return;
	}
	display = inl(dev_priv->ospm_base + PSB_PM_SSS);
	decoder = inl(dev_priv->apm_base + PSB_APM_STS);
	if (display == U32_MAX || (display & PSB_PWRGT_DISPLAY_MASK) || decoder == U32_MAX ||
	    (decoder & PSB_PWRGT_VID_DEC_MASK)) {
		drm_warn(dev, "MSVDX VDC clock gating skipped (disp=0x%08x dec=0x%08x)\n", display,
			 decoder);
		return;
	}
	before = PSB_RVDC32(PSB_MSVDX_CLOCKGATING);
	if (before == U32_MAX) {
		drm_warn(dev, "MSVDX VDC clock gating unreadable\n");
		return;
	}
	if ((before & MSVDX_VDC_CLOCKGATING_DISABLE) != MSVDX_VDC_CLOCKGATING_DISABLE) {
		PSB_WVDC32(before | MSVDX_VDC_CLOCKGATING_DISABLE, PSB_MSVDX_CLOCKGATING);
		after = PSB_RVDC32(PSB_MSVDX_CLOCKGATING);
		if ((after & MSVDX_VDC_CLOCKGATING_DISABLE) != MSVDX_VDC_CLOCKGATING_DISABLE)
			drm_warn(dev, "MSVDX VDC clock gating unlatched: 0x%08x -> 0x%08x\n",
				 before, after);
		else if (sgx535_debug_on(SGX535_DEBUG_DMESG))
			drm_info(dev, "MSVDX VDC clock gating 0x%08x -> 0x%08x\n", before, after);
	}
}

/* Prepares a job in the unbound directory set, which the caller binds in its final admission
 * (poulsback_msvdx_hw_bind_prepared): a HOLD before that leaves the bound set as the unit last saw
 * it. Only the RENDEC pages and registers are both sets'. On a change of file (WIPE_RENDEC) each
 * page is cleared, and the registers are programmed, only while GATE admits. A HOLD inside one
 * page's clear lets that page's zeros follow it: no MMIO, no other file's bytes. */
int poulsback_msvdx_hw_prepare_job(struct poulsback_msvdx_hw *hw, struct poulsback_vm *vm,
				   const struct msvdx_validate_bo *bos, u32 bo_count,
				   const u8 *cmd_buf, u32 cmd_len, struct page *state_page,
				   bool wipe_rendec, const struct msvdx_live_gate *gate)
{
	const u32 next = hw->bound ^ 1U;
	u32 *pd = page_address(hw->pd_set[next]);
	u32 *pt = page_address(hw->pt_set[next]);
	struct page **cmd = hw->cmd_set[next];
	unsigned long flags;
	u32 i, off;

	/* The bind's INVALDC drops the previous job's translation. */
	if (!WARN_ON_ONCE(poulsback_vm_pte(page_to_phys(state_page), 0, &pt[MSVDX_STATE_PT_INDEX])))
		clflush_cache_range(&pt[MSVDX_STATE_PT_INDEX], sizeof(*pt));

	if (wipe_rendec) {
		for (i = 0; i < MSVDX_RENDEC_TOTAL_PAGES; i++) {
			void *p;

			if (!gate->enter(gate->ctx, &flags))
				return POULSBACK_ERRSITE(-EIO);
			gate->exit(gate->ctx, flags);
			p = page_address(hw->rendec_pages[i]);
			memset(p, 0, PAGE_SIZE);
			clflush_cache_range(p, PAGE_SIZE);
		}
		if (!gate->enter(gate->ctx, &flags))
			return POULSBACK_ERRSITE(-EIO);
		hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
		hw_program_rendec_regs(hw);
		gate->exit(gate->ctx, flags);
		/* Both sets' command pages: each is cleared before its next use. */
		hw->cmd_stale[0] = true;
		hw->cmd_stale[1] = true;
	}
	if (hw->cmd_stale[next]) {
		for (i = 0; i < MSVDX_SHADOW_CMD_PAGES; i++) {
			void *p = page_address(cmd[i]);
			memset(p, 0, PAGE_SIZE);
			clflush_cache_range(p, PAGE_SIZE);
		}
		hw->cmd_stale[next] = false;
	}

	for (off = 0; off < cmd_len; off += PAGE_SIZE) {
		u32 pg_idx = off >> PAGE_SHIFT;
		u32 chunk = min_t(u32, PAGE_SIZE, cmd_len - off);
		u8 *dst = page_address(cmd[pg_idx]);
		memcpy(dst, cmd_buf + off, chunk);
		if (chunk < PAGE_SIZE)
			memset(dst + chunk, 0, PAGE_SIZE - chunk);
		clflush_cache_range(dst, PAGE_SIZE);
	}

	/* Only this job's BO PDEs, copied from its space, and the private RENDEC, command and state
	 * PDE. */
	memset(pd, 0, PAGE_SIZE);
	for (i = 0; i < bo_count; i++) {
		u64 va = (u64)bos[i].gpu_va;
		u64 end = va + (u64)bos[i].size;
		u64 cur = va & ~((1ULL << 22) - 1ULL);
		while (cur < end) {
			u32 idx = poulsback_vm_pde_index(cur);
			if (!pd[idx]) {
				u32 pde = 0, pte = 0;
				poulsback_vm_peek(vm, cur, &pde, &pte);
				pd[idx] = pde;
			}
			cur += (1ULL << 22);
		}
	}
	pd[hw->rendec_pde_index] = hw->rendec_pde_set[next];
	clflush_cache_range(pd, PAGE_SIZE);
	return 0;
}

/* VA's entries in the bound directory and the table behind it; VM is the job's space (NULL: none).
 * True when VA is mapped and the bound PDE is the one its source holds (rendec_pde_set, or VM's
 * directory): a different word in the directory page is unknown state. */
bool poulsback_msvdx_hw_peek(const struct poulsback_msvdx_hw *hw, struct poulsback_vm *vm, u32 va,
			     u32 *pde, u32 *pte)
{
	const u32 *pd = page_address(hw->pd_set[hw->bound]);
	const u32 *pt = page_address(hw->pt_set[hw->bound]);
	u32 idx = poulsback_vm_pde_index(va), vm_pde;

	*pde = pd[idx];
	*pte = 0;
	if (!(*pde & POULSBACK_VM_PTE_VALID))
		return false;
	if (idx == hw->rendec_pde_index) {
		*pte = pt[poulsback_vm_pte_index(va)];
		vm_pde = hw->rendec_pde_set[hw->bound];
	} else if (vm) {
		poulsback_vm_peek(vm, va, &vm_pde, pte);
	} else {
		return false;
	}
	return *pde == vm_pde && (*pte & POULSBACK_VM_PTE_VALID);
}

/* The render envelopes carry it. */
u32 poulsback_msvdx_hw_prepared_pd(const struct poulsback_msvdx_hw *hw)
{
	return hw->pd_phys_set[hw->bound ^ 1U];
}

/* In the caller's final admission. The prepared set counts as bound even if the INVALDC fails: the
 * bases name it. */
int poulsback_msvdx_hw_bind_prepared(struct poulsback_msvdx_hw *hw)
{
	hw->bound ^= 1U;
	hw->msvdx_pd_phys = hw->pd_phys_set[hw->bound];
	return poulsback_msvdx_hw_bind_pd(hw, hw->msvdx_pd_phys);
}

int poulsback_msvdx_hw_map(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	const struct msvdx_fw_profile *prof;
	int ret;

	if (IS_PSB(dev)) {
		hw->chip = MSVDX_FW_CHIP_POULSBO;
		hw->mmio_base = MSVDX_PLB_MMIO_BASE;
		hw->mmio_size = MSVDX_PLB_MMIO_SIZE;
		hw->stride_mask = POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 |
				  POULSBACK_VIDEO_STRIDE_2048 | POULSBACK_VIDEO_STRIDE_4096;
	} else if (IS_MRST(dev)) {
		hw->chip = MSVDX_FW_CHIP_LINCROFT;
		hw->mmio_base = MSVDX_LNC_MMIO_BASE;
		hw->mmio_size = MSVDX_LNC_MMIO_SIZE;
		hw->stride_mask = POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 |
				  POULSBACK_VIDEO_STRIDE_2048 | POULSBACK_VIDEO_STRIDE_4096 |
				  POULSBACK_VIDEO_STRIDE_1280;
	} else {
		return POULSBACK_REFUSE(-ENODEV);
	}
	prof = msvdx_fw_profile(hw->chip);
	if (!prof)
		return POULSBACK_REFUSE(-ENODEV);
	hw->comms_base = prof->comms_area_addr;
	hw->chip_id = pdev->device;
	pci_read_config_byte(pdev, PCI_REVISION_ID, &hw->pci_rev);

	ret = psb_msvdx_power(dev, true);
	if (ret)
		return POULSBACK_ERRSITE(ret);
	hw->power_on = true;

	hw->regs = ioremap(dev_priv->vdc_phys_start + hw->mmio_base, hw->mmio_size);
	if (!hw->regs) {
		(void)psb_msvdx_power(dev, false);
		hw->power_on = false;
		return POULSBACK_ERRSITE(-ENOMEM);
	}
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	hw->core_id = hw_rd(hw, MSVDX_CORE_ID);
	hw->core_rev = hw_rd(hw, MSVDX_CORE_REV);
	if (!hw->core_id || hw->core_id == U32_MAX || hw->core_rev == U32_MAX) {
		iounmap(hw->regs);
		hw->regs = NULL;
		(void)psb_msvdx_power(dev, false);
		hw->power_on = false;
		return POULSBACK_ERRSITE(-EIO);
	}
	ret = hw_alloc_rendec(hw);
	if (ret) {
		iounmap(hw->regs);
		hw->regs = NULL;
		(void)psb_msvdx_power(dev, false);
		hw->power_on = false;
		return ret;
	}
	hw->mapped = true;
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_MINIMAL);
	drm_info(dev, "MSVDX probed: chip 0x%04x rev 0x%02x core_id 0x%08x core_rev 0x%08x\n",
		 hw->chip_id, hw->pci_rev, hw->core_id, hw->core_rev);
	return 0;
}

int poulsback_msvdx_hw_reload_fw(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				 bool vdc_owned)
{
	const struct msvdx_fw_profile *prof = msvdx_fw_profile(hw->chip);
	int ret;

	if (!prof || !hw->mapped || !hw->fw_blob)
		return POULSBACK_REFUSE(-EINVAL);
	if (!hw->power_on) {
		ret = psb_msvdx_power(dev, true);
		if (ret)
			return POULSBACK_ERRSITE(ret);
		hw->power_on = true;
	}
	ret = hw_soft_reset(dev, hw);
	if (ret)
		return ret;
	ret = hw_setup_mmu_rendec(hw);
	if (ret)
		return ret;
	hw_disable_lincroft_clock_gating(dev, hw, vdc_owned);

	ret = poulsback_msvdx_fw_upload(dev, hw, prof);
	if (ret)
		return ret;
	/* S3: the host owns all four directory bases from the boot on. Bind the
	 * directory again after the image's init, as before a job, so that an
	 * unload before the first job compares equal whatever the init stored
	 * (an image that stores 0 to DIR_LIST_BASE2/3 there ended in a HOLD at
	 * unload). MMU_BANK_INDEX is left to the image. */
	ret = poulsback_msvdx_hw_bind_pd(hw, hw->msvdx_pd_phys);
	if (ret)
		return ret;
	hw_wr(hw, MSVDX_INTERRUPT_CLEAR, 0xFFFFFFFFU);
	hw_wr(hw, MSVDX_HOST_INTERRUPT_ENABLE, MSVDX_IRQ_ENABLE_MASK);
	if (hw->chip != MSVDX_FW_CHIP_LINCROFT)
		hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_MINIMAL);
	hw->fw_ready = true;
	return 0;
}

/* Reload of a unit that may still be running. Its interrupt is masked while LIVE admits it, so that
 * ADMIT, the caller's drain and final check, runs with no handler left to race it. A refusal (HOLD
 * won) returns before the reset. INTERRUPT_STATUS latches bits the enable leaves out: our
 * firmware's slice engine polls such bits (kernel/video/fw/slice.s .Lev_poll). Inferred: the MTX
 * and MMU-fault bits latch with the enable at 0 too, so ADMIT sees them. */
int poulsback_msvdx_hw_reload_admitted(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				       bool vdc_owned, const struct msvdx_live_gate *live,
				       int (*admit)(void *ctx))
{
	unsigned long flags;
	int ret;

	if (!hw->mapped || !hw->fw_blob)
		return POULSBACK_REFUSE(-EINVAL);
	if (!live->enter(live->ctx, &flags))
		return POULSBACK_ERRSITE(-EIO);
	/* A powered-off island (Oak Trail APM) takes no MMIO and raises nothing. */
	if (hw->power_on) {
		hw_wr(hw, MSVDX_HOST_INTERRUPT_ENABLE, 0);
		(void)hw_rd(hw, MSVDX_HOST_INTERRUPT_ENABLE);
	}
	live->exit(live->ctx, flags);
	ret = admit(live->ctx);
	if (ret)
		return ret;
	return poulsback_msvdx_hw_reload_fw(dev, hw, vdc_owned);
}

/* A HW_PANIC is HOLD unless it follows the CMD_FAILED (or MMU fault) that ended the job, with no
 * job fed since. Even then an expired DMA wait is HOLD, as the channel's progress is unknown,
 * except after an MMU fault, whose paused MMU stops the channel. */
enum msvdx_panic_action poulsback_msvdx_hw_panic_action(u32 panic_word, bool job_active,
							bool last_failed, bool after_fault)
{
	if (job_active || !last_failed)
		return MSVDX_PANIC_HOLD;
	if (!after_fault && msvdx_panic_reason(panic_word) == MSVDX_PANIC_REASON_TIMEOUT &&
	    msvdx_panic_wait_site(msvdx_panic_info(panic_word)) == MSVDX_PANIC_SITE_DMA)
		return MSVDX_PANIC_HOLD;
	return MSVDX_PANIC_RESET;
}

int poulsback_msvdx_hw_send_msg(struct poulsback_msvdx_hw *hw, const u8 *msg, size_t bytes)
{
	struct msvdx_ring_plan plan;
	enum msvdx_ring_status st;
	u32 rd, wr, idx, i;

	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	rd = hw_rd(hw, MSVDX_COMMS_TO_MTX_RD(hw->comms_base));
	wr = hw_rd(hw, MSVDX_COMMS_TO_MTX_WRT(hw->comms_base));
	st = msvdx_ring_plan_words(msg, bytes, hw->to_mtx_words, rd, wr, &plan);
	if (st == MSVDX_RING_FULL)
		return -EAGAIN;
	if (st != MSVDX_RING_OK)
		return POULSBACK_ERRSITE(-EIO);
	idx = plan.initial_write;
	for (i = 0; i < plan.word_count; i++) {
		hw_wr(hw, hw->to_mtx_off + idx * 4U, plan.words[i]);
		if (++idx >= hw->to_mtx_words)
			idx = 0;
	}
	hw_wr(hw, MSVDX_COMMS_TO_MTX_WRT(hw->comms_base), plan.final_write);
	wmb();
	hw_wr(hw, MSVDX_MTX_KICKI, 1U);
	if (hw->chip == MSVDX_FW_CHIP_LINCROFT)
		(void)hw_rd(hw, MSVDX_INTERRUPT_STATUS); /* Drain the posted KICKI. */
	return 0;
}

int poulsback_msvdx_hw_pop_reply(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				 struct msvdx_reply *reply)
{
	u8 buf[MSVDX_MAX_ENVELOPE_BYTES];
	u32 rd, wr, occupied, w0, msg_bytes, msg_words, i;

	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	rd = hw_rd(hw, MSVDX_COMMS_TO_HOST_RD(hw->comms_base));
	wr = hw_rd(hw, MSVDX_COMMS_TO_HOST_WRT(hw->comms_base));
	if (rd >= hw->to_host_words || wr >= hw->to_host_words)
		return POULSBACK_ERRSITE(-EIO);
	if (rd == wr)
		return 0;
	occupied = wr > rd ? wr - rd : hw->to_host_words - rd + wr;
	w0 = hw_rd(hw, hw->to_host_off + rd * 4U);
	msg_bytes = w0 & 0xFFU;
	msg_words = msg_bytes / 4U;
	if (msg_bytes < 4U || msg_bytes > sizeof(buf) || (msg_bytes & 3U) ||
	    msg_words >= hw->to_host_words)
		goto malformed;
	/* Only words before the sampled WRT belong to this publication. */
	if (msg_words > occupied)
		return 0;
	put_unaligned_le32(w0, buf);
	if (++rd >= hw->to_host_words)
		rd = 0;
	for (i = 1; i < msg_words; i++) {
		u32 word = hw_rd(hw, hw->to_host_off + rd * 4U);
		put_unaligned_le32(word, buf + i * 4U);
		if (++rd >= hw->to_host_words)
			rd = 0;
	}
	if (msvdx_proto_classify_reply(buf, msg_bytes, reply) != MSVDX_OK)
		goto malformed;
	hw_wr(hw, MSVDX_COMMS_TO_HOST_RD(hw->comms_base), rd);
	return 1;

malformed:
	drm_err(dev, "MSVDX malformed MTX reply (%u B id=0x%02x)\n", msg_bytes, (w0 >> 8) & 0xFFU);
	return POULSBACK_ERRSITE(-EIO);
}

void poulsback_msvdx_hw_set_idle_clocks(struct poulsback_msvdx_hw *hw)
{
	u32 fw_stat, rd, wr;
	if (!hw->mapped || !hw->fw_ready || hw->chip == MSVDX_FW_CHIP_LINCROFT)
		return;
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	fw_stat = hw_rd(hw, MSVDX_COMMS_FW_STATUS(hw->comms_base));
	rd = hw_rd(hw, MSVDX_COMMS_TO_MTX_RD(hw->comms_base));
	wr = hw_rd(hw, MSVDX_COMMS_TO_MTX_WRT(hw->comms_base));
	if ((fw_stat & MSVDX_FW_STATUS_HW_IDLE) && rd == wr)
		hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_MINIMAL);
}

static u32 hw_s3_read(void *ctx, u32 reg)
{
	return hw_rd(ctx, reg);
}

static void hw_s3_wait(void *ctx)
{
	(void)ctx;
	udelay(MSVDX_S3_REREAD_GAP_US);
}

static u64 hw_s3_now(void *ctx)
{
	(void)ctx;
	return ktime_get_ns();
}

/* Safety rule S3 (docs/hardware/video-firmware.md): compares the MMU and RENDEC state with what the
 * host programmed (hw_setup_mmu_rendec, bind_pd). No firmware needs to change it once fw_ready is
 * set: ours never stores there (check-msvdx-fw rule S1), and reload_fw
 * binds the directory again after the signature, so any difference is
 * unknown state. The directory bases compare by page address: bit 0 of a
 * page-directory word is an invalidate request. MMU_BANK_INDEX is not
 * compared: with all four directory bases checked, every bank it can name is
 * our directory. MMU_CONTROL0 leaves out its FLUSH and INVALDC request
 * bits (INVALDC can read back set) and PAUSE, which stops MMU requests and
 * cannot reach memory past the directory; the reset clears
 * PAUSE.
 *
 * A recovery clears the sticky SYS_COMMAND_TIMEOUT, on which our firmware would fail the next job
 * (fw/abi.s EV_ERROR_HI). That hides no decode timeout only because every caller checks after the
 * job's last reply, with nothing fed since. */
enum msvdx_s3_verdict poulsback_msvdx_hw_check_state(struct poulsback_msvdx_hw *hw,
						     struct msvdx_s3_diff *diff, u32 irq_ref,
						     bool reset_follows)
{
	const struct msvdx_s3_reg expect[] = {
		{MSVDX_MMU_DIR_LIST_BASE0, MSVDX_MMU_DIR_ADDR_MASK, hw->msvdx_pd_phys, false},
		{MSVDX_MMU_DIR_LIST_BASE1, MSVDX_MMU_DIR_ADDR_MASK, hw->msvdx_pd_phys, false},
		{MSVDX_MMU_DIR_LIST_BASE2, MSVDX_MMU_DIR_ADDR_MASK, hw->msvdx_pd_phys, false},
		{MSVDX_MMU_DIR_LIST_BASE3, MSVDX_MMU_DIR_ADDR_MASK, hw->msvdx_pd_phys, false},
		{MSVDX_MMU_CONTROL0, ~(MSVDX_MMU_CTRL0_FLUSH_INVALDC | MSVDX_MMU_CTRL0_PAUSE), 0,
		 false},
		{MSVDX_RENDEC_BASE_ADDR0, ~0U, POULSBACK_VM_MSVDX_RENDEC_A_VA, true},
		{MSVDX_RENDEC_BASE_ADDR1, ~0U, POULSBACK_VM_MSVDX_RENDEC_B_VA, true},
		{MSVDX_RENDEC_BUFFER_SIZE, ~0U, (MSVDX_RENDEC_B_PAGES << 16) | MSVDX_RENDEC_A_PAGES,
		 true},
	};
	const struct msvdx_s3_io io = {hw_s3_read, hw_s3_wait, hw_s3_now, hw,
				       MSVDX_INTERRUPT_STATUS};
	enum msvdx_s3_verdict verdict;

	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, MSVDX_CLK_ALL);
	hw->s3_unread_reg = 0;
	verdict = msvdx_s3_check(&io, expect, ARRAY_SIZE(expect), irq_ref, &hw->s3, diff);
	if (verdict == MSVDX_S3_RECOVERED) {
		hw_wr(hw, MSVDX_INTERRUPT_CLEAR, MSVDX_S3_SYS_COMMAND_TIMEOUT);
		(void)hw_rd(hw, MSVDX_INTERRUPT_CLEAR);
	}
	if (verdict == MSVDX_S3_UNREAD) {
		if (!reset_follows)
			return MSVDX_S3_HOLD;
		hw->s3_unread_reg = diff->reg;
		hw->s3_unread_want = diff->want;
	}
	return verdict;
}

/* Settles the register a check before this reset left unread (MSVDX_S3_UNREAD), with the writers
 * stopped, the MMU paused and its reads drained (msvdx_s3_after_drain). A register the bus still
 * does not answer lets the reset go on, which writes every RENDEC register again. Whatever the
 * register held, the RENDEC could only reach pages of the bound directory: its base registers take
 * MSVDX virtual addresses (POULSBACK_VM_MSVDX_RENDEC_A_VA and _B_VA, hw_setup_mmu_rendec), and the
 * check just compared all four directory bases with ours and MMU_CONTROL0 with 0 outside FLUSH,
 * INVALDC and PAUSE, so none of its four requester bypass bits was set (msvdx_core_regs_io2.h
 * CR_MMU_BYPASS_DMAC, _VEC, _VDMC and _VDEB, bits 24-27). A base of 0 lies below
 * POULSBACK_VM_START, which nothing maps: a fault, not a write. */
static int hw_s3_after_drain(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
	const struct msvdx_s3_io io = {hw_s3_read, hw_s3_wait, hw_s3_now, hw,
				       MSVDX_INTERRUPT_STATUS};
	struct msvdx_s3_diff diff = {.reg = hw->s3_unread_reg, .want = hw->s3_unread_want};

	if (!diff.reg)
		return 0;
	hw->s3_unread_reg = 0;
	hw_wr(hw, MSVDX_INTERRUPT_CLEAR, MSVDX_S3_SYS_COMMAND_TIMEOUT);
	(void)hw_rd(hw, MSVDX_INTERRUPT_CLEAR);
	switch (msvdx_s3_after_drain(&io, &diff)) {
	case MSVDX_S3_DRAIN_RECOVERED:
		drm_warn(dev,
			 "MSVDX S3 drain re-read: reg 0x%04x programmed value back after the "
			 "reset's read drain (%u since bind)\n",
			 diff.reg, ++hw->s3_drain_recovered);
		return 0;
	case MSVDX_S3_DRAIN_UNREADABLE:
		drm_warn(dev,
			 "MSVDX S3 unreadable: reg 0x%04x still reads 0 with bit 24 raised after "
			 "the read drain; MMU state matched, reset (%u since bind)\n",
			 diff.reg, ++hw->s3_unreadable_resets);
		return 0;
	case MSVDX_S3_DRAIN_HOLD:
		break;
	}
	drm_err(dev,
		"MSVDX state check after the read drain: reg 0x%04x = 0x%08x, programmed 0x%08x, "
		"re-reads %u\n",
		diff.reg, diff.got, diff.want, diff.rereads);
	return POULSBACK_ERRSITE(-EIO);
}

u32 poulsback_msvdx_hw_read_pc(const struct poulsback_msvdx_hw *hw)
{
	if (!hw->mapped)
		return U32_MAX;
	hw_wr(hw, MSVDX_MTX_RW_REQUEST, MSVDX_MTX_RW_RNW | MSVDX_MTX_REG_PC);
	if (hw_poll(hw, MSVDX_MTX_RW_REQUEST, MSVDX_MTX_RW_DREADY, MSVDX_MTX_RW_DREADY, 1000U,
		    false))
		return U32_MAX;
	return hw_rd(hw, MSVDX_MTX_RW_DATA);
}

int poulsback_msvdx_hw_suspend(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
	int reset_ret, pwr_ret;
	struct msvdx_s3_diff diff;

	if (!hw->mapped || !hw->power_on)
		return 0;
	/* S3 before this reset too. No reference INTERRUPT_STATUS here, so no difference is
	 * re-read. */
	if (hw->fw_ready && poulsback_msvdx_hw_check_state(hw, &diff, MSVDX_S3_NO_REFERENCE,
							   false) != MSVDX_S3_MATCH) {
		drm_err(dev,
			"MSVDX state check before suspend: reg 0x%04x = 0x%08x, programmed 0x%08x%s\n",
			diff.reg, diff.got, diff.want,
			diff.got == U32_MAX ? " (unit unreadable)" : "");
		return POULSBACK_ERRSITE(-EIO);
	}
	hw->fw_ready = false;
	reset_ret = hw_soft_reset(dev, hw);
	if (reset_ret)
		return reset_ret;
	hw_wr(hw, MSVDX_MAN_CLK_ENABLE, 0);
	/* From the request on the island may be off, also when it reports a failure: no MMIO, the
	 * HOLD's interrupt mask included. */
	hw->power_on = false;
	pwr_ret = psb_msvdx_power(dev, false);
	return pwr_ret ? POULSBACK_ERRSITE(pwr_ret) : 0;
}

void poulsback_msvdx_hw_unmap(struct drm_device *dev, struct poulsback_msvdx_hw *hw, bool wedged)
{
	if (!wedged) {
		if (!poulsback_msvdx_hw_suspend(dev, hw)) {
			hw_free_rendec(hw);
			if (hw->regs) {
				iounmap(hw->regs);
				hw->regs = NULL;
			}
			hw->mapped = false;
		}
	}
	kfree(hw->fw_blob);
	hw->fw_blob = NULL;
	hw->fw_blob_bytes = 0;
}
