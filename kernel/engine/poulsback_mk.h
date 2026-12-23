/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_MK_H
#define POULSBACK_MK_H

#include "poulsback_mk_layout.h"
#include "poulsback_mk_ring.h"
#include "sgx535_engine121.h"

#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/types.h>
#include <linux/wait.h>

struct page;
struct poulsback_job;

#define POULSBACK_MK_TIMEOUT_MS 200U

/* Why the host did not arm a waiting job in the chain (counted per attempt). */
enum poulsback_mk_chain_refusal {
	POULSBACK_MK_CHAIN_NO_OOM, /* an out-of-memory resume or deferral, or the job before ran out */
	POULSBACK_MK_CHAIN_NO_SPLIT, /* a partial render (either job) or a split scene */
	POULSBACK_MK_CHAIN_NO_QUERY, /* the job before has an occlusion query */
	POULSBACK_MK_CHAIN_NO_2D,    /* a 2D job in the engine */
	POULSBACK_MK_CHAIN_NO_DEP,   /* waited for another context's fence, or its TA samples */
	POULSBACK_MK_CHAIN_NO_BIG,   /* not packed at SUBMIT */
	POULSBACK_MK_CHAIN_NO_ROOT,  /* its scene root needs the CPU clear */
	POULSBACK_MK_CHAIN_NO_VM,    /* another address space than the job before */
	POULSBACK_MK_CHAIN_NO_FULL,  /* undecided entries, the ring or the action slots full */
	POULSBACK_MK_CHAIN_NO_SIZE,  /* head and quads over one action slot (-EINVAL) */
	POULSBACK_MK_CHAIN_NO_SEND,  /* the ring refused (engine or MK not ready, lost) */
	POULSBACK_MK_CHAIN_NO_GPU, /* no single 3D job on the GPU: a pipe pair or a start pending */
	POULSBACK_MK_CHAIN_NO_BUSY, /* the MK not ready, or a command being sent */
	POULSBACK_MK_CHAIN_NO_REASONS
};

struct poulsback_mk {
	void __iomem *regs;
	struct page *directory;
	struct page *pages[POULSBACK_MK_PAGES];
	u32 kicker, sw_irqs, cmds, ta3d_dpm_id, spm_runs;
	u32 twod_submitted, act_submitted, act_canceled;
	u32 ta3d_expect, r3d_seen_seq, twod_seen_seq;
	/* The job chain, under the engine IRQ lock. chain_seq: the last id issued; chain_retired: the last
	 * one known decided (in order); chain_gen: the cancel generation; chain_void: the entry's command
	 * was never sent. */
	u32 chain_seq, chain_retired, chain_gen;
	u8 chain_entry_gen[POULSBACK_MK_CHAIN_SLOTS];
	bool chain_void[POULSBACK_MK_CHAIN_SLOTS];
	u32 chain_no[POULSBACK_MK_CHAIN_NO_REASONS], chain_armed, chain_cancels;
	/* 3D completions the host took after a later one, and the most it was behind. */
	u32 chain_fence_late, chain_fence_late_max;
	struct mutex lock;
	wait_queue_head_t wait;
	bool enabled, ready, ta3d_active, ta3d_kicked, twod_active, twod_chain_ready,
		twod_host_fallback;
	/* Set under the engine IRQ lock at a loss: no re-arm. A recovery clears it before its program. */
	bool lost;
};

void poulsback_mk_init(struct poulsback_mk *state, void __iomem *regs, bool enabled);
/* On failure no page stays. Touches no SGX register. */
int poulsback_mk_alloc_pages(struct poulsback_mk *state);
/* The caller flushes the directory. */
void poulsback_mk_link(struct poulsback_mk *state, struct page *directory);
u32 poulsback_mk_free_pages(struct poulsback_mk *state);

/* Loads and starts the resident microkernel (docs/hardware/microkernel.md#start-up), once
 * DIR_LIST_BASE15, the DPM state and HOST_ENABLE are programmed. A loss before the init writes
 * returns -EIO with no SGX access, one before the final EVENT_PDS_ENABLE write -EIO with no further
 * write. Only with mk enabled. */
