/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_MK_RING_H
#define POULSBACK_MK_RING_H

#include "poulsback_mk_image.h"
#include "poulsback_mk_layout.h"
#include "poulsback_sgx_regs.h"
#include "sgx535_engine121.h"
#include "sgx535_spm.h"

/* The control and scratch pages and the command ring. The offsets are those of
 * kernel/engine/mk/resident-{init2,main}.use. */

#define POULSBACK_MK_SA_WORDS 48U
#define POULSBACK_MK_RING_SLOTS 64U
#define POULSBACK_MK_RING_MASK (POULSBACK_MK_RING_SLOTS - 1U)

#define POULSBACK_MK_INIT_DONE_OFF 0x0c0U
#define POULSBACK_MK_RING_CTRL_OFF 0x100U
#define POULSBACK_MK_KICKER_OFF 0x110U
#define POULSBACK_MK_TA_NOTIFY_OFF 0x140U
#define POULSBACK_MK_CHAIN_GEN_OFF 0x1c0U
#define POULSBACK_MK_RING_SLOTS_OFF 0x200U

#define POULSBACK_MK_KICKER_VA (POULSBACK_MK_CTRL_VA + POULSBACK_MK_KICKER_OFF)
#define POULSBACK_MK_RING_CTRL_VA (POULSBACK_MK_CTRL_VA + POULSBACK_MK_RING_CTRL_OFF)
#define POULSBACK_MK_RING_SLOTS_VA (POULSBACK_MK_CTRL_VA + POULSBACK_MK_RING_SLOTS_OFF)

/* The opcodes resident-main.use handles; the driver sends TWOD_STREAM, EXEC_ACTIONS, EXEC_TA3D,
 * ARM_NEXT_3D and CHAIN_TA3D. */
#define POULSBACK_MK_CMD_NOP 1U
#define POULSBACK_MK_CMD_CORE_ID 2U
#define POULSBACK_MK_CMD_PING 3U
#define POULSBACK_MK_CMD_TWOD_STREAM 4U
#define POULSBACK_MK_CMD_EXEC_ACTIONS 5U
#define POULSBACK_MK_CMD_HWR_SAMPLE 6U
#define POULSBACK_MK_CMD_EXEC_TA3D 7U
#define POULSBACK_MK_CMD_ARM_NEXT_3D 8U
#define POULSBACK_MK_CMD_CHAIN_TA3D 9U
#define POULSBACK_MK_TWOD_MAX_WORDS 1024U
#define POULSBACK_MK_ACT_MAX 256U
/* The two phases of a TA -> 3D job. */
#define POULSBACK_MK_JOB_MAX_QUADS 72U

/* CHAIN_TA3D: at most DEPTH jobs wait in the MK behind the job on the GPU, at most SLOTS entries
 * are undecided, and an entry's Phase 1 starts with HEAD_QUADS quads (directory, DPM context,
 * HOST_ENABLE). Its flags: the host's id (bits 31:16), its cancel generation (11:4) and its payload
 * slot (13:12); the MK decides it once, writing flags | STARTED or flags | DROPPED to
 * chain_result[id & 3]. */
#define POULSBACK_MK_CHAIN_DEPTH 2U
#define POULSBACK_MK_CHAIN_SLOTS 4U
#define POULSBACK_MK_CHAIN_HEAD_QUADS 2U
#define POULSBACK_MK_CHAIN_STARTED 1U
#define POULSBACK_MK_CHAIN_DROPPED 2U
#define POULSBACK_MK_CHAIN_FLAGS(id, gen)                                                          \
	((((poulsback_mk_u32)(id) & 0xffffU) << 16) | (((poulsback_mk_u32)(gen) & 0xffU) << 4))

/* Compact 16-byte MK packet quad:
 *   Fast write pair (w0 bit 31 == 0, w2 bit 31 == 0):
 *     str w0, w1; str w2, w3
 *   Single write + NOP pad (w0 bit 31 == 0, w2 == POULSBACK_MK_PKT_NOP):
 *     str w0, w1
 *   Extended op (w0 bit 31 == 1):
 *     w0 = 0x80000000 | (ext_op << 16) | (offset >> 2)
 *     w1 = val/mask, w2 = expect, w3 = 0 */
