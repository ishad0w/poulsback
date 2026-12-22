// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_mk.h"
#include "poulsback_errsite.h"
#include "poulsback_job.h"
#include "poulsback_sgx_regs.h"
#include "sgx535_engine_irq.h"
#include "sgx535_spm.h"

#include <asm/cacheflush.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/string.h>

_Static_assert(offsetof(struct poulsback_mk_ctrl_page, init_done) == POULSBACK_MK_INIT_DONE_OFF,
	       "mk init_done offset");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, ring) == POULSBACK_MK_RING_CTRL_OFF,
	       "mk ring offset");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, kicker) == POULSBACK_MK_KICKER_OFF,
	       "mk kicker offset");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, ta_notify_seq) == POULSBACK_MK_TA_NOTIFY_OFF,
	       "mk ta_notify_seq offset");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, slots) == POULSBACK_MK_RING_SLOTS_OFF,
	       "mk slots offset");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, chain_gen) == POULSBACK_MK_CHAIN_GEN_OFF &&
		       POULSBACK_MK_CHAIN_GEN_OFF % 64U == 0U,
	       "mk chain_gen on its own 64-byte cache line (word 48 from the ring control)");
_Static_assert(offsetof(struct poulsback_mk_scratch_page, chain_q_head) == 48U * 4U &&
		       offsetof(struct poulsback_mk_scratch_page, chain_result) == 66U * 4U &&
		       offsetof(struct poulsback_mk_scratch_page, chain_run_flags) == 77U * 4U,
	       "mk chain scratch words as resident-main.use");
/* The image's PDS addresses (tools/check-mk.py) are in the page the layout maps there. */
_Static_assert(POULSBACK_MK_PDS_SECONDARY_VA == POULSBACK_MK_PDS_VA,
	       "MK image PDS base differs from the layout's PDS page");
_Static_assert(POULSBACK_MK_RESIDENT_USE_BYTES > 4096U && POULSBACK_MK_RESIDENT_USE_BYTES <= 8192U,
	       "mk resident USE code fills page 3 and runs into USE code page 2");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, kicker) + sizeof(poulsback_mk_u32) -
			       offsetof(struct poulsback_mk_ctrl_page, ring) <=
		       64U,
	       "mk ring and kicker must share one 64-byte cache line");
_Static_assert(offsetof(struct poulsback_mk_ctrl_page, ta_notify_seq) -
			       offsetof(struct poulsback_mk_ctrl_page, ring) >=
		       64U,
	       "mk ta_notify_seq must live on its own 64-byte cache line");

void poulsback_mk_init(struct poulsback_mk *state, void __iomem *regs, bool enabled)
{
	state->regs = regs;
	state->enabled = enabled;
	mutex_init(&state->lock);
	init_waitqueue_head(&state->wait);
}

u32 poulsback_mk_free_pages(struct poulsback_mk *state)
{
	u32 i, freed = 0;

	state->directory = NULL;
	for (i = 0; i < POULSBACK_MK_PAGES; i++)
		if (state->pages[i]) {
			__free_page(state->pages[i]);
			state->pages[i] = NULL;
			freed++;
		}
	return freed;
}

int poulsback_mk_alloc_pages(struct poulsback_mk *state)
{
	poulsback_mk_u64 phys[POULSBACK_MK_PAGES];
	u32 i;

	for (i = 0; i < POULSBACK_MK_PAGES; i++) {
		state->pages[i] = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
		if (!state->pages[i]) {
			poulsback_mk_free_pages(state);
			return -ENOMEM;
		}
		phys[i] = page_to_phys(state->pages[i]);
	}
	if (poulsback_mk_layout_init(page_address(state->pages[0]), page_address(state->pages[1]),
				     page_address(state->pages[2]), phys)) {
		poulsback_mk_free_pages(state);
		return POULSBACK_ERRSITE(-EINVAL);
	}
	for (i = 0; i < POULSBACK_MK_PAGES; i++)
		clflush_cache_range(page_address(state->pages[i]), PAGE_SIZE);
	return 0;
}

void poulsback_mk_link(struct poulsback_mk *state, struct page *directory)
{
	poulsback_mk_u64 phys[POULSBACK_MK_PAGES] = {0};

	if (!state->pages[0])
		return;
	phys[1] = page_to_phys(state->pages[1]);
	phys[2] = page_to_phys(state->pages[2]);
	state->directory = directory;
	poulsback_mk_link_directory(page_address(directory), phys);
}