int poulsback_mk_rearm(struct poulsback_mk *state);
/* Host state only, idempotent: under the engine IRQ lock, before the power-down writes. */
void poulsback_mk_disarm_locked(struct poulsback_mk *state);
void poulsback_mk_cancel_ta3d_locked(struct poulsback_mk *state, bool spm_active);
void poulsback_mk_set_spm_locked(struct poulsback_mk *state, bool spm_active);
void poulsback_mk_set_twod_fallback_locked(struct poulsback_mk *state, bool fallback);
void poulsback_mk_irq_sw_event(struct poulsback_mk *state);
/* The MK's act_abort word, also once a loss cleared `ready`; 0 without its pages. */
u32 poulsback_mk_abort_word(const struct poulsback_mk *state);
bool poulsback_mk_aborted(const struct poulsback_mk *state);
u32 poulsback_mk_ta3d_jobs(const struct poulsback_mk *state);
bool poulsback_mk_ta_handed_off(const struct poulsback_mk *state);
/* Ring commands published and not yet consumed. */
u32 poulsback_mk_ring_pending(const struct poulsback_mk *state);
/* Under the engine IRQ lock: asks for the hand-off doorbell of the MK TA that reaches EXPECT; true
 * when it already did. A lost MK gets no word: false. */
bool poulsback_mk_request_ta_notify(struct poulsback_mk *state, u32 expect);
/* No hand-off doorbell for that MK TA: its waiter is chained. */
void poulsback_mk_quiet_ta_notify(struct poulsback_mk *state, u32 expect);
/* Counts the 3D completion step as late when the MK is already past it. */
void poulsback_mk_note_r3d_step(struct poulsback_mk *state);
bool poulsback_mk_poll_r3d_done(struct poulsback_mk *state);
/* Before a host-kicked raster that frees no DPM pages, with no raster on the GPU: the MK takes its
 * 3D memory free as seen, so it counts the completion at pixel end. Under the engine IRQ lock; a
 * lost MK gets no word. */
void poulsback_mk_r3d_no_free(struct poulsback_mk *state);
bool poulsback_mk_poll_twod_done(struct poulsback_mk *state);

int poulsback_mk_enqueue_twod(struct poulsback_mk *state, bool engine_ready, const u32 *words,
			      u32 count, u32 ops);
int poulsback_mk_enqueue_ta3d(struct poulsback_mk *state, bool engine_ready,
			      const struct poulsback_job *job, u32 raster_dpm_id,
			      u32 host_enable_restore);
int poulsback_mk_enqueue_pipe_ta3d(struct poulsback_mk *state, bool engine_ready,
				   const struct poulsback_job *job, u32 raster_dpm_id,
				   u32 host_enable_restore, u32 expect_r3d_seq);
/* The job chain (docs/hardware/microkernel.md "Job chain"); the _locked ones under the engine IRQ
 * lock. void: the id's command was never sent; result: 1 started, -1 dropped, 0 not yet decided;
 * retire: drops decided entries in id order (a dropped entry's action slot counts as done); cancel:
 * the MK drops every undecided entry armed so far. */
u32 poulsback_mk_chain_reserve_locked(struct poulsback_mk *state);
void poulsback_mk_chain_void_locked(struct poulsback_mk *state, u32 id);
int poulsback_mk_chain_result(const struct poulsback_mk *state, u32 id);
void poulsback_mk_chain_retire_locked(struct poulsback_mk *state);
bool poulsback_mk_chain_full(const struct poulsback_mk *state);
void poulsback_mk_chain_cancel_locked(struct poulsback_mk *state);
/* Entry ID for JOB: HEAD, then its packed Phase 1 and Phase 2 with RASTER_DPM_ID and
 * HOST_ENABLE_RESTORE patched in; the MK starts it at the 3D completion that makes r3d_done_seq
 * WAIT_R3D_SEQ. */
int poulsback_mk_enqueue_chain_ta3d(struct poulsback_mk *state, bool engine_ready,
				    const struct poulsback_job *job,
				    const struct poulsback_mk_quad *head, u32 raster_dpm_id,
				    u32 host_enable_restore, u32 wait_r3d_seq, u32 id);
int poulsback_mk_exec_spm_segment(struct poulsback_mk *state, bool engine_ready,
				  const struct sgx535_engine121_action *src, u32 count);
void poulsback_mk_show(struct seq_file *m, struct poulsback_mk *state);

#endif