#define POULSBACK_MK_PKT_EXT_BIT 0x80000000U
#define POULSBACK_MK_PKT_NOP 0x80000000U
#define POULSBACK_MK_PKT_OP_READ 1U
#define POULSBACK_MK_PKT_OP_WAIT_EQ 2U
#define POULSBACK_MK_PKT_OP_SET_BITS 5U
#define POULSBACK_MK_PKT_OP_CLEAR_BITS 6U
#define POULSBACK_MK_PKT_OP_USE_INV 7U
#define POULSBACK_MK_PKT_EXT(op, off)                                                              \
	(POULSBACK_MK_PKT_EXT_BIT | (((poulsback_mk_u32)(op)) << 16) |                             \
	 (((poulsback_mk_u32)(off) >> 2) & 0x3fffU))

struct poulsback_mk_quad {
	poulsback_mk_u32 w0;
	poulsback_mk_u32 w1;
	poulsback_mk_u32 w2;
	poulsback_mk_u32 w3;
};

/* Bit 0: raise SW_EVENT; bits 13:12: the payload page's slot. */
#define POULSBACK_MK_FLAG_IRQ 1U
#define POULSBACK_MK_FLAG_SLOT_SHIFT 12U
#define POULSBACK_MK_FLAG_SLOT(s)                                                                  \
	(((poulsback_mk_u32)(s) & POULSBACK_MK_BUF_MASK) << POULSBACK_MK_FLAG_SLOT_SHIFT)

#define POULSBACK_MK_REG_USE_CODE_BASE15 0x0a48U
#define POULSBACK_MK_REG_EVENT_PDS_ENABLE 0x0a58U
#define POULSBACK_MK_REG_EVENT_OTHER_PDS_EXEC 0x0a68U
#define POULSBACK_MK_REG_EVENT_OTHER_PDS_DATA 0x0a6cU
#define POULSBACK_MK_REG_EVENT_OTHER_PDS_INFO 0x0a70U
#define POULSBACK_MK_REG_EVENT_KICKER 0x0ac4U
#define POULSBACK_MK_REG_EVENT_KICK 0x0ac8U

#define POULSBACK_MK_USE_CODE_BASE15_VAL ((POULSBACK_MK_USE_VA >> 7) | (3U << 25))

/* The SGX535's EVENT_PDS_ENABLE masks, never sharing a bit with HOST_ENABLE. The MK sees 2D complete
 * as IR0 bit 14 (0x4000) and TA finished as IR1 bit 9 (0x200). */
#define POULSBACK_MK_PDS_ENABLE_BASE (EV_DONE | EV_TWOD_COMPLETE)
#define POULSBACK_MK_PDS_ENABLE_TA3D (POULSBACK_MK_PDS_ENABLE_BASE | EV_TA_FINISHED)

/* A core's image and what the host tells the hardware of it. */
struct poulsback_mk_image {
	const unsigned char *use, *pds;
	poulsback_mk_u32 use_bytes, pds_bytes; /* at most two code pages, and one */
	poulsback_mk_u32 pds_chunks, pds_info; /* EVENT_OTHER_PDS_DATA and _INFO */
	poulsback_mk_u32 events; /* EVENT_PDS_ENABLE between jobs; TA finished joins it for a job */
	poulsback_mk_u32 host;	 /* HOST_ENABLE beside them */
	/* 3D memory free in r3d_events, the events of the running raster the MK has seen; with pixel
	 * end they make a completion. The SGX535's image holds them as IR1 bits (0x10 and 0x400000),
	 * the SGX545's as EVENT_STATUS bits (EV_DONE). */
	poulsback_mk_u32 r3d_free;
};

struct poulsback_mk_slot {
	poulsback_mk_u32 opcode;
	poulsback_mk_u32 flags;
	poulsback_mk_u32 arg0;
	poulsback_mk_u32 arg1;
};

struct poulsback_mk_ring_ctrl {
	poulsback_mk_u32 write_idx;
	poulsback_mk_u32 read_idx;
	poulsback_mk_u32 ring_mask;
	poulsback_mk_u32 reserved;
};

struct poulsback_mk_ctrl_page {
	poulsback_mk_u32 sa_init[POULSBACK_MK_SA_WORDS]; /* +0x000..+0x0bf */
	poulsback_mk_u32 init_done;			 /* +0x0c0 */
	poulsback_mk_u32 pad_c4[15];			 /* +0x0c4..+0x0ff */
	struct poulsback_mk_ring_ctrl ring;		 /* +0x100..+0x10f */
	poulsback_mk_u32 kicker;			 /* +0x110 (16B aligned, ring line) */
	poulsback_mk_u32 pad_114[11];			 /* +0x114..+0x13f */
	poulsback_mk_u32 ta_notify_seq;			 /* +0x140 (own 64B cache line) */
	poulsback_mk_u32 pad_144[31];			 /* +0x144..+0x1bf */
	poulsback_mk_u32 chain_gen;			 /* +0x1c0 (own 64B cache line) */
	poulsback_mk_u32 pad_1c4[15];			 /* +0x1c4..+0x1ff */
	struct poulsback_mk_slot slots[POULSBACK_MK_RING_SLOTS]; /* +0x200..+0x5ff */
};

