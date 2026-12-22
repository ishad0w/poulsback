/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* MSVDX hardware access: reset, MMU directories, job binding, firmware upload and state checks. */
#ifndef POULSBACK_MSVDX_HW_H
#define POULSBACK_MSVDX_HW_H

#include "msvdx_firmware.h"
#include "msvdx_s3.h"
#include <linux/types.h>

struct drm_device;
struct msvdx_reply;
struct msvdx_validate_bo;
struct page;
struct poulsback_vm;

struct poulsback_msvdx_hw {
	void __iomem *regs;
	enum msvdx_fw_chip chip;
	u32 mmio_base, mmio_size, comms_base;
	u32 chip_id, core_id, core_rev, stride_mask;
	u32 to_host_off, to_host_words, to_mtx_off, to_mtx_words;
	u32 ram_bank_bytes;
	u8 pci_rev;
	/* The bound directory set and the one the next job is prepared in: each a private
	 * directory, its RENDEC table (with the job's state PTE) and its shadow command pages. Both
	 * tables map the same RENDEC pages. cmd_stale: the set's command pages still hold another
	 * file's. */
	struct page *pd_set[2], *pt_set[2];
	struct page **cmd_set[2];
	bool cmd_stale[2];
	u32 pd_phys_set[2], rendec_pde_set[2];
	u8 bound;
	struct page **rendec_pages;
	u32 rendec_pde_index, msvdx_pd_phys;
	/* The checked built-in container, kept for the reload of a resume or a reset. */
	u8 *fw_blob;
	size_t fw_blob_bytes;
	/* Built after the reset, when the MTX RAM bank size is read; kept here so that an upload
	 * allocates nothing on a unit it has already reset. */
	struct msvdx_fw_plan fw_plan;
	bool mapped, power_on, fw_ready;
	/* The S3 re-read recoveries since the bind. */
	struct msvdx_s3_history s3;
	/* The register an MSVDX_S3_UNREAD left to the next reset (0: none), and those resets'
	 * outcomes since the bind (hw_s3_after_drain). */
	u32 s3_unread_reg, s3_unread_want;
	u32 s3_drain_recovered, s3_unreadable_resets;
	/* Since the bind: read drains and soft resets that ended with reads still counted in
	 * MMU_MEM_REQ. */
	u32 drain_left, reset_memreq_left;
};

int poulsback_msvdx_hw_map(struct drm_device *dev, struct poulsback_msvdx_hw *hw);
void poulsback_msvdx_hw_unmap(struct drm_device *dev, struct poulsback_msvdx_hw *hw, bool wedged);
int poulsback_msvdx_hw_invaldc(struct poulsback_msvdx_hw *hw);
/* The caller's admission of a write to a unit that may be in HOLD: enter returns true with the
 * caller's lock held, false (unlocked) to refuse; exit drops the lock. */
struct msvdx_live_gate {
	bool (*enter)(void *ctx, unsigned long *flags);
	void (*exit)(void *ctx, unsigned long flags);
	void *ctx;
};
int poulsback_msvdx_hw_prepare_job(struct poulsback_msvdx_hw *hw, struct poulsback_vm *vm,
				   const struct msvdx_validate_bo *bos, u32 bo_count,
				   const u8 *cmd_buf, u32 cmd_len, struct page *state_page,
				   bool wipe_rendec, const struct msvdx_live_gate *gate);
u32 poulsback_msvdx_hw_prepared_pd(const struct poulsback_msvdx_hw *hw);
int poulsback_msvdx_hw_bind_prepared(struct poulsback_msvdx_hw *hw);
int poulsback_msvdx_hw_load_fw(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
			       bool vdc_owned, bool *hw_touched);
int poulsback_msvdx_hw_reload_fw(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				 bool vdc_owned);
int poulsback_msvdx_hw_reload_admitted(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				       bool vdc_owned, const struct msvdx_live_gate *live,
				       int (*admit)(void *ctx));
int poulsback_msvdx_fw_upload(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
			      const struct msvdx_fw_profile *prof);
int poulsback_msvdx_hw_send_msg(struct poulsback_msvdx_hw *hw, const u8 *msg, size_t bytes);
int poulsback_msvdx_hw_pop_reply(struct drm_device *dev, struct poulsback_msvdx_hw *hw,
				 struct msvdx_reply *reply);
void poulsback_msvdx_hw_set_idle_clocks(struct poulsback_msvdx_hw *hw);
bool poulsback_msvdx_hw_peek(const struct poulsback_msvdx_hw *hw, struct poulsback_vm *vm, u32 va,
			     u32 *pde, u32 *pte);
u32 poulsback_msvdx_hw_read_pc(const struct poulsback_msvdx_hw *hw);
/* RESET_FOLLOWS: a soft reset of the unit comes next, so an MSVDX_S3_UNREAD
 * stands and that reset decides it; otherwise it is an MSVDX_S3_HOLD. */
enum msvdx_s3_verdict poulsback_msvdx_hw_check_state(struct poulsback_msvdx_hw *hw,
						     struct msvdx_s3_diff *diff, u32 irq_ref,
						     bool reset_follows);
int poulsback_msvdx_hw_suspend(struct drm_device *dev, struct poulsback_msvdx_hw *hw);

/* HW_PANIC +4 wait site of our firmware's DMA channel wait (kernel/video/fw/macros.s
 * WAIT_SITE_DMA). */
#define MSVDX_PANIC_SITE_DMA 11U

enum msvdx_panic_action { MSVDX_PANIC_RESET, MSVDX_PANIC_HOLD };
enum msvdx_panic_action poulsback_msvdx_hw_panic_action(u32 panic_word, bool job_active,
							bool last_failed, bool after_fault);

#endif