int poulsback_mk_rearm(struct poulsback_mk *state)
{
	struct poulsback_mk_ctrl_page *ctrl;
	void __iomem *regs = state->regs;
	void *use_mem, *pds_mem;
	unsigned long irq, left;
	u64 spin_end;
	u32 i;
	int ret = 0;

	mutex_lock(&state->lock);
	state->kicker = 0U;
	for (i = 0U; i < 3U; i++)
		clflush_cache_range(page_address(state->pages[i]), PAGE_SIZE);
	if (state->directory)
		clflush_cache_range(page_address(state->directory), PAGE_SIZE);
	state->twod_submitted = 0U;
	state->act_submitted = 0U;
	state->act_canceled = 0U;
	state->ta3d_expect = 0U;
	state->r3d_seen_seq = 0U;
	state->twod_seen_seq = 0U;
	state->chain_seq = 0U;
	state->chain_retired = 0U;
	state->chain_gen = 0U;
	state->ta3d_active = false;
	state->ta3d_kicked = false;
	state->twod_active = false;
	state->twod_chain_ready = false;
	state->twod_host_fallback = false;
	for (i = 3U; i < POULSBACK_MK_PAGES; i++)
		clear_page(page_address(state->pages[i]));
	use_mem = page_address(state->pages[3]);
	pds_mem = page_address(state->pages[4]);
	ctrl = page_address(state->pages[5]);
	memcpy(use_mem, poulsback_mk_resident_use, PAGE_SIZE);
	memcpy(page_address(state->pages[POULSBACK_MK_USE2_PAGE]),
	       poulsback_mk_resident_use + PAGE_SIZE, POULSBACK_MK_RESIDENT_USE_BYTES - PAGE_SIZE);
	memcpy(pds_mem, poulsback_mk_resident_pds, POULSBACK_MK_RESIDENT_PDS_BYTES);
	poulsback_mk_ctrl_init(ctrl);
	state->kicker++;
	ctrl->kicker = state->kicker;
	for (i = 3U; i < POULSBACK_MK_PAGES; i++)
		clflush_cache_range(page_address(state->pages[i]), PAGE_SIZE);
	wmb();

	/* A loss may come between the engine's HOST_ENABLE and here: then no write reaches the SGX. A
	 * later one is found by the check after the wait. */
	irq = sgx535_engine_irq_lock();
	if (state->lost) {
		sgx535_engine_irq_unlock(irq);
		ret = -EIO;
		goto unlock;
	}
	writel(1U, regs + REG_USE_CACHE);
	(void)readl(regs + REG_USE_CACHE);
	writel(POULSBACK_MK_USE_CODE_BASE15_VAL, regs + POULSBACK_MK_REG_USE_CODE_BASE15);
	writel(POULSBACK_MK_KICKER_VA, regs + POULSBACK_MK_REG_EVENT_KICKER);
	writel(POULSBACK_MK_PDS_PRIMARY1_VA, regs + POULSBACK_MK_REG_EVENT_OTHER_PDS_EXEC);
	writel(POULSBACK_MK_PDS_DATA_CHUNKS, regs + POULSBACK_MK_REG_EVENT_OTHER_PDS_DATA);
	writel(POULSBACK_MK_EVENT_PDS_INFO_VAL, regs + POULSBACK_MK_REG_EVENT_OTHER_PDS_INFO);
	writel(0U, regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
	(void)readl(regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
	writel(1U, regs + POULSBACK_MK_REG_EVENT_KICK);
	sgx535_engine_irq_unlock(irq);

	spin_end = ktime_get_ns() + NSEC_PER_MSEC;
	while (READ_ONCE(ctrl->init_done) != 1U && ktime_get_ns() < spin_end)
		cpu_relax();
	/* One-jiffy sleeps: at system resume the route is still masked and no SW_EVENT wakes this wait. */
	for (left = msecs_to_jiffies(200U); left && READ_ONCE(ctrl->init_done) != 1U; left--)
		(void)wait_event_timeout(state->wait, READ_ONCE(ctrl->init_done) == 1U, 1);
	if (READ_ONCE(ctrl->init_done) != 1U) {
		ret = POULSBACK_ERRSITE(-ETIMEDOUT);
		goto unlock;
	}
	rmb();
	irq = sgx535_engine_irq_lock();
	if (state->lost) {
		ret = -EIO;
	} else {
		writel(POULSBACK_MK_PDS_ENABLE_BASE, regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
		(void)readl(regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
		state->ready = true;
	}
	sgx535_engine_irq_unlock(irq);
unlock:
	mutex_unlock(&state->lock);
	return ret;
}

static u32 mk_pds_base_mask(const struct poulsback_mk *state)
{
	return state->twod_host_fallback ? POULSBACK_MK_PDS_ENABLE_3D
					 : POULSBACK_MK_PDS_ENABLE_BASE;
}

void poulsback_mk_disarm_locked(struct poulsback_mk *state)
{
	state->ready = false;
	state->ta3d_active = false;
	state->twod_active = false;
	state->twod_chain_ready = false;
	state->twod_host_fallback = false;
	WRITE_ONCE(state->ta3d_kicked, false);
}

void poulsback_mk_cancel_ta3d_locked(struct poulsback_mk *state, bool spm_active)
{
	state->ta3d_active = false;
	if (READ_ONCE(state->ta3d_kicked)) {
		WRITE_ONCE(state->ta3d_kicked, false);
		WRITE_ONCE(state->act_canceled, state->act_canceled + 1U);
	}
	writel(spm_active ? 0U : mk_pds_base_mask(state),
	       state->regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
}

void poulsback_mk_set_spm_locked(struct poulsback_mk *state, bool spm_active)
{
	if (!state->ready)
		return;
	writel(spm_active ? 0U : mk_pds_base_mask(state),
	       state->regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
}

void poulsback_mk_set_twod_fallback_locked(struct poulsback_mk *state, bool fallback)
{
	state->twod_host_fallback = fallback;
	if (!state->ready)
		return;
	writel(mk_pds_base_mask(state), state->regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
}

void poulsback_mk_irq_sw_event(struct poulsback_mk *state)
{
	state->sw_irqs++;
	wake_up_all(&state->wait);
}

u32 poulsback_mk_abort_word(const struct poulsback_mk *state)
{
	const struct poulsback_mk_scratch_page *scratch;

	if (!state->pages[6])
		return 0U;
	rmb();
	scratch = page_address(state->pages[6]);
	return READ_ONCE(scratch->act_abort);
}

bool poulsback_mk_aborted(const struct poulsback_mk *state)
{
	return state->ready && poulsback_mk_abort_word(state) != 0U;
}

u32 poulsback_mk_ta3d_jobs(const struct poulsback_mk *state)
{
	const struct poulsback_mk_scratch_page *scratch;

	if (!state->pages[6])
		return 0U;
	scratch = page_address(state->pages[6]);
	return READ_ONCE(scratch->ta3d_jobs);
}

bool poulsback_mk_ta_handed_off(const struct poulsback_mk *state)
{
	if (!state->ta3d_active || !state->pages[6])
		return false;
	return (s32)(poulsback_mk_ta3d_jobs(state) - state->ta3d_expect) >= 0;
}

u32 poulsback_mk_ring_pending(const struct poulsback_mk *state)
{
	const struct poulsback_mk_ctrl_page *ctrl =
		state->pages[5] ? page_address(state->pages[5]) : NULL;

	return ctrl ? READ_ONCE(ctrl->ring.write_idx) - READ_ONCE(ctrl->ring.read_idx) : 0U;
}

bool poulsback_mk_request_ta_notify(struct poulsback_mk *state, u32 expect)
{
	struct poulsback_mk_ctrl_page *ctrl;

	if (!state->ready || !state->pages[5] || !state->pages[6])
		return false;
	if ((s32)(poulsback_mk_ta3d_jobs(state) - expect) >= 0)
		return true;
	ctrl = page_address(state->pages[5]);
	WRITE_ONCE(ctrl->ta_notify_seq, expect);
	clflush_cache_range(&ctrl->ta_notify_seq, sizeof(ctrl->ta_notify_seq));
	mb();
	return (s32)(poulsback_mk_ta3d_jobs(state) - expect) >= 0;
}

void poulsback_mk_note_r3d_step(struct poulsback_mk *state)
{
	const struct poulsback_mk_scratch_page *scratch;
	u32 behind;

	if (!state->pages[6])
		return;
	scratch = page_address(state->pages[6]);
	behind = READ_ONCE(scratch->r3d_done_seq) - state->r3d_seen_seq;
	if ((s32)behind <= 0)
		return;
	state->chain_fence_late++;
	if (behind > state->chain_fence_late_max)
		state->chain_fence_late_max = behind;
}

void poulsback_mk_quiet_ta_notify(struct poulsback_mk *state, u32 expect)
{
	struct poulsback_mk_ctrl_page *ctrl;

	if (!state->pages[5])
		return;
	ctrl = page_address(state->pages[5]);
	WRITE_ONCE(ctrl->ta_notify_seq, expect - 1U);
	clflush_cache_range(&ctrl->ta_notify_seq, sizeof(ctrl->ta_notify_seq));
}

static bool mk_poll_seq(const struct poulsback_mk *state, size_t field_off, u32 *seen)
{
	const u8 *scratch;
	u32 seq;

	if (!state->ready || !state->pages[6])
		return false;
	scratch = page_address(state->pages[6]);
	seq = READ_ONCE(*(const poulsback_mk_u32 *)(scratch + field_off));
	if (seq == *seen)
		return false;
	(*seen)++;
	return true;
}

bool poulsback_mk_poll_r3d_done(struct poulsback_mk *state)
{
	return mk_poll_seq(state, offsetof(struct poulsback_mk_scratch_page, r3d_done_seq),
			   &state->r3d_seen_seq);
}

void poulsback_mk_r3d_no_free(struct poulsback_mk *state)
{
	struct poulsback_mk_scratch_page *scratch;

	if (!state->ready || !state->pages[6])
		return;
	scratch = page_address(state->pages[6]);
	WRITE_ONCE(scratch->r3d_events, POULSBACK_MK_R3D_FREE);
	clflush_cache_range(&scratch->r3d_events, sizeof(scratch->r3d_events));
	mb();
}

bool poulsback_mk_poll_twod_done(struct poulsback_mk *state)
{
	return mk_poll_seq(state, offsetof(struct poulsback_mk_scratch_page, twod_done_seq),
			   &state->twod_seen_seq);
}

static int mk_ring_kick_locked(struct poulsback_mk *state, struct poulsback_mk_ctrl_page *ctrl,
			       u32 opcode, u32 flags, u32 arg0, u32 arg1, bool set_ta3d_kicked,
			       u32 *out_target)
{
	u32 w = ctrl->ring.write_idx, target = w + 1U;
	struct poulsback_mk_slot *slot = &ctrl->slots[w & POULSBACK_MK_RING_MASK];
	unsigned long irq;

	slot->opcode = opcode;
	slot->flags = flags;
	slot->arg0 = arg0;
	slot->arg1 = arg1;
	clflush_cache_range(slot, sizeof(*slot));
	irq = sgx535_engine_irq_lock();
	if (!state->ready) {
		sgx535_engine_irq_unlock(irq);
		return -EIO;
	}
	ctrl->ring.write_idx = target;
	state->kicker++;
	ctrl->kicker = state->kicker;
	if (set_ta3d_kicked)
		WRITE_ONCE(state->ta3d_kicked, true);
	/* ring and kicker share one 64-byte cache line. */
	clflush_cache_range(&ctrl->ring, 64U);
	wmb();
	writel(1U, state->regs + POULSBACK_MK_REG_EVENT_KICK);
	sgx535_engine_irq_unlock(irq);
	if (out_target)
		*out_target = target;
	return 0;
}

static int mk_ring_begin_locked(struct poulsback_mk *state, bool engine_ready, u32 aux_page,
				struct poulsback_mk_ctrl_page **out_ctrl)
{
	struct poulsback_mk_ctrl_page *ctrl;

	if (!engine_ready)
		return -EIO;
	if (!state->ready || !state->pages[5] || !state->pages[aux_page])
		return -ENODEV;
	ctrl = page_address(state->pages[5]);
	if (poulsback_mk_ring_full(ctrl->ring.write_idx, READ_ONCE(ctrl->ring.read_idx)))
		return -EBUSY;
	*out_ctrl = ctrl;
	return 0;
}

int poulsback_mk_enqueue_twod(struct poulsback_mk *state, bool engine_ready, const u32 *words,
			      u32 count, u32 ops)
{
	struct poulsback_mk_ctrl_page *ctrl;
	const struct poulsback_mk_scratch_page *scratch;
	u32 slot, *buf;
	int ret;

	if (!count || count > POULSBACK_MK_TWOD_MAX_WORDS || !ops ||
	    ops > POULSBACK_MK_TWOD_MAX_WORDS)
		return -EINVAL;
	mutex_lock(&state->lock);
	slot = state->twod_submitted & POULSBACK_MK_BUF_MASK;
	ret = mk_ring_begin_locked(state, engine_ready, POULSBACK_MK_TWOD_PAGE_BASE + slot, &ctrl);
	if (!ret && state->pages[6]) {
		scratch = page_address(state->pages[6]);
		if (poulsback_mk_buf_full(state->twod_submitted, READ_ONCE(scratch->twod_done_seq)))
			ret = -EBUSY;
	}
	if (!ret) {
		buf = page_address(state->pages[POULSBACK_MK_TWOD_PAGE_BASE + slot]);
		memcpy(buf, words, count * sizeof(u32));
		clflush_cache_range(buf, count * sizeof(u32));
		ret = mk_ring_kick_locked(state, ctrl, POULSBACK_MK_CMD_TWOD_STREAM,
					  POULSBACK_MK_FLAG_SLOT(slot), ops, count, false, NULL);
		if (!ret) {
			state->twod_submitted++;
			state->cmds++;
		}
	}
	mutex_unlock(&state->lock);
	return ret;
}

static int mk_act_begin_locked(struct poulsback_mk *state, bool engine_ready,
			       struct poulsback_mk_ctrl_page **out_ctrl, u32 *out_slot,
			       struct poulsback_mk_quad **out_quads)
{
	const struct poulsback_mk_scratch_page *scratch;
	u32 slot = state->act_submitted & POULSBACK_MK_BUF_MASK, act_done;
	int ret;

	ret = mk_ring_begin_locked(state, engine_ready, POULSBACK_MK_ACT_PAGE_BASE + slot,
				   out_ctrl);
	if (ret)
		return ret;
	if (state->pages[6]) {
		scratch = page_address(state->pages[6]);
		act_done = READ_ONCE(scratch->ta3d_jobs) + READ_ONCE(state->act_canceled);
		if (poulsback_mk_buf_full(state->act_submitted, act_done))
			return -EBUSY;
	}
	*out_slot = slot;
	*out_quads = page_address(state->pages[POULSBACK_MK_ACT_PAGE_BASE + slot]);
	return 0;
}

static int mk_act_commit_locked(struct poulsback_mk *state, struct poulsback_mk_ctrl_page *ctrl,
				struct poulsback_mk_quad *quads, u32 total_q, u32 opcode, u32 slot,
				u32 arg0, u32 arg1)
{
	int ret;

	clflush_cache_range(quads, total_q * sizeof(*quads));
	ret = mk_ring_kick_locked(state, ctrl, opcode, POULSBACK_MK_FLAG_SLOT(slot), arg0, arg1,
				  true, NULL);
	if (!ret) {
		state->act_submitted++;
		state->cmds++;
	}
	return ret;
}

int poulsback_mk_enqueue_ta3d(struct poulsback_mk *state, bool engine_ready,
			      const struct poulsback_job *job, u32 raster_dpm_id,
			      u32 host_enable_restore)
{
	struct poulsback_mk_ctrl_page *ctrl;
	struct poulsback_mk_quad *quads;
	u32 slot = 0, ta_q = 0, r3d_q = 0, dpm_idx = 0, host_idx = 0, total_q;
	int ret;

	if (!job->ta_count || !job->raster_count)
		return -EINVAL;
	mutex_lock(&state->lock);
	ret = mk_act_begin_locked(state, engine_ready, &ctrl, &slot, &quads);
	if (ret)
		goto unlock;
	if (job->mk_quads && job->mk_ta_quads && job->mk_r3d_quads) {
		ta_q = job->mk_ta_quads;
		r3d_q = job->mk_r3d_quads;
		dpm_idx = job->mk_dpm_word_idx;
		host_idx = job->mk_host_en_word_idx;
		total_q = ta_q + r3d_q;
		memcpy(quads, job->mk_quads, total_q * sizeof(*quads));
	} else {
		if (poulsback_mk_prebake_ta3d(quads, POULSBACK_MK_ACT_MAX, job->ta, job->ta_count,
					      job->raster, job->raster_count, job->query_mask,
					      &ta_q, &r3d_q, &dpm_idx, &host_idx)) {
			ret = -EINVAL;
			goto unlock;
		}
		total_q = ta_q + r3d_q;
	}
	((u32 *)quads)[dpm_idx] = raster_dpm_id;
	((u32 *)quads)[host_idx] = host_enable_restore;
	ret = mk_act_commit_locked(state, ctrl, quads, total_q, POULSBACK_MK_CMD_EXEC_TA3D, slot,
				   ta_q, r3d_q);
unlock:
	mutex_unlock(&state->lock);
	return ret;
}

int poulsback_mk_enqueue_pipe_ta3d(struct poulsback_mk *state, bool engine_ready,
				   const struct poulsback_job *job, u32 raster_dpm_id,
				   u32 host_enable_restore, u32 expect_r3d_seq)
{
	struct poulsback_mk_ctrl_page *ctrl;
	struct poulsback_mk_quad *quads;
	const struct sgx535_engine121_action *kick;
	u32 slot = 0, ta_q, r3d_q, dpm_off, host_off;
	int ret;

	if (!expect_r3d_seq || !job->ta_count || !job->mk_quads || !job->mk_ta_quads ||
	    !job->mk_r3d_quads)
		return -EINVAL;
	kick = &job->ta[job->ta_count - 1U];
	if (kick->kind != SGX535_ENGINE121_WRITE || (kick->offset & 3U))
		return -EINVAL;
	ta_q = job->mk_ta_quads;
	r3d_q = job->mk_r3d_quads;
	if (1U + r3d_q > POULSBACK_MK_ACT_MAX || job->mk_dpm_word_idx < ta_q * 4U ||
	    job->mk_host_en_word_idx < ta_q * 4U)
		return -EINVAL;
	dpm_off = job->mk_dpm_word_idx - ta_q * 4U;
	host_off = job->mk_host_en_word_idx - ta_q * 4U;
	mutex_lock(&state->lock);
	ret = mk_act_begin_locked(state, engine_ready, &ctrl, &slot, &quads);
	if (ret)
		goto unlock;
	quads[0] = (struct poulsback_mk_quad){
		(POULSBACK_MK_REG_EVENT_PDS_ENABLE >> 2) & 0x3fffU,
		POULSBACK_MK_PDS_ENABLE_TA3D,
		(kick->offset >> 2) & 0x3fffU,
		kick->value,
	};
	memcpy(&quads[1], &job->mk_quads[ta_q], r3d_q * sizeof(*quads));
	((u32 *)&quads[1])[dpm_off] = raster_dpm_id;
	((u32 *)&quads[1])[host_off] = host_enable_restore;
	ret = mk_act_commit_locked(state, ctrl, quads, 1U + r3d_q, POULSBACK_MK_CMD_ARM_NEXT_3D,
				   slot, r3d_q, expect_r3d_seq);
unlock:
	mutex_unlock(&state->lock);
	return ret;
}

u32 poulsback_mk_chain_reserve_locked(struct poulsback_mk *state)
{
	u32 id = ++state->chain_seq;

	state->chain_entry_gen[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)] = (u8)state->chain_gen;
	state->chain_void[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)] = false;
	return id;
}

void poulsback_mk_chain_void_locked(struct poulsback_mk *state, u32 id)
{
	state->chain_void[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)] = true;
}

int poulsback_mk_chain_result(const struct poulsback_mk *state, u32 id)
{
	const struct poulsback_mk_scratch_page *scratch;
	u32 r;

	if (!state->pages[6])
		return 0;
	scratch = page_address(state->pages[6]);
	r = READ_ONCE(scratch->chain_result[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)]);
	if (r >> 16 != (id & 0xffffU))
		return 0;
	/* The entry's state and payload were written before its result. */
	rmb();
	return r & POULSBACK_MK_CHAIN_STARTED ? 1 : r & POULSBACK_MK_CHAIN_DROPPED ? -1 : 0;
}

void poulsback_mk_chain_retire_locked(struct poulsback_mk *state)
{
	while (state->chain_retired != state->chain_seq) {
		u32 id = state->chain_retired + 1U;
		int r = 0;

		if (!state->chain_void[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)]) {
			r = poulsback_mk_chain_result(state, id);
			if (!r)
				return;
		}
		/* A dropped command never runs: its action slot is free again. */
		if (r < 0)
			WRITE_ONCE(state->act_canceled, state->act_canceled + 1U);
		state->chain_retired = id;
	}
}

bool poulsback_mk_chain_full(const struct poulsback_mk *state)
{
	return state->chain_seq - state->chain_retired >= POULSBACK_MK_CHAIN_SLOTS;
}

void poulsback_mk_chain_cancel_locked(struct poulsback_mk *state)
{
	struct poulsback_mk_ctrl_page *ctrl;

	if (!state->pages[5])
		return;
	ctrl = page_address(state->pages[5]);
	state->chain_gen = (state->chain_gen + 1U) & 0xffU;
	state->chain_cancels++;
	WRITE_ONCE(ctrl->chain_gen, state->chain_gen);
	clflush_cache_range(&ctrl->chain_gen, sizeof(ctrl->chain_gen));
	mb();
}

int poulsback_mk_enqueue_chain_ta3d(struct poulsback_mk *state, bool engine_ready,
				    const struct poulsback_job *job,
				    const struct poulsback_mk_quad *head, u32 raster_dpm_id,
				    u32 host_enable_restore, u32 wait_r3d_seq, u32 id)
{
	const u32 h = POULSBACK_MK_CHAIN_HEAD_QUADS;
	struct poulsback_mk_ctrl_page *ctrl;
	struct poulsback_mk_quad *quads;
	u32 slot = 0, ta_q = job->mk_ta_quads, r3d_q = job->mk_r3d_quads, flags;
	int ret;

	if (!job->mk_quads || !ta_q || !r3d_q || h + ta_q + r3d_q > POULSBACK_MK_ACT_MAX)
		return -EINVAL;
	mutex_lock(&state->lock);
	ret = mk_act_begin_locked(state, engine_ready, &ctrl, &slot, &quads);
	if (ret)
		goto unlock;
	flags = POULSBACK_MK_CHAIN_FLAGS(
			id, state->chain_entry_gen[id & (POULSBACK_MK_CHAIN_SLOTS - 1U)]) |
		POULSBACK_MK_FLAG_SLOT(slot);
	memcpy(quads, head, h * sizeof(*quads));
	memcpy(&quads[h], job->mk_quads, (ta_q + r3d_q) * sizeof(*quads));
	((u32 *)&quads[h])[job->mk_dpm_word_idx] = raster_dpm_id;
	((u32 *)&quads[h])[job->mk_host_en_word_idx] = host_enable_restore;
	clflush_cache_range(quads, (h + ta_q + r3d_q) * sizeof(*quads));
	ret = mk_ring_kick_locked(state, ctrl, POULSBACK_MK_CMD_CHAIN_TA3D, flags,
				  (h + ta_q) | r3d_q << 16, wait_r3d_seq, false, NULL);
	if (!ret) {
		state->act_submitted++;
		state->cmds++;
	}
unlock:
	mutex_unlock(&state->lock);
	return ret;
}

int poulsback_mk_exec_spm_segment(struct poulsback_mk *state, bool engine_ready,
				  const struct sgx535_engine121_action *src, u32 count)
{
	struct poulsback_mk_ctrl_page *ctrl;
	struct poulsback_mk_quad *quads;
	struct poulsback_mk_packer p;
	u32 slot = 0, target = 0;
	int ret;

	mutex_lock(&state->lock);
	ret = mk_act_begin_locked(state, engine_ready, &ctrl, &slot, &quads);
	if (!ret) {
		poulsback_mk_packer_init(&p, quads, POULSBACK_MK_ACT_MAX);
		if (poulsback_mk_packer_append(&p, src, count) || poulsback_mk_packer_flush(&p))
			ret = -EINVAL;
	}
	if (!ret) {
		const struct poulsback_mk_scratch_page *scratch =
			state->pages[6] ? page_address(state->pages[6]) : NULL;

		clflush_cache_range(quads, p.count * sizeof(*quads));
		ret = mk_ring_kick_locked(state, ctrl, POULSBACK_MK_CMD_EXEC_ACTIONS,
					  POULSBACK_MK_FLAG_IRQ | POULSBACK_MK_FLAG_SLOT(slot),
					  state->cmds + 1U, p.count, false, &target);
		if (!ret) {
			state->act_submitted++;
			state->cmds++;
			if (!wait_event_timeout(state->wait,
						READ_ONCE(ctrl->ring.read_idx) == target,
						msecs_to_jiffies(POULSBACK_MK_TIMEOUT_MS))) {
				ret = POULSBACK_ERRSITE(-ETIMEDOUT);
			} else {
				rmb();
				if (scratch && READ_ONCE(scratch->act_abort))
					ret = POULSBACK_ERRSITE(-ETIMEDOUT);
				else
					state->spm_runs++;
			}
		}
	}
	mutex_unlock(&state->lock);
	return ret;
}

void poulsback_mk_show(struct seq_file *m, struct poulsback_mk *state)
{
	const struct poulsback_mk_ctrl_page *ctrl;
	struct poulsback_mk_scratch_page s = {0};

	mutex_lock(&state->lock);
	ctrl = state->pages[5] ? page_address(state->pages[5]) : NULL;
	if (state->pages[6])
		memcpy(&s, page_address(state->pages[6]), sizeof(s));
	seq_printf(
		m,
		"mk enabled %u ready %u kicker %u write %u read %u completed %u kicks %u sw_irqs %u "
		"twod_jobs %u twod_done %u twod_irqs %u twod_busy %u ta3d_jobs %u ta_irqs %u "
		"r3d_done %u r3d_irqs %u ir %08x %08x spm_runs %u act_abort %08x unknown %u "
		"chain_started %u chain_late %u chain_decl_busy %u chain_decl_state %u "
		"chain_decl_cancel %u chain_dropped %u chain_irq_skipped %u chain_run %08x "
		"chain_armed %u chain_cancels %u chain_no_oom %u chain_no_split %u chain_no_query %u "
		"chain_no_2d %u chain_no_dep %u chain_no_big %u chain_no_root %u chain_no_vm %u "
		"chain_no_full %u chain_no_size %u chain_no_send %u chain_no_gpu %u chain_no_busy %u "
		"chain_fence_late %u chain_fence_late_max %u\n",
		(u32)state->enabled, (u32)state->ready, state->kicker,
		ctrl ? READ_ONCE(ctrl->ring.write_idx) : 0U,
		ctrl ? READ_ONCE(ctrl->ring.read_idx) : 0U, s.completed_cmds, s.kicks_served,
		state->sw_irqs, s.twod_jobs, s.twod_done_seq, s.twod_irqs, s.twod_busy_waits,
		s.ta3d_jobs, s.ta_irqs, s.r3d_done_seq, s.r3d_irqs, s.last_ir0, s.last_ir1,
		state->spm_runs, s.act_abort, s.unknown_cmds, s.chain_started, s.chain_late,
		s.chain_decl_busy, s.chain_decl_state, s.chain_decl_cancel, s.chain_dropped,
		s.chain_irq_skipped, s.chain_run_flags, state->chain_armed, state->chain_cancels,
		state->chain_no[POULSBACK_MK_CHAIN_NO_OOM],
		state->chain_no[POULSBACK_MK_CHAIN_NO_SPLIT],
		state->chain_no[POULSBACK_MK_CHAIN_NO_QUERY],
		state->chain_no[POULSBACK_MK_CHAIN_NO_2D],
		state->chain_no[POULSBACK_MK_CHAIN_NO_DEP],
		state->chain_no[POULSBACK_MK_CHAIN_NO_BIG],
		state->chain_no[POULSBACK_MK_CHAIN_NO_ROOT],
		state->chain_no[POULSBACK_MK_CHAIN_NO_VM],
		state->chain_no[POULSBACK_MK_CHAIN_NO_FULL],
		state->chain_no[POULSBACK_MK_CHAIN_NO_SIZE],
		state->chain_no[POULSBACK_MK_CHAIN_NO_SEND],
		state->chain_no[POULSBACK_MK_CHAIN_NO_GPU],
		state->chain_no[POULSBACK_MK_CHAIN_NO_BUSY], state->chain_fence_late,
		state->chain_fence_late_max);
	mutex_unlock(&state->lock);
}