struct poulsback_mk_scratch_page {
	poulsback_mk_u32 completed_cmds;    /* +0x000 */
	poulsback_mk_u32 kicks_served;	    /* +0x004 */
	poulsback_mk_u32 last_seq;	    /* +0x008 */
	poulsback_mk_u32 core_id;	    /* +0x00c */
	poulsback_mk_u32 core_rev;	    /* +0x010 */
	poulsback_mk_u32 ping_out0;	    /* +0x014 */
	poulsback_mk_u32 ping_out1;	    /* +0x018 */
	poulsback_mk_u32 unknown_cmds;	    /* +0x01c */
	poulsback_mk_u32 twod_jobs;	    /* +0x020 */
	poulsback_mk_u32 ta3d_jobs;	    /* +0x024 */
	poulsback_mk_u32 act_abort;	    /* +0x028 */
	poulsback_mk_u32 hwr_ta_sig;	    /* +0x02c */
	poulsback_mk_u32 hwr_3d_sig;	    /* +0x030 */
	poulsback_mk_u32 hwr_2d_sig;	    /* +0x034 */
	poulsback_mk_u32 hwr_samples;	    /* +0x038 */
	poulsback_mk_u32 last_ir0;	    /* +0x03c */
	poulsback_mk_u32 last_ir1;	    /* +0x040 */
	poulsback_mk_u32 ta_irqs;	    /* +0x044 */
	poulsback_mk_u32 ta_pending_count;  /* +0x048 */
	poulsback_mk_u32 ta_pending_va;	    /* +0x04c */
	poulsback_mk_u32 r3d_events;	    /* +0x050 */
	poulsback_mk_u32 r3d_done_seq;	    /* +0x054 */
	poulsback_mk_u32 r3d_irqs;	    /* +0x058 */
	poulsback_mk_u32 pipe_wait_r3d_seq; /* +0x05c */
	poulsback_mk_u32 pipe_ta_ready;	    /* +0x060 */
	poulsback_mk_u32 twod_done_seq;	    /* +0x064 */
	poulsback_mk_u32 twod_irqs;	    /* +0x068 */
	poulsback_mk_u32 twod_active;	    /* +0x06c */
	poulsback_mk_u32 twod_target;	    /* +0x070 */
	poulsback_mk_u32 twod_busy_waits;   /* +0x074 */
	poulsback_mk_u32 twod_q_head;	    /* +0x078 */
	poulsback_mk_u32 twod_q_tail;	    /* +0x07c */
	poulsback_mk_u32 twod_q[16];	    /* +0x080..+0x0bf: 4 x {slot_va, count, ops, 0} */
	poulsback_mk_u32 chain_q_head;	    /* +0x0c0 */
	poulsback_mk_u32 chain_q_tail;	    /* +0x0c4 */
	poulsback_mk_u32 chain_q[16];	  /* +0x0c8..+0x107: 4 x {Phase 1 VA, counts, seq, flags} */
	poulsback_mk_u32 chain_result[4]; /* +0x108..+0x117: by id & 3 */
	poulsback_mk_u32 chain_started;	  /* +0x118 */
	poulsback_mk_u32 chain_decl_busy; /* +0x11c */
	poulsback_mk_u32 chain_decl_state;  /* +0x120 */
	poulsback_mk_u32 chain_decl_cancel; /* +0x124 */
	poulsback_mk_u32 chain_dropped;	    /* +0x128 */
	poulsback_mk_u32 chain_late;	    /* +0x12c */
	poulsback_mk_u32 chain_irq_skipped; /* +0x130 */
	poulsback_mk_u32 chain_run_flags;   /* +0x134: the last chained job started */
};

struct poulsback_mk_packer {
	struct poulsback_mk_quad *dst;
	poulsback_mk_u32 cap;
	poulsback_mk_u32 count;
	poulsback_mk_u32 pending_reg;
	poulsback_mk_u32 pending_val;
	int has_pending;
	int failed;
};

static inline void poulsback_mk_packer_init(struct poulsback_mk_packer *p,
					    struct poulsback_mk_quad *dst, poulsback_mk_u32 cap)
{
	p->dst = dst;
	p->cap = cap;
	p->count = 0U;
	p->pending_reg = 0U;
	p->pending_val = 0U;
	p->has_pending = 0;
	p->failed = 0;
}

static inline int poulsback_mk_packer_flush(struct poulsback_mk_packer *p)
{
	if (p->failed)
		return -1;
	if (!p->has_pending)
		return 0;
	if (p->count >= p->cap) {
		p->failed = 1;
		return -1;
	}
	p->dst[p->count++] = (struct poulsback_mk_quad){p->pending_reg, p->pending_val,
							POULSBACK_MK_PKT_NOP, 0U};
	p->has_pending = 0;
	return 0;
}

static inline int poulsback_mk_packer_write(struct poulsback_mk_packer *p, poulsback_mk_u32 offset,
					    poulsback_mk_u32 val, poulsback_mk_u32 *val_word_idx)
{
	poulsback_mk_u32 reg = (offset >> 2) & 0x3fffU;

	if (p->failed || (offset & 3U)) {
		p->failed = 1;
		return -1;
	}
	if (!p->has_pending) {
		if (p->count >= p->cap) {
			p->failed = 1;
			return -1;
		}
		p->pending_reg = reg;
		p->pending_val = val;
		p->has_pending = 1;
		if (val_word_idx)
			*val_word_idx = p->count * 4U + 1U;
		return 0;
	}
	if (p->count >= p->cap) {
		p->failed = 1;
		return -1;
	}
	if (val_word_idx)
		*val_word_idx = p->count * 4U + 3U;
	p->dst[p->count++] = (struct poulsback_mk_quad){p->pending_reg, p->pending_val, reg, val};
	p->has_pending = 0;
	return 0;
}

static inline int poulsback_mk_packer_ext(struct poulsback_mk_packer *p, poulsback_mk_u32 op,
					  poulsback_mk_u32 offset, poulsback_mk_u32 val,
					  poulsback_mk_u32 expect)
{
	if (p->failed || (offset & 3U) || poulsback_mk_packer_flush(p) || p->count >= p->cap) {
		p->failed = 1;
		return -1;
	}
	p->dst[p->count++] =
		(struct poulsback_mk_quad){POULSBACK_MK_PKT_EXT(op, offset), val, expect, 0U};
	return 0;
}

static inline int poulsback_mk_packer_append(struct poulsback_mk_packer *p,
					     const struct sgx535_engine121_action *src,
					     unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		int ret;

		switch (src[i].kind) {
		case SGX535_ENGINE121_WRITE:
			/* never a bare write: the task that makes it runs from that cache, and USE_INV reads
			 * the register back itself */
			if (src[i].offset == REG_USE_CACHE && src[i].value == 1U) {
				ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_USE_INV,
							      REG_USE_CACHE, 1U, 0U);
				i += i + 1U < count &&
				     src[i + 1U].kind == SGX535_ENGINE121_READBACK &&
				     src[i + 1U].offset == REG_USE_CACHE;
			} else {
				ret = poulsback_mk_packer_write(p, src[i].offset, src[i].value, 0);
			}
			break;
		case SGX535_ENGINE121_READBACK:
			ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_READ, src[i].offset,
						      0U, 0U);
			break;
		case SGX535_ENGINE121_WAIT_SET:
			ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_WAIT_EQ, src[i].offset,
						      src[i].mask, src[i].mask);
			break;
		case SGX535_ENGINE121_WAIT_CLEAR:
			ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_WAIT_EQ, src[i].offset,
						      src[i].mask, 0U);
			break;
		case SGX535_SPM_SET_BITS:
			ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_SET_BITS,
						      src[i].offset, src[i].value, 0U);
			break;
		case SGX535_SPM_CLEAR_BITS:
			ret = poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_CLEAR_BITS,
						      src[i].offset, ~src[i].value, 0U);
			break;
		default:
			p->failed = 1U;
			return -1;
		}
		if (ret)
			return -1;
	}
	return 0;
}

/* The USE cache invalidate, just before the arm of TA finished and the kick, is the MK's own USE_INV
 * packet. Once the MK runs, the host writes it only in what it programs itself: a TA, also one whose
 * kick it leaves to the MK (engine_ta_program_setup: beside a raster with the USSE drained), a raster
 * with no TA running (engine_raster_begin_locked) and a split scene's render whose steps it runs. */
static inline int poulsback_mk_packer_ta_finish(struct poulsback_mk_packer *p,
						const struct poulsback_mk_image *image,
						const struct sgx535_engine121_action *ta_tail,
						unsigned int tail_count)
{
	if (!tail_count)
		return -1;
	return (poulsback_mk_packer_append(p, ta_tail, tail_count - 1U) ||
		poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_USE_INV, REG_USE_CACHE, 1U, 0U) ||
		poulsback_mk_packer_write(p, POULSBACK_MK_REG_EVENT_PDS_ENABLE,
					  image->events | EV_TA_FINISHED, 0) ||
		poulsback_mk_packer_append(p, &ta_tail[tail_count - 1U], 1U) ||
		poulsback_mk_packer_flush(p))
		       ? -1
		       : 0;
}

/* BEGIN: what the core needs before a raster with no TA beside it. */
static inline int poulsback_mk_packer_r3d_begin(struct poulsback_mk_packer *p,
						const struct sgx535_engine121_action *begin,
						unsigned int begin_count,
						poulsback_mk_u32 query_mask,
						poulsback_mk_u32 *out_dpm_word_idx)
{
	if (poulsback_mk_packer_write(p, REG_HOST_CLEAR, EV_TA_FINISHED, 0) ||
	    poulsback_mk_packer_write(p, REG_TE_TPCCONTROL, TPC_FLUSH, 0) ||
	    poulsback_mk_packer_ext(p, POULSBACK_MK_PKT_OP_WAIT_EQ, REG_EVENT_STATUS, EV_TPC_FLUSH,
				    EV_TPC_FLUSH) ||
	    poulsback_mk_packer_write(p, REG_HOST_CLEAR, EV_TPC_FLUSH, 0) ||
	    poulsback_mk_packer_write(p, REG_DPM_CONTEXT_ID, 0U, out_dpm_word_idx) ||
	    poulsback_mk_packer_append(p, begin, begin_count))
		return -1;
	if (query_mask && poulsback_mk_packer_write(p, REG_ISP_VISTEST_CTRL, query_mask, 0))
		return -1;
	return 0;
}

static inline int poulsback_mk_packer_r3d_finish(struct poulsback_mk_packer *p,
						 const struct poulsback_mk_image *image,
						 const struct sgx535_engine121_action *raster_tail,
						 unsigned int tail_count)
{
	return (poulsback_mk_packer_append(p, raster_tail, tail_count) ||
		poulsback_mk_packer_write(p, POULSBACK_MK_REG_EVENT_PDS_ENABLE, image->events, 0) ||
		poulsback_mk_packer_write(p, REG_HOST_ENABLE, image->host, 0) ||
		poulsback_mk_packer_flush(p))
		       ? -1
		       : 0;
}

static inline void poulsback_mk_ctrl_init(struct poulsback_mk_ctrl_page *ctrl)
{
	unsigned int i;

	for (i = 0; i < POULSBACK_MK_SA_WORDS; i++)
		ctrl->sa_init[i] = 0U;
	ctrl->sa_init[0] = POULSBACK_MK_CTRL_VA;
	ctrl->sa_init[1] = POULSBACK_MK_RING_CTRL_VA;
	ctrl->sa_init[2] = POULSBACK_MK_RING_SLOTS_VA;
	ctrl->sa_init[3] = POULSBACK_MK_SCRATCH_VA;
	ctrl->sa_init[4] = POULSBACK_MK_PDS_EVENT_VA;
	ctrl->sa_init[5] = POULSBACK_MK_PDS_DATA_CHUNKS;
	ctrl->sa_init[6] = POULSBACK_MK_TWOD_BUF_VA;
	ctrl->sa_init[7] = POULSBACK_MK_ACT_BUF_VA;
	ctrl->init_done = 0U;
	ctrl->kicker = 0U;
	ctrl->ta_notify_seq = 0U;
	ctrl->chain_gen = 0U;
	ctrl->ring.write_idx = 0U;
	ctrl->ring.read_idx = 0U;
	ctrl->ring.ring_mask = POULSBACK_MK_RING_MASK;
	ctrl->ring.reserved = 0U;
}

static inline void poulsback_mk_link_directory(poulsback_mk_u32 dir[1024],
					       const poulsback_mk_u64 phys[POULSBACK_MK_PAGES])
{
	dir[0x380U] = (poulsback_mk_u32)phys[1] | 1U;
	dir[0x381U] = (poulsback_mk_u32)phys[2] | 1U;
}

static inline int poulsback_mk_ring_full(poulsback_mk_u32 write_idx, poulsback_mk_u32 read_idx)
{
	return (poulsback_mk_u32)(write_idx - read_idx) >= POULSBACK_MK_RING_SLOTS;
}

static inline int poulsback_mk_buf_full(poulsback_mk_u32 submitted, poulsback_mk_u32 completed)
{
	return (poulsback_mk_u32)(submitted - completed) >= POULSBACK_MK_BUF_SLOTS;
}

#endif
