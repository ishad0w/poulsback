// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_bo.h"
#include "poulsback_compat.h"
#include "poulsback_engine.h"
#include "poulsback_errsite.h"
#include "poulsback_file.h"
#include "poulsback_framebuffer.h"
#include "poulsback_gpu.h"
#include "poulsback_debug.h"
#include "poulsback_job.h"
#include "poulsback_transition.h"
#include "poulsback_mk.h"
#include "poulsback_overlap.h"
#include "poulsback_regtable.h"
#include "poulsback_sched_compat.h"
#include "poulsback_sgx.h"
#include "poulsback_sgx_regs.h"
#include "poulsback_teardown.h"
#include "poulsback_twod.h"
#include "poulsback_colour.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "sgx_engine.h"
#include "poulsback_engine_irq.h"
#include "sgx545_spm.h"
#include "poulsback_source_epoch.h"
#include "sgx_use_code_bank.h"

#include <asm/cacheflush.h>
#include <linux/bitmap.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <drm/drm_file.h>
#include <drm/drm_print.h>
#include <drm/gpu_scheduler.h>
#include <linux/debugfs.h>
#include <linux/dma-fence.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/rcupdate.h>
#include <linux/suspend.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

/* A DPM page index is 16 bits: the table area has a u32 entry for every index the DPM can form. */
#define ENGINE_DPM_PAGES 8192U
#define ENGINE_TABLE_PAGES (0x10000U * 4U / PAGE_SIZE)
#define ENGINE_AREA_TABLES(pages) (((pages) + 1023U) / 1024U)
#define ENGINE_DEVICE_TABLES                                                                       \
	(ENGINE_AREA_TABLES(ENGINE_DPM_PAGES) + ENGINE_AREA_TABLES(ENGINE_TABLE_PAGES))
static_assert(ENGINE_TABLE_PAGES * PAGE_SIZE >= ENGINE_DPM_PAGES * sizeof(u32));
/* The table pages the DPM's free lists use: one entry per pool page, from index 0. */
#define ENGINE_TABLE_LIVE_PAGES (ENGINE_DPM_PAGES * 4U / PAGE_SIZE)
static_assert(ENGINE_TABLE_LIVE_PAGES == POULSBACK_VM_LINK_PAGES);
/* The page table whose first entries map them, in every directory. */
#define ENGINE_LINK_TABLE ENGINE_AREA_TABLES(ENGINE_DPM_PAGES)

#define REG_ISP_RGN_BASE 0x0408U
#define REG_USE_CODE_BASE0 0x0a0cU
/* The TA's pages in bits 31:16. */
#define REG_DPM_PAGE_STATUS 0x0724U
#define REG_DPM_TA_TABLE_BASE 0x0618U
#define REG_DPM_TA_FREE_LIST 0x061cU
#define REG_DPM_TA_THRESHOLD 0x0620U
#define REG_DPM_ZLS_THRESHOLD 0x0624U
#define REG_DPM_GLOBAL_LIST 0x0628U
#define REG_DPM_STATE_TABLE 0x062cU
#define REG_DPM_CONTEXT_PAGES 0x0638U
#define REG_DPM_TA_ALLOC 0x0648U
#define REG_DPM_PARTIAL_CONTEXT 0x065cU
#define REG_DPM_PDS_THRESHOLD 0x0668U
#define REG_DPM_TASK_TA_FREE 0x0684U
#define REG_DPM_CONTEXT_PB_BASE 0x0664U
/* Its compare bits, set where two pools differ: 0 TA/host, 1 TA/3D, 2 3D/host. One
 * pool for the TA and the 3D and none for the host (EMGD's host sets none): 5, as EMGD
 * computes them from its pools. */
#define DPM_PB_SHARED_TA_3D 5U
#define REG_DPM_3D_FREE_LIST 0x0604U
#define REG_DPM_3D_ALLOC 0x064cU
#define REG_DPM_3D_CONTEXT_PAGES 0x0660U
#define REG_DPM_TASK_3D_FREE 0x0680U
#define REG_DPM_OUTOFMEM 0x069cU
#define DPM_OOM_RESTART 1U
#define DPM_OOM_ABORTALL 4U
#define REG_DPM_FREE_STATUS1 0x0700U
#define REG_DPM_FREE_STATUS2 0x0710U
#define REG_DPM_GLOBAL_STATUS 0x072cU
/* REG_DPM_CONTEXT_ID: ALLOC (TA) bit 2, DALLOC (3D) bit 1, LS (CLEAR target) bit 0. */
#define DPM_CONTEXT_ALLOC_LS(c) ((c) << 2 | (c))
#define DPM_CONTEXT_DALLOC(c) ((c) << 1)
#define REG_DMS_CTRL 0x0a74U
#define REG_USE_MOE 0x0b30U
#define DMS_DISABLE_VERTEX_PIXEL_EVENT 0x7U
#define USE_SERV_EMPTY 0x00010000U
#define REG_BIF_BASE15 0x0c70U
#define REG_TA_REQ_BASE 0x0c90U

/* The SGX core reset (HW-BOOT-006/007, docs/hardware/platforms.md "Core reset after a loss"). */
#define REG_BIF_BANK_SET 0x0c74U
#define BIF_REQUESTER_BASES 16U
/* Faults the reset drains through the dummy page before it gives up (a HOLD); the vendor loops
 * without a bound. */
#define ENGINE_RESET_DRAIN_MAX 64U
#define ENGINE_RESET_FAULTS 8U
#define ENGINE_RESET_SNAP 17U
/* A recovery storm: a loss after ENGINE_RECOVER_STORM recoveries within
 * ENGINE_RECOVER_WINDOW_MS is a HOLD (Windows' TDR limit: 5 in 60 s). */
#define ENGINE_RECOVER_STORM 5U
#define ENGINE_RECOVER_WINDOW_MS 60000U
/* Address spaces the recoveries of a boot may hold (each keeps its memory until reboot); a loss
 * that would hold more is a HOLD. */
#define ENGINE_RECOVER_SPACES 16U

/* An idle GPU routes every requester to the kernel directory (slot 15). A 3D job's requesters use
 * slot 0 (BASE0), a 2D job's slot 1 (BASE1), so that a 2D job runs during a raster pass. */
#define ENGINE_BANK0_IDLE POULSBACK_OVERLAP_BANK0_IDLE
#define ENGINE_WAIT_NS 100000000ULL
#define ENGINE_WAIT_US (ENGINE_WAIT_NS / 1000U)
#define ENGINE_RASTER_BUSY_US 100U
/* Of a job, or of each part of its scene: memory that ran out, up to three times where both limits
 * move between, and the TA's stop, or the TA's end; the raster's end; its pages. */
#define ENGINE_IRQS_MISSED_MAX 6U
/* engine_usse_idle's positive result: the 3D's USSE did not drain within ENGINE_WAIT_US, DMS issues
 * again and the TA waits for the raster's end. */
#define ENGINE_DRAIN_LATE 1
#define ENGINE_SPIN_US 1000U
#define ENGINE_SLEEP_US 20U
/* For the free list's registers after a load's event, and for its last link in memory. */
#define ENGINE_LINKS_LATE_US 1000U
/* The late reads before a program's wait leaves the spin: what it starts is expected within a few
 * reads. Each wait of a TA list has them before it sleeps; a raster started under the IRQ lock has
 * them once for its whole list (engine_raster_now_locked). */
#define ENGINE_ACTION_SPIN_READS 20U
#define ENGINE_JOB_TIMEOUT_MS 2000U
#define ENGINE_FAULT_LOOK_MS 100U /* the 3D timer's period on a core without a fault event */
/* A drain in which no job ends for this long outlived two of its timeouts: an engine bug, a HOLD. */
#define ENGINE_QUIESCE_MS (2U * ENGINE_JOB_TIMEOUT_MS + 100U)
/* System sleep waits this long for jobs that do end, then is refused: a client's four frames in
 * flight normally take at most 8 s. User space is frozen meanwhile; the kernel's freezer gives up
 * on a busy task after 20 s. */
#define ENGINE_SLEEP_DRAIN_MS (5U * ENGINE_JOB_TIMEOUT_MS)

/* While jobs run, and briefly after, the CPUs stay out of C2 and deeper: this Atom's LAPIC timer
 * stops there (HW-IRQ-003). C1E's exit latency is 10 us, C2's 20 us. */
#define ENGINE_CPU_LATENCY_US 10
#define ENGINE_QOS_IDLE_MS 100

/* The default of gpu_idle_off_ms (docs/internals/kernel/engine.md#idle-power-down). The delay is at
 * least ENGINE_QOS_IDLE_MS. */
#define ENGINE_IDLE_OFF_MS 1000
static int gpu_idle_off_ms = -1;
module_param(gpu_idle_off_ms, int, 0644);
MODULE_PARM_DESC(
	gpu_idle_off_ms,
	"Power the GPU down after this many ms idle (0 never, -1 default 1000; only where a power island exists)");

static bool mk = true;
module_param(mk, bool, 0444);
MODULE_PARM_DESC(
	mk,
	"Resident USSE microkernel (default 1); 0 at load: the host-driven event paths, a diagnostic switch");

/* 0 at load: every loss is a HOLD until reboot, a diagnostic switch
 * (docs/internals/kernel/execution.md#recovery). */
static bool gpu_recovery = true;
module_param(gpu_recovery, bool, 0444);
MODULE_PARM_DESC(
	gpu_recovery,
	"Reset the GPU core after a hang, fault or out of memory (default 1); 0 at load: hold until reboot");

/* The 2D core: SOCIF bits 7:0 count the slave port's free
 * slots, 0x80 when empty; BLIT_STATUS bits 23:0 count completed commands, bit
 * 24 is busy. Words go in bursts of at most 0x60 from the port base, as PSB's
 * (psb_sgx.c psb_2d_submit). */
#define TWOD_SOCIF_EMPTY 0x80U
#define TWOD_SOCIF_FREE 0xffU
#define TWOD_BURST 0x60U

#define ENGINE_TPC_FLUSH_US 1000U

/* late: waits the first read did not end; slept: those that outlasted the spin. */
struct engine_wait {
	u32 count, late, slept, max_ns;
};

/* Recorded at a recovery's reset start; debugfs "recovery regs" prints them in this order. */
#define SNAP_CLOCK_STATUS 0U /* the profile's reg_clock_status */
static const u32 engine_reset_snap_regs[ENGINE_RESET_SNAP] = {
	REG_EVENT_STATUS,	REG_EVENT_STATUS2, REG_HOST_ENABLE,	 REG_BIF_CTRL,
	REG_BIF_INT_STAT,	REG_BIF_FAULT,	   REG_BIF_MEM_REQ_STAT, REG_SOFT_RESET,
	REG_USE0_DM_SLOT,	REG_USE1_DM_SLOT,  REG_TWOD_BLIT_STATUS, REG_TWOD_SOCIF,
	SNAP_CLOCK_STATUS,	REG_BIF_BANK0,	   REG_DPM_REQUESTING,	 REG_DPM_PAGE_STATUS,
	REG_BIF_MEM_ARB_CONFIG,
};

/* RECOVERING: lost, its jobs failed, until engine_recover_work makes it READY again
 * or turns the loss into a HOLD (WEDGED). */
enum engine_state { ENGINE_DOWN, ENGINE_READY, ENGINE_WEDGED, ENGINE_RECOVERING };

/* Under the engine IRQ lock, counted only with the metrics category set. */
struct poulsback_engine_metrics {
	u64 ta_busy_ns, raster_busy_ns, twod_busy_ns;
	/* the union of the 3D jobs' [start, done] and the end of its last interval */
	u64 core3d_busy_ns, core3d_end_ns;
	struct poulsback_engine_latency {
		u64 count, sum_ns, max_ns;
	} fence3d, fence2d;
};

enum engine_root_reason {
	ENGINE_ROOT_FIRST_USE,
	ENGINE_ROOT_PARTIAL,
	ENGINE_ROOT_OOM_ABORT,
	ENGINE_ROOT_RECOVERY,
	ENGINE_ROOT_OTHER,
	ENGINE_ROOT_REASONS,
	ENGINE_ROOT_SKIP = ENGINE_ROOT_REASONS
};

#define ENGINE_SLOTS (6U + 2U * POULSBACK_OVERLAP_JOBS_3D + 2U * POULSBACK_MK_BUF_SLOTS - 1U)

/* Why a due raster is left to raster_work (engine_raster_later_locked). */
enum engine_raster_later {
	ENGINE_RASTER_NOW,
	ENGINE_RASTER_TA,
	ENGINE_RASTER_SPLIT,
	ENGINE_RASTER_BUSY,
	ENGINE_RASTER_TABLE,
	ENGINE_RASTER_MK,
	ENGINE_RASTER_TURN,
	ENGINE_RASTER_REASONS
};

struct poulsback_engine {
	struct drm_device *dev;
	const struct poulsback_gpu *gpu;
	void __iomem *regs;
	enum engine_state state;
	int error;
	u64 bringup_ns;
	struct page *directory, *tables[ENGINE_DEVICE_TABLES];
	u32 table_index[ENGINE_DEVICE_TABLES], table_pde[ENGINE_DEVICE_TABLES];
	struct page **dpm[2];
	struct drm_gpu_scheduler sched, sched2d;
	/* Both ordered. wq: TA starts and ends, raster starts not made at once, OOM; wq2d: 2D starts and
	 * feeding the 2D core. */
	struct workqueue_struct *wq, *wq2d;
	struct work_struct raster_work, oom_work, twod_work, start_work, ta_end_work;
	/* The CPU latency limit held while jobs run, under qos_lock; qos_relax drops it. */
	struct pm_qos_request cpu_qos;
	struct delayed_work qos_relax, idle_work;
	struct mutex qos_lock;
	bool qos_held;
	/* Under power_lock. off: the SGX is deinitialised (island cut); power_closed: no idle power-down
	 * any more (unload, system sleep); power_refusals: idle readouts that kept it on. */
	struct mutex power_lock;
	struct delayed_work power_work;
	bool off, power_closed;
	u32 power_downs, power_wakes, power_refusals;
	/* The positive gpu_idle_off_ms last logged as having no effect; written only at engine start and
	 * by qos_relax. */
	int idle_off_noted;
	/* BIF faults inside the MK's VA window (EDM protect refused a requester). */
	u32 mk_protect_faults;
	u64 wake_ns, wake_ns_max;
	u64 rearm_ns;
	/* Under the engine IRQ lock. ready3d is the raster queue (jobs whose TA finished and raster-only
	 * jobs), wait3d the 3D jobs that wait for their turn, both in order; start_*: due to start, taken
	 * by their work item (start_raster: or at once, engine_raster_now_locked). chain2d: 2D jobs of
	 * job2d's space the MK runs after it, empty without a job2d. slots is every slot, oldest job first
	 * per fence context. */
	struct poulsback_overlap ov;
	union {
		struct {
			struct poulsback_job *raster_job, *start_raster;
			struct poulsback_job *ready3d[POULSBACK_OVERLAP_JOBS_3D];
			struct poulsback_job *ta_job, *start_ta;
			struct poulsback_job *wait3d[POULSBACK_OVERLAP_JOBS_3D];
			struct poulsback_job *job2d;
			struct poulsback_job *chain2d[POULSBACK_MK_BUF_SLOTS - 1U];
			struct poulsback_job *start2d;
			struct poulsback_job *wait2d[POULSBACK_MK_BUF_SLOTS];
		};
		struct poulsback_job *slots[ENGINE_SLOTS];
	};
	u32 overlapped;
	u32 ta_in_raster; /* beside a 3D job's raster or ready job */
	u32 ta_beside_ro; /* of those, beside a queued or running raster-only raster */
	u32 ta_deferred;  /* put back: the raster's USSE did not drain */
	/* The space whose free list the DPM has loaded, with a reference; NULL: the engine's own, which no
	 * TA uses. links_shown: every directory maps its links, else the engine's pages in their place.
	 * Changed under the engine IRQ lock by the ordered wq, by the scheduler's worker (direct_ta) and
	 * by engine_program. */
	struct poulsback_vm *links_vm;
	bool links_shown;
	u32 link_ptes[POULSBACK_VM_LINK_PAGES]; /* of the engine's pages */
	/* Lists loaded and lists made anew at a change of space, and the longest of each; lists shown
	 * again; lists left with pages taken, or with a broken link at the end or, by the walk of
	 * POULSBACK_SELFCHECK, anywhere; lists whose end reached memory only after a wait. */
	u32 links_switched, links_made, links_reshown, links_taken, links_broken, links_late;
	u64 links_switch_max_ns, links_make_max_ns;
	u32 jobs3d_max; /* the most 3D jobs in the engine at once */
	u32 oom_drains;
	u32 ro_beside_ta;
	/* The first step of raster_job's program that raster_work still has to run; 0: none, as the
	 * program begins with a write. No TA starts before it ran. */
	u32 raster_next;
	/* Host rasters started under the lock their event took, those of them raster_work finished, and
	 * the ones left to it whole. */
	u32 rasters_now, rasters_rest, rasters_later[ENGINE_RASTER_REASONS];
	bool oom_deferred; /* a TA out of memory restarts at a TA job's raster end */
	/* ... or this TA job, behind raster-only rasters only, once they drained */
	struct poulsback_job *oom_drain;
	/* 0x630 as last written, and the context the next TA takes. */
	u32 dpm_id, dpm_next;
	spinlock_t fence_lock;
	/* 2D jobs pushed waiting on another context's fence and not yet run or freed, under
	 * twod_limit_lock with sched2d's bound on running jobs. */
	spinlock_t twod_limit_lock;
	u32 twod_blocked;
	/* 3D fences on fence_context, 2D on the next: each scheduler's run_job
	 * alone advances its seqno, in its own signal order. */
	u64 fence_context, seqno[2];
	/* The latest 2D fence (no reference): set by run_job, cleared at its
	 * release before its RCU free, so a reader under RCU may try to get it. */
	struct dma_fence *last2d;
	/* zls_raised: a limit is not at its base. */
	bool zls_raised, mte_both, spm_idle, mte_find;
	/* A split scene (partial renders, below). spm_snapped: spm_snap holds the last timeout's;
	 * spm_whole: from route E's whole-scene render to its job's end. */
	u8 spm, spm_snapped, spm_whole;
	/* mte_page, mte_rgn: the page the MTE held when both requesters were denied (mte_both) and its
	 * region. spm_steps: TE steps since the last render; on a core that raises the limit last, 1 while
	 * it is up. zls_saved: the ZLS threshold the page search (mte_find) replaced. spm_idle: an idle
	 * abort, or a page found in no region, so the render's end arms the search. */
	u16 mte_page, mte_rgn, spm_steps, zls_saved;
	/* spm_seen: the render's EVENT_STATUS bits; spm_pages: the TA's pages left after it;
	 * spm_requesting: the last REQUESTING read; spm_before: the pages in use before the render, on a
	 * core that raises the limit last. */
	u32 spm_seen, spm_pages, spm_before, spm_requesting, partials, te_steps, boths, moves,
		wholes, spm_snap[29];
	/* Partial renders of jobs with DRAW_MASK_CUT, those of them without a mask scratch, and those of
	 * jobs whose own ZLSCTL stores nothing. */
	u32 mask_partials, mask_noscratch, nostore_partials;
	/* Idle aborts, page searches ended, the pages those moved; the global list's limits lowered. */
	u32 idles, finds, reissues, globals;
	struct sgx_spm_program spm_program;
	u32 jobs, raster_only_jobs, oom_resumes, submits;
	/* The scene root before a TA (engine_root_reason), counted once the start goes on: clears skipped,
	 * clears by reason, skips POULSBACK_SELFCHECK found a word in. root_epoch advances at each program
	 * and loss, so a root left zero before it is cleared again. */
	u32 root_skips, root_clears[ENGINE_ROOT_REASONS], root_violations, root_epoch;
	/* Jobs whose references stay until reboot (HOLD). */
	u32 held;
	/* The SGX core reset (engine_recover_work), under the engine IRQ lock except recover_reset_ns
	 * and recover_spank_clears (the work alone). recover_resetting: from the reset's start to its end; a loss the
	 * interrupt reports then is recover_late and ends the recovery in a HOLD. recover_armed: the
	 * program enabled the host's events again; until then engine_irq ignores a poll of the event
	 * registers. recoverable: the loss being reported is one recovery covers (engine_lose_locked).
	 * tails: run_job sections after the IRQ lock that started on a ready engine; the reset waits for
	 * them. recover_vms: the spaces recoveries held, whose jobs fail in run_job. */
	struct work_struct recover_work;
	wait_queue_head_t recover_wait;
	struct page *reset_pd, *reset_pt, *reset_page;
	bool recover_resetting, recover_armed, recoverable, in_irq;
	u32 tails, recover_spaces, recover_ceilings;
	struct poulsback_vm *recover_vms[ENGINE_RECOVER_SPACES];
	int recover_cause, recover_ret, recover_late;
	u32 recoveries, recover_failures, recover_storms, recover_absorbed;
	/* jobs failed at a loss; jobs held with their space, once recovered */
	u32 recover_failed, retained;
	u32 recover_pending, recover_drain, recover_drain_total, recover_spank_clears;
	u32 recover_fault_stat[ENGINE_RESET_FAULTS], recover_fault_addr[ENGINE_RESET_FAULTS];
	u32 recover_pre[ENGINE_RESET_SNAP];
	u64 recover_lost_ns, recover_reset_ns, recover_total_ns;
	u64 recover_at[ENGINE_RECOVER_STORM];
	u32 recover_at_next;
	/* The parameter pages the last TA pass took, and the most any took. */
	u32 ta_pages, ta_pages_max;
	/* engine_pt_probe's entries right after the DPM program. */
	u32 pt_boot[6];
	/* Hardware fences not yet released. */
	atomic_t fences;
	bool routed, programmed, quiesced;
	/* CPU time of the job paths and the BOs SUBMIT's calls listed, under the engine IRQ lock
	 * (engine_add_ns), as the 2D ones below. */
	u64 submit_ns, run_ns, raster_ns, submit_phase_ns[POULSBACK_SUBMIT_PHASES], submit_bos;
	/* twod_irqs: bit-27 events; twod_busy_waits: completions that found the core still busy. */
	u32 twod_jobs, twod_submits, twod_words, twod_irqs, twod_busy_waits;
	u64 twod_submit_ns, twod_ns;
	/* irqs_missed: a job's timeout, or a look before it, found an event that had raised no interrupt. */
	u32 irqs, irqs_missed, faults, last_event1, last_event2, fault_stat, fault_addr;
	/* engine_poll's: the TA's TPC flush, the USSE drain before a TA beside a raster, the DPM free-list
	 * loads. */
	struct engine_wait tpc_wait, usse_wait, dpm_wait;
	u32 raster_late, raster_late_max_us; /* rasters that worked on after their events */
	/* The TA whose TPC flush is written, until engine_ta_end ends it. */
	struct poulsback_job *ta_ending;
	/* The waiting job whose CHAIN_TA3D command is being sent: one at a time, so entries reach the ring
	 * in id order. */
	struct poulsback_job *chain_inflight;
	struct poulsback_mk mk;
	struct poulsback_engine_metrics metrics;
};
static_assert(offsetof(struct poulsback_engine, wait2d) ==
	      offsetof(struct poulsback_engine, slots[ENGINE_SLOTS - POULSBACK_MK_BUF_SLOTS]));

static DEFINE_MUTEX(engine_lock);
static struct poulsback_engine *engine;

/* The hang dump (docs/internals/kernel/diagnostics.md#hang-dump), under the engine IRQ lock: what
 * the SGX was doing at the first loss since the module was loaded and at the latest. Not part of the
 * engine, so that it outlives one. */
#define ENGINE_HANG_SCHEMA 1U
/* Seven slots, the MK's chained 2D jobs and the 3D jobs that wait. */
#define ENGINE_HANG_JOBS (7U + POULSBACK_MK_BUF_SLOTS - 1U + POULSBACK_OVERLAP_JOBS_3D)
static const u32 engine_hang_regs[] = {
	REG_BIF_BANK0,	     0x21cU /* TE regions */, REG_ISP_RGN_BASE, REG_DPM_FREE_STATUS1,
	REG_DPM_PAGE_STATUS, REG_DPM_GLOBAL_STATUS,   REG_EVENT_STATUS, REG_EVENT_STATUS2,
};
#define ENGINE_HANG_CORE_REGS 20U /* room for the profile's hang_regs */
enum engine_hang_outcome { ENGINE_HANG_RECOVERING, ENGINE_HANG_RECOVERED, ENGINE_HANG_HELD };
struct engine_hang {
	u64 ns;
	enum engine_hang_outcome outcome;
	/* reset_error: of a recovery that failed. absorbed: the reports that came after the loss. */
	int error, reset_error;
	u32 absorbed;
	bool off;
	const char *fault_cause;
	u32 fault_stat, fault_addr, event1, event2, mk_abort, mk_ta3d_jobs;
	u32 regs[ARRAY_SIZE(engine_hang_regs)];
	const u32 *core_offsets;
	u32 core_regs[ENGINE_HANG_CORE_REGS];
	u32 job_count;
	struct engine_hang_job {
		const char *slot, *kind;
		u64 submit_ns, ta_start_ns, run_start_ns;
		u32 serial, count, fed, region_array, dpm, partials, pde_flags, pte_flags;
	} jobs[ENGINE_HANG_JOBS];
};
static_assert(sizeof(struct engine_hang) <= 4096);
/* record[0]: the first loss; record[1]: the latest, from the second on. */
static struct engine_hangs {
	u32 losses;
	struct engine_hang record[2];
} engine_hangs;

/* The CPU hotplug hold (docs/internals/kernel/engine.md#cpu-hotplug): while a CPU is offline the
 * idle power-down does not cut the Oak Trail island. engine_hp_lock, then power_lock; never
 * engine_lock (the hotplug lock is held here). */
static DEFINE_MUTEX(engine_hp_lock);
static struct poulsback_engine *engine_hp;
static DECLARE_BITMAP(engine_cpus_down, NR_CPUS);
static bool engine_hp_island; /* the hold owns the island of an engine that is off */
/* Registration failed: the island stays on for the boot. Written before publication (engine_lock),
 * at registration (engine_hp_lock, power_lock) and at unload after the power work is closed
 * (engine_hp_lock); read by the power work under power_lock. */
static bool engine_hp_failed;
/* Under power_lock: the hold was logged for this episode (CPUs offline), and the episode began with
 * CPUs offline at registration (nosmt, maxcpus=, SMT off before load); a CPU taken offline later
 * does not change that cause. */
static bool engine_hp_noted, engine_hp_seeded;
static int engine_hp_state = -1;

static inline void engine_metrics_ta(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (poulsback_debug_metrics_on())
		e->metrics.ta_busy_ns += ktime_get_ns() - job->ta_start_ns;
}

/* At an ordinary TA end (host or MK): a TA that ran out of memory or split may leave tail pointers
 * in the scene root; one that did neither leaves pages [0, end) zero. */
static void engine_root_ta_end_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	struct poulsback_scene *scene = job->scene;
	if (job->ta_split) {
		scene->root = POULSBACK_SCENE_ROOT_PARTIAL;
	} else if (job->ta_oom || job->oom_resumed) {
		scene->root = POULSBACK_SCENE_ROOT_OOM;
	} else {
		scene->root = POULSBACK_SCENE_ROOT_ZERO;
		scene->root_pages = job->clear_start + job->clear_count;
		scene->root_epoch = e->root_epoch;
	}
}

/* Jobs are freed in done order, so only the part after the last counted end is new. */
static inline void engine_metrics_core3d(struct poulsback_engine_metrics *t, u64 start, u64 end)
{
	if (start && end > t->core3d_end_ns) {
		t->core3d_busy_ns += end - max(start, t->core3d_end_ns);
		t->core3d_end_ns = end;
	}
}

/* From the done fence's signal timestamp. The job's hardware fence (e->fences) keeps the engine; a
 * job that never ran has none. */
static inline void engine_metrics_job(struct poulsback_job *job)
{
	struct poulsback_engine *e = READ_ONCE(engine);
	struct poulsback_engine_latency *latency;
	unsigned long irq;
	u64 end, ns;
	if (!poulsback_debug_metrics_on() || !e || job->held || !job->done || job->done->error ||
	    !test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &job->done->flags))
		return;
	end = ktime_to_ns(job->done->timestamp);
	ns = end - job->submit_ns;
	latency = job->twod ? &e->metrics.fence2d : &e->metrics.fence3d;
	irq = poulsback_engine_irq_lock();
	latency->count++;
	latency->sum_ns += ns;
	latency->max_ns = max(latency->max_ns, ns);
	/* A 2D job with every operation clipped away never started. */
	if (job->run_start_ns)
		*(job->twod ? &e->metrics.twod_busy_ns : &e->metrics.raster_busy_ns) +=
			end - job->run_start_ns;
	/* From a job's TA start (its raster start when it has no TA) to its done fence, overlaps counted
	 * once. The host may see an MK hand-off only at the completion; raster_busy_ns then holds none of
	 * the raster. */
	if (!job->twod)
		engine_metrics_core3d(&e->metrics,
				      job->ta_start_ns ? job->ta_start_ns : job->run_start_ns, end);
	poulsback_engine_irq_unlock(irq);
}

/* Software state only: no register, no power reference. */
void poulsback_engine_metrics(struct seq_file *m)
{
	static const char *const states[] = {"down", "ready", "wedged", "recovering"};
	struct poulsback_engine_metrics t;
	u32 jobs, raster_only_jobs, twod_jobs, oom_resumes, ta_pages, ta_pages_max, held, beside_ro,
		jobs3d_max, oom_drains, ro_beside_ta, wait3d = 0, wait2d = 0, ready, i, recoveries,
						      recover_failures, retained;
	bool ta, raster, run2d;
	struct drm_psb_private *p;
	struct poulsback_engine *e;
	unsigned long irq;
	mutex_lock(&engine_lock);
	e = engine;
	if (!e) {
		seq_puts(m, "gpu.state none\n");
		goto unlock;
	}
	irq = poulsback_engine_irq_lock();
	t = e->metrics;
	jobs = e->jobs;
	raster_only_jobs = e->raster_only_jobs;
	twod_jobs = e->twod_jobs;
	oom_resumes = e->oom_resumes;
	ta_pages = e->ta_pages;
	ta_pages_max = e->ta_pages_max;
	held = e->held;
	recoveries = e->recoveries;
	recover_failures = e->recover_failures;
	retained = e->retained;
	ta = e->ta_job || e->start_ta;
	ready = e->start_raster != NULL;
	raster = e->raster_job;
	run2d = e->job2d || e->start2d;
	beside_ro = e->ta_beside_ro;
	jobs3d_max = e->jobs3d_max;
	oom_drains = e->oom_drains;
	ro_beside_ta = e->ro_beside_ta;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++) {
		wait3d += e->wait3d[i] != NULL;
		ready += e->ready3d[i] != NULL;
	}
	for (i = 0; i < POULSBACK_MK_BUF_SLOTS; i++)
		wait2d += e->wait2d[i] != NULL;
	poulsback_engine_irq_unlock(irq);
	p = to_drm_psb_private(e->dev);
	seq_printf(m,
		   "gpu.state %s\ngpu.error %d\ngpu.held %u\ngpu.jobs_3d %u\n"
		   "gpu.jobs_3d_raster_only %u\ngpu.jobs_2d %u\n"
		   "gpu.oom_resumes %u\ngpu.ta_pages %u\ngpu.ta_pages_max %u\n",
		   states[e->state], e->error, held, jobs, raster_only_jobs, twod_jobs, oom_resumes,
		   ta_pages, ta_pages_max);
	seq_printf(m, "gpu.recoveries %u\ngpu.recovery_failures %u\ngpu.retained_jobs %u\n",
		   recoveries, recover_failures, retained);
	seq_printf(m,
		   "gpu.ta_busy_ns %llu\ngpu.3d_busy_ns %llu\ngpu.2d_busy_ns %llu\n"
		   "gpu.3d_core_busy_ns %llu\n",
		   t.ta_busy_ns, t.raster_busy_ns, t.twod_busy_ns, t.core3d_busy_ns);
	seq_printf(m,
		   "gpu.fence_3d.count %llu\ngpu.fence_3d.sum_ns %llu\ngpu.fence_3d.max_ns %llu\n",
		   t.fence3d.count, t.fence3d.sum_ns, t.fence3d.max_ns);
	seq_printf(m,
		   "gpu.fence_2d.count %llu\ngpu.fence_2d.sum_ns %llu\ngpu.fence_2d.max_ns %llu\n",
		   t.fence2d.count, t.fence2d.sum_ns, t.fence2d.max_ns);
	seq_printf(m,
		   "gpu.queue.3d_wait %u\ngpu.queue.ta %u\ngpu.queue.3d_ready %u\n"
		   "gpu.queue.3d_raster %u\ngpu.queue.2d_wait %u\ngpu.queue.2d_run %u\n"
		   "gpu.queue.hw_3d %u\ngpu.queue.hw_2d %u\n",
		   wait3d, ta, ready, raster, wait2d, run2d, poulsback_sched_running(&e->sched),
		   poulsback_sched_running(&e->sched2d));
	seq_printf(
		m,
		"gpu.wait3d_max %u\ngpu.ta_beside_ro %u\ngpu.oom_drains %u\ngpu.ro_beside_ta %u\n",
		jobs3d_max, beside_ro, oom_drains, ro_beside_ta);
	seq_printf(m, "gtt.aperture_pages %u\ngtt.stolen_bytes %llu\n", p->gtt.gatt_pages,
		   (u64)p->gtt.stolen_size);
	poulsback_file_metrics(m, e->dev);
unlock:
	mutex_unlock(&engine_lock);
}

/* Process context, no lock held: DONE spun for ENGINE_SPIN_US, then read between sleeps, up to
 * TIMEOUT_US in all. True once DONE holds. */
static bool engine_poll(struct poulsback_engine *e, struct engine_wait *w,
			bool (*done)(const struct poulsback_engine *e, u32 arg), u32 arg,
			u32 timeout_us)
{
	u32 spin = min(timeout_us, ENGINE_SPIN_US), ns;
	u64 start = ktime_get_ns();
	bool ok = done(e, arg);
	w->late += !ok;
	/* A sleep of 0 spins. Not read_poll_timeout_atomic: from 6.6 on it does not count the reads'
	 * own time. */
	if (!ok && read_poll_timeout(done, ok, ok, 0, spin, false, e, arg) && timeout_us > spin) {
		w->slept++;
		(void)read_poll_timeout(done, ok, ok, ENGINE_SLEEP_US, timeout_us - spin, false, e,
					arg);
	}
	w->count++;
	ns = ktime_get_ns() - start;
	w->max_ns = max(w->max_ns, ns);
	return ok;
}

/* SPIN is ENGINE_ACTION_SPIN_READS for the TA list, else 0. */
static int engine_actions_spin(void __iomem *regs, const struct sgx_engine_action *a, size_t n,
			       u32 spin)
{
	bool hit;
	u32 v, i;

	for (; n; n--, a++) {
		switch (a->kind) {
		case SGX_ENGINE_WRITE:
			writel(a->value, regs + a->offset);
			break;
		case SGX_ENGINE_READBACK:
			(void)readl(regs + a->offset);
			break;
		case SGX_ENGINE_WAIT_SET:
		case SGX_ENGINE_WAIT_CLEAR:
			for (i = 0, hit = false, v = 0; i < spin && !hit; i++) {
				v = readl(regs + a->offset);
				hit = (v & a->mask) == a->value;
				if (!hit)
					cpu_relax();
			}
			if (!hit &&
			    readl_poll_timeout(regs + a->offset, v, (v & a->mask) == a->value,
					       ENGINE_SLEEP_US, ENGINE_WAIT_US)) {
				pr_err("poulsback: wait %#x & %#x == %#x timed out (read %#x)\n",
				       a->offset, a->mask, a->value, v);
				return POULSBACK_ERRSITE(-ETIMEDOUT);
			}
			break;
		default:
			return POULSBACK_ERRSITE(-EINVAL);
		}
	}
	return 0;
}

static int engine_actions(void __iomem *regs, const struct sgx_engine_action *a, size_t n)
{
	return engine_actions_spin(regs, a, n, 0);
}

static const char *engine_fence_name(struct dma_fence *fence)
{
	return "poulsback";
}

/* A hardware fence pins the module from its init to its RCU free: a sync_file may outlive every
 * file of the device, and these ops are module text. The last module_put runs in an RCU callback,
 * which psb_exit's rcu_barrier() waits for, never in a function that returns into module text after
 * it. */
static void engine_fence_free(struct rcu_head *rcu)
{
	kfree(container_of(rcu, struct dma_fence, rcu));
	module_put(THIS_MODULE);
}

static void engine_fence_release(struct dma_fence *fence)
{
	struct poulsback_engine *e = READ_ONCE(engine);
	if (e) {
		atomic_dec(&e->fences);
		(void)cmpxchg(&e->last2d, fence, NULL);
	}
	if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
		pr_debug("poulsback: %s fence=%px engine=%px context=%llu seqno=%llu\n", __func__,
			 fence, e, fence->context, fence->seqno);
	call_rcu(&fence->rcu, engine_fence_free);
}

static const struct dma_fence_ops engine_fence_ops = {
	.get_driver_name = engine_fence_name,
	.get_timeline_name = engine_fence_name,
	.release = engine_fence_release,
};

static void engine_qos_busy(struct poulsback_engine *e)
{
	cancel_delayed_work_sync(&e->qos_relax);
	mutex_lock(&e->qos_lock);
	if (!e->qos_held) {
		cpu_latency_qos_update_request(&e->cpu_qos, ENGINE_CPU_LATENCY_US);
		e->qos_held = true;
	}
	mutex_unlock(&e->qos_lock);
}

/* Any context. */
static void engine_qos_idle(struct poulsback_engine *e)
{
	mod_delayed_work(system_percpu_wq, &e->qos_relax, msecs_to_jiffies(ENGINE_QOS_IDLE_MS));
}

/* A register that a core may lack: then 0. Not for a job's path. */
static u32 engine_read(const struct poulsback_engine *e, u32 offset)
{
	const u32 *r = e->gpu->absent;

	for (; r && *r; r++)
		if (*r == offset)
			return 0;
	return readl(e->regs + offset);
}

static u32 engine_reset_snap_reg(const struct poulsback_engine *e, u32 i)
{
	const u32 reg = engine_reset_snap_regs[i];
	return reg == SNAP_CLOCK_STATUS ? e->gpu->reg_clock_status : reg;
}

static u32 engine_host_enable_mask(const struct poulsback_engine *e)
{
	u32 mask;

	if (!mk)
		return e->gpu->engine_events;
	if (e->spm)
		return e->gpu->engine_events | EV_SW_EVENT;
	mask = e->gpu->microkernel->host;
	if (e->mk.ta3d_active)
		mask &= ~EV_TA_FINISHED;
	if (e->mk.twod_host_fallback)
		mask |= EV_TWOD_COMPLETE;
	return mask;
}

static bool engine_twod_mk_eligible(const struct poulsback_engine *e,
				    const struct poulsback_job *job)
{
	return e->mk.ready && job->count <= POULSBACK_MK_TWOD_MAX_WORDS && job->expected > 0U &&
	       job->expected <= POULSBACK_MK_TWOD_MAX_WORDS;
}

/* False when the queue (N slots) is full. */
static bool engine_push_job_locked(struct poulsback_job **q, u32 n, struct poulsback_job *job)
{
	u32 i = 0;
	while (i < n && q[i])
		i++;
	if (i == n)
		return false;
	q[i] = job;
	return true;
}

static bool engine_push_front_job_locked(struct poulsback_job **q, u32 n, struct poulsback_job *job)
{
	if (q[n - 1U])
		return false;
	if (n > 1U)
		memmove(q + 1, q, (n - 1U) * sizeof(*q));
	q[0] = job;
	return true;
}

static struct poulsback_job *engine_pop_job_locked(struct poulsback_job **q, u32 n)
{
	struct poulsback_job *head = q[0];

	if (!head)
		return NULL;
	if (n > 1U)
		memmove(q, q + 1, (n - 1U) * sizeof(*q));
	q[n - 1U] = NULL;
	return head;
}

static bool engine_busy_locked(const struct poulsback_engine *e)
{
	return e->ta_job || e->ready3d[0] || e->raster_job || e->job2d || e->chain2d[0] ||
	       e->wait3d[0] || e->wait2d[0] || e->start_ta || e->start_raster || e->start2d;
}

/* A job the MK may start without the host (docs/hardware/microkernel.md "Job chain"): an armed
 * waiting head, or a chained job whose completion came before its decision. */
static bool engine_chain_armed_locked(const struct poulsback_engine *e)
{
	return (e->wait3d[0] && e->wait3d[0]->chain_id) || (e->start_ta && e->start_ta->chain_id);
}

static int engine_idle_off_ms(const struct poulsback_engine *e)
{
	int ms = READ_ONCE(gpu_idle_off_ms);
	if (!psb_sgx_has_island(e->dev))
		return 0;
	return ms < 0 ? ENGINE_IDLE_OFF_MS : ms;
}

/* Logged once per value, where the delay would have taken effect and at engine start. */
static void engine_idle_off_note(struct poulsback_engine *e)
{
	int ms = READ_ONCE(gpu_idle_off_ms);
	if (psb_sgx_has_island(e->dev) || ms <= 0 || ms == e->idle_off_noted)
		return;
	e->idle_off_noted = ms;
	drm_info(
		e->dev,
		"gpu_idle_off_ms %d has no effect: this GPU has no SGX power island the driver can cut, so it stays powered\n",
		ms);
}

static void engine_qos_relax(struct work_struct *work)
{
	struct poulsback_engine *e =
		container_of(to_delayed_work(work), struct poulsback_engine, qos_relax);
	unsigned long irq = poulsback_engine_irq_lock();
	bool busy = engine_busy_locked(e);
	int ms;
	poulsback_engine_irq_unlock(irq);
	if (busy)
		return; /* its completion queues this again */
	mutex_lock(&e->qos_lock);
	if (e->qos_held) {
		cpu_latency_qos_update_request(&e->cpu_qos, PM_QOS_DEFAULT_VALUE);
		e->qos_held = false;
	}
	mutex_unlock(&e->qos_lock);
	engine_idle_off_note(e);
	ms = engine_idle_off_ms(e);
	if (ms > 0)
		mod_delayed_work(system_percpu_wq, &e->power_work,
				 msecs_to_jiffies(max(ms - ENGINE_QOS_IDLE_MS, 0)));
}

/* Waiters return with -EIO. The scheduler's finished fence, which userspace sees, takes it first:
 * on 6.1 it does not inherit the hardware fence's error. */
static void engine_job_eio(struct poulsback_job *job)
{
	dma_fence_set_error(&job->base.s_fence->finished, -EIO);
	dma_fence_set_error(job->done, -EIO);
	dma_fence_signal(job->done);
}

/* free_job keeps every resource a held job references. */
static void engine_hold_job_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	job->held = true;
	e->held++;
	engine_job_eio(job);
}

/* A job that fails at or after a recovery and is not held itself: its space had no job on the GPU,
 * or an earlier recovery already holds it (run_job). free_job releases the job. */
static void engine_fail_job_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	e->recover_failed++;
	engine_job_eio(job);
}

static void engine_lose_job_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (e->state == ENGINE_RECOVERING && !poulsback_vm_held(job->vm))
		engine_fail_job_locked(e, job);
	else
		engine_hold_job_locked(e, job);
}

static void engine_hold_locked(struct poulsback_engine *e, struct poulsback_job **slot)
{
	struct poulsback_job *job = *slot;
	*slot = NULL;
	if (job && !job->held)
		engine_lose_job_locked(e, job);
}

static void engine_lost_note(struct poulsback_engine *e, u32 held)
{
	drm_err(e->dev, "GPU lost (%d), %u jobs held: acceleration off until reboot\n", e->error,
		held);
}

/* Oldest first per fence context, so that no waiter sees a later job lost before an earlier one. */
static void engine_lose_slots_locked(struct poulsback_engine *e)
{
	u32 i;
	for (i = 0; i < ENGINE_SLOTS; i++)
		engine_hold_locked(e, &e->slots[i]);
}

static struct engine_hang *engine_hang_latest_locked(void)
{
	return &engine_hangs.record[engine_hangs.losses > 1U];
}

static void engine_hang_job_locked(struct engine_hang *h, const char *slot,
				   const struct poulsback_job *job)
{
	u32 pde = 0, pte = 0;
	if (!job)
		return;
	if (h->error == -EFAULT)
		poulsback_vm_peek(job->vm, h->fault_addr, &pde, &pte);
	h->jobs[h->job_count++] = (struct engine_hang_job){
		.slot = slot,
		.kind = job->twod	   ? "2d"
			: job->raster_only ? "raster_only"
					   : "3d",
		.serial = job->serial,
		.submit_ns = job->submit_ns,
		.ta_start_ns = job->ta_start_ns,
		.run_start_ns = job->run_start_ns,
		/* the entries' flags, never their page address */
		.pde_flags = pde & ~(u32)PAGE_MASK,
		.pte_flags = pte & ~(u32)PAGE_MASK,
		.count = job->count,
		.fed = job->fed,
		.region_array = job->region_array,
		.dpm = job->dpm,
		.partials = job->partials,
	};
}

/* The offset of the core's own register I in the dump, 0 after the last. */
static u32 engine_hang_core_reg(const struct engine_hang *h, u32 i)
{
	return h->core_offsets && i < ENGINE_HANG_CORE_REGS ? h->core_offsets[i] : 0;
}

/* Records a loss while the jobs are still in their slots. Reads the SGX only while it is powered,
 * and writes nothing but the record. */
static const char *engine_fault_cause(const struct poulsback_gpu *gpu, u32 stat);
static void engine_hang_note_locked(const struct poulsback_engine *e, int error,
				    enum engine_hang_outcome outcome)
{
	struct engine_hang *h;
	u32 i;
	engine_hangs.losses++;
	h = engine_hang_latest_locked();
	memset(h, 0, sizeof(*h));
	h->ns = ktime_get_ns();
	h->error = error;
	h->outcome = outcome;
	h->off = e->off;
	h->event1 = e->last_event1;
	h->event2 = e->last_event2;
	h->mk_abort = poulsback_mk_abort_word(&e->mk);
	h->mk_ta3d_jobs = poulsback_mk_ta3d_jobs(&e->mk);
	if (error == -EFAULT) {
		h->fault_stat = e->fault_stat;
		h->fault_addr = e->fault_addr;
		h->fault_cause = engine_fault_cause(e->gpu, e->fault_stat);
	}
	h->core_offsets = e->gpu->hang_regs;
	if (!e->off) {
		for (i = 0; i < ARRAY_SIZE(engine_hang_regs); i++)
			h->regs[i] = readl(e->regs + engine_hang_regs[i]);
		for (i = 0; engine_hang_core_reg(h, i); i++)
			h->core_regs[i] = readl(e->regs + h->core_offsets[i]);
	}
	engine_hang_job_locked(h, poulsback_mk_ta_handed_off(&e->mk) ? "raster" : "ta", e->ta_job);
	engine_hang_job_locked(h, "ta_start", e->start_ta);
	/* The MK may have started a chained job, and ended the one before it, unseen by the host. */
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++)
		if (e->wait3d[i] && e->wait3d[i]->chain_id)
			engine_hang_job_locked(h, "ta_chained", e->wait3d[i]);
	engine_hang_job_locked(h, "raster_ready", e->ready3d[0]);
	engine_hang_job_locked(h, "raster_start", e->start_raster);
	engine_hang_job_locked(h, "raster", e->raster_job);
	engine_hang_job_locked(h, "twod", e->job2d);
	for (i = 0; i < POULSBACK_MK_BUF_SLOTS - 1U; i++)
		engine_hang_job_locked(h, "twod_chained", e->chain2d[i]);
	engine_hang_job_locked(h, "twod_start", e->start2d);
}

/* What a stored BIF_INT_STAT says about the fault, for the log and debugfs only
 * (docs/hardware/memory.md#fault-causes). */
static const char *engine_fault_cause(const struct poulsback_gpu *gpu, u32 stat)
{
	if (stat & gpu->fault.no_page)
		return "no valid page";
	return gpu->fault.no_page && stat & gpu->fault.requesters
		       ? "the page likely refused the access"
		       : "unknown cause";
}

static void engine_hang_print(struct seq_file *m, const struct engine_hang *h, u32 loss)
{
	static const char *const outcomes[] = {"recovering", "recovered", "held"};
	u32 i;
	seq_printf(m, "loss %u ns %llu error %d outcome %s", loss, h->ns, h->error,
		   outcomes[h->outcome]);
	if (h->reset_error)
		seq_printf(m, " reset_error %d", h->reset_error);
	seq_printf(m, " absorbed %u off %u\n", h->absorbed, h->off);
	if (h->error == -EFAULT)
		seq_printf(m, "fault %08x at %08x\nfault_cause %s\n", h->fault_stat, h->fault_addr,
			   h->fault_cause);
	seq_printf(m, "last_event %08x %08x\nmk act_abort %08x ta3d_jobs %u\n", h->event1,
		   h->event2, h->mk_abort, h->mk_ta3d_jobs);
	if (!h->off) {
		seq_puts(m, "regs");
		for (i = 0; i < ARRAY_SIZE(engine_hang_regs); i++)
			seq_printf(m, " %03x=%08x", engine_hang_regs[i], h->regs[i]);
		for (i = 0; engine_hang_core_reg(h, i); i++)
			seq_printf(m, " %03x=%08x", h->core_offsets[i], h->core_regs[i]);
		seq_puts(m, "\n");
	}
	for (i = 0; i < h->job_count; i++) {
		const struct engine_hang_job *job = &h->jobs[i];
		seq_printf(m, "job %s serial %u kind %s", job->slot, job->serial, job->kind);
		seq_printf(m, " submit_ns %llu ta_start_ns %llu run_start_ns %llu", job->submit_ns,
			   job->ta_start_ns, job->run_start_ns);
		seq_printf(m, " words %u fed %u region_array %u dpm %u partials %u", job->count,
			   job->fed, job->region_array, job->dpm, job->partials);
		if (h->error == -EFAULT)
			seq_printf(m, " pde_flags %03x pte_flags %03x", job->pde_flags,
				   job->pte_flags);
		seq_puts(m, "\n");
	}
}

/* Software state only: no register, no power reference, no engine needed. */
int poulsback_engine_hang_show(struct seq_file *m, void *unused)
{
	struct engine_hangs *copy = kmalloc(sizeof(*copy), GFP_KERNEL);
	unsigned long irq;
	(void)unused;
	if (!copy)
		return -ENOMEM;
	irq = poulsback_engine_irq_lock();
	*copy = engine_hangs;
	poulsback_engine_irq_unlock(irq);
	if (copy->losses) {
		seq_printf(m, "schema %u\nt_ns %llu\nlosses %u\n", ENGINE_HANG_SCHEMA,
			   ktime_get_ns(), copy->losses);
		engine_hang_print(m, &copy->record[0], 1);
	}
	if (copy->losses > 1U)
		engine_hang_print(m, &copy->record[1], copy->losses);
	kfree(copy);
	return 0;
}

/* An unknown GPU outcome: the engine stops for the boot (HOLD). The VM layer freezes before any
 * lost fence signals, so a close that waited for one finds it frozen. The first loss pins the
 * module for good: a lost engine never tears down, and a reload would reset a GPU in an unknown
 * state. */
static void engine_hold_all_locked(struct poulsback_engine *e, int error)
{
	bool first = e->state != ENGINE_WEDGED, recovering = e->state == ENGINE_RECOVERING;
	u32 held = e->held;
	poulsback_bo_freeze();
	e->state = ENGINE_WEDGED;
	e->root_epoch++;
	WRITE_ONCE(e->mk.ready, false);
	e->mk.lost = true;
	/* Best effort, at the first report only: the MK starts no chained job it has not started yet. */
	if (first && e->mk.chain_seq != e->mk.chain_retired)
		poulsback_mk_chain_cancel_locked(&e->mk);
	if (!e->error)
		e->error = error;
	engine_qos_idle(e);
	if (recovering) {
		/* the loss whose recovery failed; the SGX may be without power */
		engine_hang_latest_locked()->outcome = ENGINE_HANG_HELD;
		engine_hang_latest_locked()->reset_error = error;
	} else if (first) {
		engine_hang_note_locked(e, error, ENGINE_HANG_HELD);
	} else {
		engine_hang_latest_locked()->absorbed++;
	}
	engine_lose_slots_locked(e);
	if (first) {
		__module_get(THIS_MODULE);
		engine_lost_note(e, e->held - held);
	}
}

/* The slots engine_gpu_spaces_locked reads. */
#define ENGINE_GPU_JOBS (7U + 2U * POULSBACK_OVERLAP_JOBS_3D + POULSBACK_MK_BUF_SLOTS - 1U)

/* The spaces of the jobs that may have reached the GPU, those due to start or armed for the MK
 * chain included, each once and not yet held. A recovery holds them before any lost fence signals:
 * the reset ends their requests, but nothing shows what they wrote, so their pages stay until
 * reboot. */
static u32 engine_gpu_spaces_locked(struct poulsback_engine *e, struct poulsback_vm **vms)
{
	struct poulsback_job *gpu[ENGINE_GPU_JOBS];
	u32 i, j, n = 0, k = 0;
	gpu[n++] = e->ta_job;
	gpu[n++] = e->start_ta;
	gpu[n++] = e->start_raster;
	gpu[n++] = e->raster_job;
	gpu[n++] = e->job2d;
	gpu[n++] = e->start2d;
	gpu[n++] = e->chain_inflight;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++)
		gpu[n++] = e->ready3d[i];
	for (i = 0; i < POULSBACK_MK_BUF_SLOTS - 1U; i++)
		gpu[n++] = e->chain2d[i];
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++)
		gpu[n++] = e->wait3d[i] && e->wait3d[i]->chain_id ? e->wait3d[i] : NULL;
	for (i = 0; i < n; i++) {
		if (!gpu[i] || poulsback_vm_held(gpu[i]->vm))
			continue;
		for (j = 0; j < k && vms[j] != gpu[i]->vm; j++)
			;
		if (j == k)
			vms[k++] = gpu[i]->vm;
	}
	return k;
}

static void engine_retain_locked(struct poulsback_engine *e)
{
	struct poulsback_vm *vms[ENGINE_GPU_JOBS];
	u32 i, n = engine_gpu_spaces_locked(e, vms);
	for (i = 0; i < n; i++) {
		poulsback_vm_hold(vms[i]);
		if (e->recover_spaces < ENGINE_RECOVER_SPACES)
			e->recover_vms[e->recover_spaces++] = vms[i];
	}
}

/* The jobs of a space a recovery held run nothing again. A space only a video HOLD holds still runs
 * SGX jobs. */
static bool engine_recover_held_locked(const struct poulsback_engine *e,
				       const struct poulsback_vm *vm)
{
	u32 i;
	for (i = 0; i < e->recover_spaces; i++)
		if (e->recover_vms[i] == vm)
			return true;
	return false;
}

/* Takes a loss the SGX core reset recovers (docs/internals/kernel/execution.md#recovery): the
 * spaces of the jobs on the GPU are held, every job in a slot fails and the recovery work resets
 * the SGX. False: the caller's HOLD. */
static bool engine_recover_locked(struct poulsback_engine *e, int error)
{
	struct poulsback_vm *vms[ENGINE_GPU_JOBS];
	u64 now = ktime_get_ns();
	u32 at = e->recover_at_next % ENGINE_RECOVER_STORM;
	if (!gpu_recovery || !e->reset_pd || e->state != ENGINE_READY || e->off || !e->recoverable)
		return false;
	if (e->recover_at_next >= ENGINE_RECOVER_STORM &&
	    now - e->recover_at[at] < (u64)ENGINE_RECOVER_WINDOW_MS * NSEC_PER_MSEC) {
		e->recover_storms++;
		return false;
	}
	if (e->recover_spaces + engine_gpu_spaces_locked(e, vms) > ENGINE_RECOVER_SPACES) {
		e->recover_ceilings++;
		return false;
	}
	e->recover_at[at] = now;
	e->recover_at_next++;
	e->state = ENGINE_RECOVERING;
	e->recover_cause = error;
	e->recover_late = 0;
	e->recover_lost_ns = now;
	e->root_epoch++;
	WRITE_ONCE(e->mk.ready, false);
	e->mk.lost = true;
	if (e->mk.chain_seq != e->mk.chain_retired)
		poulsback_mk_chain_cancel_locked(&e->mk);
	engine_qos_idle(e);
	engine_hang_note_locked(e, error, ENGINE_HANG_RECOVERING);
	engine_retain_locked(e);
	engine_lose_slots_locked(e);
	queue_work(system_dfl_wq, &e->recover_work);
	return true;
}

static void engine_fault_take_locked(struct poulsback_engine *e);

/* A fault that no event told of, on a core whose BIF raises none. */
static bool engine_fault_silent_locked(const struct poulsback_engine *e)
{
	return !e->gpu->events2 && e->state == ENGINE_READY && !e->off &&
	       (readl(e->regs + REG_BIF_INT_STAT) & e->gpu->fault.requesters);
}

/* A GPU loss: recovered when it may be, else a HOLD. While a recovery is pending another report
 * only holds and fails again what is in the slots; during its reset and program a report from the
 * interrupt turns the recovery into a HOLD, any other is absorbed. */
static void engine_wedge_locked(struct poulsback_engine *e, int error)
{
	const bool silent = error != -EFAULT && engine_fault_silent_locked(e);

	if (silent) {
		/* the cause of whatever else was seen, and one that recovery covers */
		drm_err(e->dev, "GPU: a BIF fault without an event is behind error %d\n", error);
		engine_fault_take_locked(e);
		error = -EFAULT;
		e->recoverable = true;
	}
	if (e->state == ENGINE_RECOVERING) {
		engine_hang_latest_locked()->absorbed++;
		/* Only the interrupt reports the new core: a work item or a timeout reports the core the reset
		 * replaces. */
		if (e->recover_resetting && e->in_irq) {
			if (!e->recover_late)
				e->recover_late = error;
		} else if (e->recover_resetting) {
			e->recover_absorbed++;
		} else {
			e->recover_absorbed++;
			engine_retain_locked(e);
			engine_lose_slots_locked(e);
		}
		return;
	}
	if (!engine_recover_locked(e, error))
		engine_hold_all_locked(e, error);
	if (silent)
		e->recoverable = false;
}

/* The losses recovery covers: a job timeout (an MK abort and a 2D blit that never completes
 * included), a BIF fault, an out of memory the engine cannot split or that comes after the TA's end, a
 * scene that never ends. Any other goes to engine_wedge_locked, a HOLD. */
static void engine_lose_locked(struct poulsback_engine *e, int error)
{
	e->recoverable = true;
	engine_wedge_locked(e, error);
	e->recoverable = false;
}

/* Loses the engine for a fault that no event told of, if there is one. */
static bool engine_fault_silent_lose_locked(struct poulsback_engine *e)
{
	if (!engine_fault_silent_locked(e))
		return false;
	engine_fault_take_locked(e);
	engine_lose_locked(e, -EFAULT);
	return true;
}

/* JOB's start failed (ERROR) or found the engine lost. On a ready engine the job goes to its SLOT,
 * where the loss counts it; an occupied slot is an engine bug, and the loss takes the occupant
 * first. A job held already is not counted twice. */
static void engine_start_lost_locked(struct poulsback_engine *e, struct poulsback_job *job,
				     struct poulsback_job **slot, int error)
{
	if (e->state == ENGINE_READY && !WARN_ON(*slot)) {
		*slot = job;
		engine_wedge_locked(e, error);
		return;
	}
	if (e->state == ENGINE_READY)
		engine_wedge_locked(e, error);
	if (!job->held)
		engine_lose_job_locked(e, job);
}

static void engine_wedge(struct poulsback_engine *e, int error)
{
	unsigned long irq = poulsback_engine_irq_lock();
	engine_wedge_locked(e, error);
	poulsback_engine_irq_unlock(irq);
}

/* INVALDC with readback; never FLUSH on SGX535 core 1.2.1. */
static int engine_invaldc(void __iomem *regs)
{
	u32 base = readl(regs + REG_BIF_CTRL);
	writel(base | 8U, regs + REG_BIF_CTRL);
	wmb();
	writel(base & ~0xcU, regs + REG_BIF_CTRL);
	return readl(regs + REG_BIF_CTRL) == (base & ~0xcU) ? 0 : POULSBACK_ERRSITE(-EIO);
}

/* For callers whose READY check was in an earlier locked section: -EIO and BIF_CTRL unwritten after
 * a loss. */
static int engine_invaldc_ready(struct poulsback_engine *e)
{
	unsigned long irq = poulsback_engine_irq_lock();
	int ret = e->state == ENGINE_READY ? engine_invaldc(e->regs) : POULSBACK_ERRSITE(-EIO);
	poulsback_engine_irq_unlock(irq);
	return ret;
}

/* BANK0 for the jobs on the GPU, then INVALDC. A job due to start has not written its directory
 * slot yet and does not count. */
static void engine_route_locked(struct poulsback_engine *e)
{
	struct poulsback_overlap now = {
		/* a chained job may start its TA before its decision is seen */
		.ta = e->ta_job || (e->start_ta && e->start_ta->chain_id),
		.ready = e->ready3d[0] || e->start_raster,
		.raster = e->raster_job != NULL,
		.run2d = e->job2d != NULL,
	};
	writel(poulsback_overlap_bank0(&now), e->regs + REG_BIF_BANK0);
	if (engine_invaldc(e->regs))
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EIO));
}

/* Called after vm's PTEs are cleared and flushed, before their pages go. A job of vm on the GPU may
 * reach the VA through a BO it did not list, so the BIF must not keep the old translation. A
 * chained start_ta counts as on the GPU: the MK may start its TA at any time, and nothing routes
 * for it. A job armed behind it has the space of a job counted here, as chain2d has job2d's. Any
 * other job invalidates when it routes. */
int poulsback_engine_vm_unmapped(struct poulsback_vm *vm)
{
	struct poulsback_engine *e = READ_ONCE(engine);
	struct poulsback_job *on_gpu[5 + POULSBACK_OVERLAP_JOBS_3D];
	unsigned long irq;
	int ret = 0;
	u32 i;
	if (!e)
		return 0;
	irq = poulsback_engine_irq_lock();
	on_gpu[0] = e->ta_job;
	on_gpu[1] = e->start_raster;
	on_gpu[2] = e->raster_job;
	on_gpu[3] = e->job2d;
	on_gpu[4] = e->start_ta && e->start_ta->chain_id ? e->start_ta : NULL;
	memcpy(on_gpu + 5, e->ready3d, sizeof(e->ready3d));
	for (i = 0; e->state == ENGINE_READY && i < ARRAY_SIZE(on_gpu); i++) {
		if (!on_gpu[i] || on_gpu[i]->vm != vm)
			continue;
		ret = engine_invaldc(e->regs);
		if (ret)
			engine_wedge_locked(e, ret);
		break;
	}
	poulsback_engine_irq_unlock(irq);
	return ret;
}

/* Page I of the loaded free list's table. */
static struct page *engine_links_page(const struct poulsback_engine *e, u32 i)
{
	return e->links_vm && i < POULSBACK_VM_LINK_PAGES
		       ? poulsback_vm_links(e->links_vm)->pages[i]
		       : e->dpm[1][i];
}

/* Maps the loaded list's links in every directory, or, not SHOWN, the engine's pages. The caller
 * invalidates the BIF's translations before anything reads or writes there. */
static void engine_links_show_locked(struct poulsback_engine *e, bool shown)
{
	u32 *entries = page_address(e->tables[ENGINE_LINK_TABLE]);

	if (e->links_shown == shown)
		return;
	memcpy(entries, shown ? poulsback_vm_links(e->links_vm)->ptes : e->link_ptes,
	       sizeof(e->link_ptes));
	clflush_cache_range(entries, sizeof(e->link_ptes));
	e->links_shown = shown;
}

/* Whether JOB's TA may run beside OTHER's raster: the same directory, and another region-header
 * array than a job that holds a DPM context (a raster-only job holds none and reads its own
 * array). */
static bool engine_joins_job(const struct poulsback_job *job, const struct poulsback_job *other)
{
	return !other ||
	       (other->vm == job->vm && (other->raster_only || other->scene != job->scene ||
					 other->region_array != job->region_array));
}

/* Whether the first waiting 3D job's TA may run beside the rasters on the GPU and queued. drm_sched
 * does not order them: it waits only for a same-scheduler fence's scheduling, so a TA that may read
 * a raster's writes waits here. */
static bool engine_joins_locked(struct poulsback_engine *e)
{
	struct poulsback_job *head = e->wait3d[0];
	u32 i;
	if (!head)
		return true;
	/* ta_alone: a start beside a raster found the 3D's USSE busy past the drain's wait
	 * (engine_ta_defer_locked). */
	if ((head->ta_samples || head->ta_alone || e->links_vm != head->vm) &&
	    (e->start_raster || e->raster_job || e->ready3d[0]))
		return false;
	/* An OOM resume left ZLS in the reserve, or a scene in parts has moved a limit. A TA beside a raster
	 * would keep it, and its TE step's ZLS compare (engine_spm_te_step) would then fail; a TA that
	 * starts alone puts ZLS back. */
	if (e->zls_raised && (e->start_raster || e->raster_job || e->ready3d[0]))
		return false;
	/* An armed head starts from the MK, after the 3D completion it waits for. */
	if (head->chain_id || !engine_joins_job(head, e->start_raster) ||
	    !engine_joins_job(head, e->raster_job))
		return false;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->ready3d[i]; i++)
		if (!engine_joins_job(head, e->ready3d[i]))
			return false;
	return true;
}

/* The job on the 3D core or queued for it that holds a DPM context, or NULL. At most one beside a
 * starting TA: the overlap starts one only below two holders. */
static struct poulsback_job *engine_ctx_holder_locked(struct poulsback_engine *e)
{
	u32 i;
	if (e->raster_job && !e->raster_job->raster_only)
		return e->raster_job;
	if (e->start_raster && !e->start_raster->raster_only)
		return e->start_raster;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->ready3d[i]; i++)
		if (!e->ready3d[i]->raster_only)
			return e->ready3d[i];
	return NULL;
}

static bool engine_ro_beside_locked(struct poulsback_engine *e)
{
	u32 i;
	if ((e->raster_job && e->raster_job->raster_only) ||
	    (e->start_raster && e->start_raster->raster_only))
		return true;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->ready3d[i]; i++)
		if (e->ready3d[i]->raster_only)
			return true;
	return false;
}

/* The overlap's RO: bit i set for a raster-only wait3d[i]. */
static u32 engine_ro_locked(const struct poulsback_engine *e)
{
	u32 i, ro = 0;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->wait3d[i]; i++)
		ro |= (u32)e->wait3d[i]->raster_only << i;
	return ro;
}

static bool engine_raster_now_locked(struct poulsback_engine *e, bool ta_due);

/* Starts what an overlap event lets start. FITS false (the event does not fit the state) is an
 * engine bug: a HOLD. */
static void engine_apply_locked(struct poulsback_engine *e, bool fits,
				const struct poulsback_overlap_start *st)
{
	if (!fits) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	/* the caller's route may have lost the engine, and with it every slot */
	if (e->state != ENGINE_READY)
		return;
	/* the overlap's counts bound both arrays, so a failed move is an engine bug */
	for (u32 ro = 0; ro < st->ready_ro; ro++) {
		struct poulsback_job *head =
			engine_pop_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D);
		if (!head || !engine_push_job_locked(e->ready3d, POULSBACK_OVERLAP_JOBS_3D, head)) {
			if (head)
				engine_push_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D, head);
			engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
			return;
		}
	}
	if (st->raster) {
		e->start_raster = engine_pop_job_locked(e->ready3d, POULSBACK_OVERLAP_JOBS_3D);
		if (!engine_raster_now_locked(e, st->ta))
			queue_work(e->wq, &e->raster_work);
		if (e->state != ENGINE_READY)
			return;
	}
	if (st->ta) {
		e->start_ta = engine_pop_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D);
		queue_work(e->wq, &e->start_work);
	}
	if (st->twod) {
		e->start2d = engine_pop_job_locked(e->wait2d, POULSBACK_MK_BUF_SLOTS);
		queue_work(e->wq2d, &e->twod_work);
	}
	if (!st->raster && !st->ta && !st->twod && !e->ta_job && !e->ready3d[0] && !e->raster_job &&
	    !e->job2d && !e->wait3d[0] && !e->wait2d[0])
		engine_qos_idle(e);
}

static void engine_chain_take_locked(struct poulsback_engine *e,
				     struct poulsback_overlap_start *st);
static void engine_twod_arrive_locked(struct poulsback_engine *e);

static bool engine_ta_oom_now_locked(struct poulsback_engine *e, struct poulsback_job *job);

static void engine_add_ns(u64 *sum, u64 start)
{
	unsigned long irq = poulsback_engine_irq_lock();
	*sum += ktime_get_ns() - start;
	poulsback_engine_irq_unlock(irq);
}

static void engine_done3d_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	struct poulsback_overlap_start st;
	/* The signal lets scheduler cleanup free JOB: nothing reads it after. */
	bool raster_only = job->raster_only;
	bool fits;
	poulsback_transition(POULSBACK_TRANSITION_RASTER_END, job->serial, raster_only);
	e->raster_job = NULL;
	e->jobs++;
	e->raster_only_jobs += raster_only;
	/* an occlusion query's counts, before its fence and the next raster */
	for (u32 i = 0; i < 8; i++)
		if (job->query_mask >> i & 1u)
			poulsback_bo_write_u32(job->query, job->query_offset + 4u * i,
					       readl(e->regs + REG_ISP_VISTEST_CTRL + 4u + 4u * i));
	dma_fence_signal(job->done);
	if (e->oom_deferred && !raster_only) {
		e->oom_deferred = false;
		writel(DPM_OOM_RESTART, e->regs + REG_DPM_OUTOFMEM);
	}
	fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_DONE3D, engine_joins_locked(e),
				       engine_ro_locked(e), &st);
	/* Before the route: a chained TA the MK started keeps BANK0.TA at the jobs'. */
	if (fits)
		engine_chain_take_locked(e, &st);
	/* A start the overlap did not admit wedged: route nothing after the loss. */
	if (e->state != ENGINE_READY)
		return;
	engine_route_locked(e);
	engine_apply_locked(e, fits, &st);
	if (fits)
		engine_twod_arrive_locked(e);
	if (fits && e->oom_drain && !e->raster_job && !e->start_raster && !e->ready3d[0]) {
		struct poulsback_job *oom = e->oom_drain;
		e->oom_drain = NULL;
		if (e->ta_job == oom)
			engine_ta_oom_now_locked(e, oom);
	}
}

static void engine_done2d_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	struct poulsback_overlap_start st;
	bool fits;

	poulsback_transition(POULSBACK_TRANSITION_TWOD_END, job->serial, 0);
	e->twod_jobs++;
	dma_fence_signal(job->done);
	if (e->chain2d[0]) {
		e->job2d = engine_pop_job_locked(e->chain2d, POULSBACK_MK_BUF_SLOTS - 1U);
		e->job2d->run_start_ns = ktime_get_ns();
		poulsback_transition(POULSBACK_TRANSITION_TWOD_START, e->job2d->serial,
				     POULSBACK_TRANSITION_MK_CHAIN);
		return;
	}
	e->job2d = NULL;
	e->mk.twod_active = false;
	e->mk.twod_chain_ready = false;
	if (e->mk.twod_host_fallback) {
		e->mk.twod_host_fallback = false;
		writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
		poulsback_mk_set_twod_fallback_locked(&e->mk, false);
	}
	fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_DONE2D, engine_joins_locked(e),
				       engine_ro_locked(e), &st);
	engine_route_locked(e);
	engine_apply_locked(e, fits, &st);
	if (fits)
		engine_twod_arrive_locked(e);
}

/* Called when no 2D job waits or runs and no chained job is left. A 2D job that came while the
 * chain was armed waits without its arrival event, so that no TA it would exclude is armed after
 * it. */
static void engine_twod_arrive_locked(struct poulsback_engine *e)
{
	struct poulsback_overlap_start st;
	bool fits;
	if (e->state != ENGINE_READY || !e->wait2d[0] || e->ov.wait2d || e->ov.run2d ||
	    engine_chain_armed_locked(e))
		return;
	fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_ARRIVE2D, engine_joins_locked(e),
				       engine_ro_locked(e), &st);
	engine_apply_locked(e, fits, &st);
}

enum twod_state { TWOD_RUNNING, TWOD_BUSY_DONE, TWOD_FINISHED };

/* A count past the plan is an unknown outcome. */
static enum twod_state engine_twod_check_locked(struct poulsback_engine *e,
						struct poulsback_job *job)
{
	u32 status = readl(e->regs + REG_TWOD_BLIT_STATUS);
	u32 done = (status - job->start) & TWOD_COUNT;
	if (done > job->expected) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EIO));
		return TWOD_FINISHED;
	}
	if (done < job->expected)
		return TWOD_RUNNING;
	if (status & TWOD_BUSY)
		return TWOD_BUSY_DONE;
	engine_done2d_locked(e, job);
	return TWOD_FINISHED;
}

/* A protection fault (PF_N_RW clear) inside the MK's PDEs 0x380-0x381 in
 * directory 15 (poulsback_mk_layout.h): EDM protect refused a requester. A
 * page-walk fault in the same window is not one. */
static bool engine_mk_protect(const struct poulsback_engine *e)
{
	return e->gpu->fault.no_page && e->fault_stat && !(e->fault_stat & e->gpu->fault.no_page) &&
	       e->fault_addr - POULSBACK_MK_USE_VA < 2U * 4096U * 1024U;
}

/* Runs before the loss empties the slots: names the jobs on the GPU, the PDE and PTE that translate
 * the address in their spaces, and a 2D job's first command words. */

static void engine_fault_note(struct drm_device *dev, struct poulsback_engine *e)
{
	const char *roles[] = {"3D job in its TA pass, slot 0",
			       "3D job waiting for the raster, slot 0",
			       "3D job in its raster pass, slot 0", "2D job, slot 1"};
	struct poulsback_job *jobs[4] = {e->ta_job, e->ready3d[0], e->raster_job, e->job2d};
	const char *cause = engine_fault_cause(e->gpu, e->fault_stat);
	bool any = false;
	u32 i;
	if (poulsback_mk_ta_handed_off(&e->mk))
		roles[0] = roles[2];
	for (i = 0; i < ARRAY_SIZE(jobs); i++) {
		struct poulsback_job *job = jobs[i];
		u32 pde = 0, pte = 0;
		if (!job)
			continue;
		any = true;
		poulsback_vm_peek(job->vm, e->fault_addr, &pde, &pte);
		drm_err(dev,
			"BIF fault %08x at %08x (%s), %s, directory %08x, pde %08x pte %08x, "
			"words %u fed %u, bank0 %08x dpm %08x\n",
			e->fault_stat, e->fault_addr, cause, roles[i],
			poulsback_vm_directory(job->vm), pde, pte, job->count, job->fed,
			readl(e->regs + REG_BIF_BANK0), e->dpm_id);
		if (job->twod)
			print_hex_dump(KERN_ERR, "poulsback: BIF fault 2D words ",
				       DUMP_PREFIX_OFFSET, 32, 4, job->words,
				       min(job->count, 44U) * sizeof(u32), false);
	}
	if (!any)
		drm_err(dev, "BIF fault %08x at %08x (%s), no job\n", e->fault_stat, e->fault_addr,
			cause);
	for (i = 1; i < POULSBACK_OVERLAP_JOBS_3D && e->ready3d[i]; i++)
		;
	if (e->ready3d[0])
		drm_err(dev, "BIF fault: %u 3D jobs waiting for the raster (the first above)\n", i);
	if (engine_mk_protect(e))
		drm_err(dev, "BIF fault in the MK window (EDM protect), count %u\n",
			e->mk_protect_faults);
	for (i = 0; i < 3; i++)
		if (jobs[i])
			drm_err(dev, "BIF fault: %s job region array %u, DPM context %u\n",
				roles[i], jobs[i]->region_array, jobs[i]->dpm);
	drm_err(dev,
		"BIF fault: TE regions %08x, ISP regions %08x, DPM 0x700 %08x 0x724 %08x 0x72c %08x\n",
		readl(e->regs + 0x21c), readl(e->regs + 0x408),
		readl(e->regs + REG_DPM_FREE_STATUS1), readl(e->regs + REG_DPM_PAGE_STATUS),
		readl(e->regs + REG_DPM_GLOBAL_STATUS));
}

static void engine_fault_take_locked(struct poulsback_engine *e)
{
	e->fault_stat = readl(e->regs + REG_BIF_INT_STAT);
	e->fault_addr = readl(e->regs + REG_BIF_FAULT);
	e->faults++;
	if (engine_mk_protect(e))
		e->mk_protect_faults++;
	engine_fault_note(e->dev, e);
}

/* The TA's tail pointer cache written back before anything frees the scene's pages or another TA
 * runs. It writes through the TA requester, so while BANK0.TA points at the job's directory;
 * BANK0.TA stays there after the flush's event, as a write can still arrive (HW-ADDR-007). Written
 * under the IRQ lock where the TA's end is decided; the TA keeps its slot until engine_ta_end has
 * seen and acked the event. */
static void engine_ta_flush_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	writel(TPC_FLUSH, e->regs + REG_TE_TPCCONTROL);
	e->ta_ending = job;
}

static bool engine_tpc_flushed(const struct poulsback_engine *e, u32 unused)
{
	return readl(e->regs + REG_EVENT_STATUS) & EV_TPC_FLUSH;
}

/* Route E's TA end: the scene was rendered whole from the other context, so the job completes with
 * no raster of its own. */
static void engine_whole_done_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	e->spm_whole = 0;
	if (e->state == ENGINE_READY && e->start_raster == job) {
		e->start_raster = NULL;
		e->raster_job = job;
		e->dpm_id = (e->dpm_id & ~DPM_CONTEXT_DALLOC(1)) | DPM_CONTEXT_DALLOC(job->dpm);
		writel(e->dpm_id, e->regs + REG_DPM_CONTEXT_ID);
		engine_done3d_locked(e, job);
	} else if (e->state == ENGINE_READY) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
	}
}

/* The TA pass is over and its flush done; the job holds its DPM context until its raster ends. Not
 * inlined, so that a function trace marks the TA's end. */
static noinline void engine_ta_finished_locked(struct poulsback_engine *e,
					       struct poulsback_job *job)
{
	struct poulsback_overlap_start st;
	bool fits;
	e->ta_pages = readl(e->regs + REG_DPM_PAGE_STATUS) >> 16;
	e->ta_pages_max = max(e->ta_pages_max, e->ta_pages);
	engine_metrics_ta(e, job);
	engine_root_ta_end_locked(e, job);
	e->ta_job = NULL;
	if (!engine_push_job_locked(e->ready3d, POULSBACK_OVERLAP_JOBS_3D, job)) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_TA_FINISHED,
				       engine_joins_locked(e), engine_ro_locked(e), &st);
	engine_route_locked(e);
	engine_apply_locked(e, fits, &st);
}

static int engine_spm_lower(struct poulsback_engine *e);

/* After engine_ta_flush_locked: waits for the flush's event with no lock held, then ends JOB only
 * if the engine still runs it; a loss that came meanwhile leaves the event unacked. On a core that
 * raises the limit last a limit that the scene moved goes back first. WHOLE for route E: no raster
 * follows whose end would find a fault of the flush. */
static int engine_ta_end(struct poulsback_engine *e, struct poulsback_job *job, bool whole)
{
	unsigned long irq;
	if (!engine_poll(e, &e->tpc_wait, engine_tpc_flushed, 0, ENGINE_TPC_FLUSH_US))
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	if (e->zls_raised && e->gpu->programs->split_raises_last) {
		const int ret = engine_spm_lower(e);

		if (ret)
			return ret;
	}
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY && e->ta_ending == job && e->ta_job == job &&
	    !(whole && engine_fault_silent_lose_locked(e))) {
		e->ta_ending = NULL;
		writel(EV_TPC_FLUSH, e->regs + REG_HOST_CLEAR);
		if (job->partials && e->gpu->split_events2)
			writel(e->gpu->split_events2, e->regs + REG_HOST_CLEAR2);
		engine_ta_finished_locked(e, job);
		if (whole)
			engine_whole_done_locked(e, job);
	}
	poulsback_engine_irq_unlock(irq);
	return 0;
}

static void engine_ta_end_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, ta_end_work);
	unsigned long irq = poulsback_engine_irq_lock();
	struct poulsback_job *job = e->state == ENGINE_READY ? e->ta_ending : NULL;
	int ret;
	poulsback_engine_irq_unlock(irq);
	if (!job)
		return;
	ret = engine_ta_end(e, job, false);
	if (ret)
		engine_wedge(e, ret);
}

/* Partial renders (docs/internals/kernel/engine.md#out-of-memory). The interrupt records events and
 * moves the phase; oom_work, on the ordered queue, runs the register programs of
 * src/raster/sgx_spm.h with no raster running. The letters used below: T a TE step, A the
 * ABORTALL, M the page the MTE held when both requesters were denied, B the TA's DPM state into the
 * other context, C a partial render, D its end and the TA's restart, E the whole scene rendered at
 * a TA end after TE steps, F the scene's own raster after partial renders.
 *
 * Only the TA job's scene is split, alone on the GPU: no other job then holds a DPM context, so no
 * other scene's state is ever stored (EMGD's owner handoff cannot occur). */

#include "poulsback_scene.h"

#include <linux/highmem.h>

#define REG_DMS_VERTEX 0x1U
/* The ZLS threshold at a TA start (engine_zls_base; ENGINE_ZLS_BASE with TE steps), and the reserve's,
 * only for a job that cannot split. */
#define ENGINE_ZLS_BASE (ENGINE_DPM_PAGES - 477U)
#define ENGINE_ZLS_RESERVE (ENGINE_DPM_PAGES - 4U)
/* The renders of one job that may leave more than half of the pool in use. */
#define ENGINE_SPM_POOR_MAX 32U
/* The partial renders of one job, whose 2 s start again at each: a command stream that links back
 * into itself never ends. A part fills what the render before it gave back, so a scene of so many
 * parts has filled 32 GiB if each render empties the pool, and less if pages stay in use. */
#define ENGINE_SPM_PARTS_MAX 1024U
/* TE steps raise ZLS from the base by one page each, as EMGD; never past N - 2
 * (ours: EMGD's release words have no bound and would step beyond the pool).
 * N - 2 is the partial-render program's own checked
 * bound: its debug build faults a threshold above the pages less its 2-page
 * deadlock reserve while that reserve is unused, which it always is here (no
 * page is ever injected). */
#define ENGINE_ZLS_TE_CEILING (ENGINE_DPM_PAGES - 2U)
/* EMGD's microkernel timer aborts a TA idle for 10 ticks of its 1 kHz
 * timer with TE steps outstanding; ours, with no microkernel, is a delayed
 * work of the same span. */
#define ENGINE_IDLE_ABORT_MS 10U
/* The CSM flush's 17 words, in the scene's state-table page after the table. */
#define ENGINE_CSM_OFFSET 0x200U
#define ENGINE_ZLS_TE_STEPS (ENGINE_ZLS_TE_CEILING - ENGINE_ZLS_BASE)
static_assert((typeof(((struct poulsback_engine *)0)->spm_steps))ENGINE_ZLS_TE_STEPS ==
	      ENGINE_ZLS_TE_STEPS);

enum engine_spm {
	SPM_NONE,
	SPM_SETTLE,
	SPM_ABORTING,
	SPM_HANDOFF,
	SPM_RENDER,
	SPM_END,
	SPM_STEP,
	SPM_TA_END
};

static_assert(SGX_SPM_DEPTH == POULSBACK_REG_PLANE_DEPTH &&
	      SGX_SPM_STENCIL == POULSBACK_REG_PLANE_STENCIL);
static_assert((typeof(((struct poulsback_engine *)0)->spm_seen))EV_DONE == EV_DONE);

static u32 engine_zls_base(const struct poulsback_engine *e)
{
	return ENGINE_DPM_PAGES - e->gpu->dpm.reserve;
}

static bool engine_raster_end_locked(struct poulsback_engine *e);
static void engine_chain_cancel_locked(struct poulsback_engine *e);
/* HOST_ENABLE (0x130) and the MK's EVENT_PDS_ENABLE (0xa58) never own an event together: the side
 * that gives events up is written first. */
static void engine_spm_set_locked(struct poulsback_engine *e, enum engine_spm phase)
{
	bool was_spm = e->spm != SPM_NONE;
	bool now_spm = phase != SPM_NONE;

	if (now_spm && e->ta_job)
		e->ta_job->ta_split = true;
	if (now_spm && !was_spm && engine_chain_armed_locked(e))
		engine_chain_cancel_locked(e);
	e->spm = phase;
	if (!mk || !e->mk.ready || was_spm == now_spm)
		return;
	if (now_spm) {
		poulsback_mk_set_spm_locked(&e->mk, true);
		writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
	} else {
		writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
		poulsback_mk_set_spm_locked(&e->mk, false);
	}
}

/* A write on the DPM path of the work items, which polls outside the IRQ lock: only while the
 * engine is ready, so nothing is written after a loss that lands during a poll (-EIO). Bits outside
 * MASK keep their value. */
static int engine_dpm_write(struct poulsback_engine *e, u32 offset, u32 mask, u32 value)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY;
	if (ready)
		writel(mask == ~0U ? value : (readl(e->regs + offset) & ~mask) | value,
		       e->regs + offset);
	poulsback_engine_irq_unlock(irq);
	return ready ? 0 : POULSBACK_ERRSITE(-EIO);
}

static bool engine_action_waits(const struct sgx_engine_action *a)
{
	return a->kind == SGX_ENGINE_WAIT_SET || a->kind == SGX_ENGINE_WAIT_CLEAR;
}
/* An sgx_engine program outside a locked READY check: each run of writes and readbacks in one
 * IRQ-lock section, only while ready, the waits between them outside it (SPIN as
 * engine_actions_spin's). -EIO after a loss, nothing more written. */
static int engine_actions_ready_spin(struct poulsback_engine *e, const struct sgx_engine_action *a,
				     size_t n, u32 spin)
{
	while (n) {
		unsigned long irq;
		size_t k = 1;
		int ret;
		if (READ_ONCE(e->state) != ENGINE_READY)
			return POULSBACK_ERRSITE(-EIO);
		if (engine_action_waits(a)) {
			ret = engine_actions_spin(e->regs, a, 1, spin);
		} else {
			while (k < n && !engine_action_waits(&a[k]))
				k++;
			irq = poulsback_engine_irq_lock();
			ret = e->state == ENGINE_READY ? engine_actions(e->regs, a, k)
						       : POULSBACK_ERRSITE(-EIO);
			poulsback_engine_irq_unlock(irq);
		}
		if (ret)
			return ret;
		a += k;
		n -= k;
	}
	return 0;
}
static int engine_actions_ready(struct poulsback_engine *e, const struct sgx_engine_action *a,
				size_t n)
{
	return engine_actions_ready_spin(e, a, n, 0);
}

/* Pauses the vertex data master's allocations, then reads the free-list head until it stops moving;
 * still moving after 1 ms is an unknown state, not one to reload from. */
static int engine_dpm_pause(struct poulsback_engine *e)
{
	void __iomem *regs = e->regs;
	u32 a, b, i;
	int ret = engine_dpm_write(e, REG_DMS_CTRL, REG_DMS_VERTEX, REG_DMS_VERTEX);
	if (ret)
		return ret;
	a = readl(regs + REG_DPM_FREE_STATUS1);
	for (i = 0; i < 1000; i++) {
		udelay(1);
		b = readl(regs + REG_DPM_FREE_STATUS1);
		if (b == a)
			return 0;
		a = b;
	}
	return POULSBACK_ERRSITE(-ETIMEDOUT);
}

/* A DPM view's free-list registers: the TA's (0x61c, 0x648, 0x638; task 0x684, done
 * at EVENT_STATUS2 bit 0, acked with 1 as EMGD's free-list reload, never TRIG_TA)
 * and the 3D's (as EMGD's 3D pool load: 0x604, 0x64c, 0x660; task 0x680,
 * bit 1, acked with 2). The page
 * table and pool bases stay as programmed: the views share them. */
struct engine_dpm_view {
	u16 list, alloc, pages, task;
	u32 done, ack;
};
static const struct engine_dpm_view engine_dpm_ta = {
	REG_DPM_TA_FREE_LIST, REG_DPM_TA_ALLOC, REG_DPM_CONTEXT_PAGES, REG_DPM_TASK_TA_FREE, 1U, 1U,
};
static const struct engine_dpm_view engine_dpm_3d = {
	REG_DPM_3D_FREE_LIST,
	REG_DPM_3D_ALLOC,
	REG_DPM_3D_CONTEXT_PAGES,
	REG_DPM_TASK_3D_FREE,
	2U,
	2U,
};

static bool engine_status2_set(const struct poulsback_engine *e, u32 bits)
{
	return readl(e->regs + REG_EVENT_STATUS2) & bits;
}

/* Free-list reload into view v from head | tail << 16, the tail's prev and local | global << 16.
 * share: EMGD's TA and 3D pool loads write the pool sharing compare bits 0x664 last before the load
 * task, from their TA, 3D and host pools; its live reload does not write them. */
static int engine_dpm_load(struct poulsback_engine *e, const struct engine_dpm_view *v, u32 list,
			   u32 previous, u32 counts, bool share)
{
	void __iomem *regs = e->regs;
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY;
	if (ready) {
		writel(list, regs + v->list);
		writel(previous << 16, regs + v->alloc);
		writel(counts, regs + v->pages);
		if (share)
			writel(DPM_PB_SHARED_TA_3D, regs + REG_DPM_CONTEXT_PB_BASE);
		wmb();
		writel(1, regs + v->task);
	}
	poulsback_engine_irq_unlock(irq);
	if (!ready)
		return POULSBACK_ERRSITE(-EIO);
	if (!engine_poll(e, &e->dpm_wait, engine_status2_set, v->done, ENGINE_WAIT_US))
		return POULSBACK_ERRSITE(-ETIMEDOUT);
	return engine_dpm_write(e, REG_HOST_CLEAR2, ~0U, v->ack);
}

static int engine_dpm_reload(struct poulsback_engine *e)
{
	void __iomem *regs = e->regs;
	return engine_dpm_load(e, &engine_dpm_ta, readl(regs + REG_DPM_FREE_STATUS1),
			       readl(regs + REG_DPM_FREE_STATUS2) & 0xffffU,
			       (readl(regs + REG_DPM_PAGE_STATUS) >> 16) |
				       (readl(regs + REG_DPM_GLOBAL_STATUS) & 0xffff0000U),
			       false);
}

/* The TA job's scene does not fit. */
static void engine_oom_lose_locked(struct poulsback_engine *e)
{
	drm_err(e->dev,
		"GPU: a scene needs more than %u KiB of parameter memory: lost (%u of %u pages in use)\n",
		engine_zls_base(e) * 4U, readl(e->regs + REG_DPM_PAGE_STATUS) >> 16,
		ENGINE_DPM_PAGES);
	engine_lose_locked(e, POULSBACK_ERRSITE(-ENOSPC));
}

/* An out of memory of the TA job's scene that needs a split: for a job that has not what a split
 * needs it is a loss. */
static void engine_spm_oom_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (e->ready3d[0] || e->raster_job || e->start_raster) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	if (!job->splits) {
		engine_lose_locked(e, POULSBACK_ERRSITE(-ENOSPC));
		return;
	}
	engine_spm_set_locked(e, SPM_SETTLE);
	queue_work(e->wq, &e->oom_work);
}

/* The TA job ran out of memory with no raster running or queued (IRQ lock held): split at once as
 * EMGD, or, for a job that cannot split, resume once into the reserve if there is one above the
 * base. True for a split or a loss. */
static bool engine_ta_oom_now_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (!job->splits && engine_zls_base(e) >= ENGINE_ZLS_RESERVE) {
		engine_oom_lose_locked(e);
		return true;
	}
	if (job->oom_resumed || job->splits) {
		engine_spm_oom_locked(e, job);
		return true;
	}
	job->oom_resumed = true;
	queue_work(e->wq, &e->oom_work);
	return false;
}

/* The IRQ's events while a scene is split. An OOM still pending from before the abort or the TE
 * step is no news; one after it is a loss that recovery covers: whether such a scene raises it or only
 * runs into the job's timeout is chance, and the reset makes the lists of pages anew. The TA's end, or
 * an event of the render that comes twice, does not fit. Render events outside the render are
 * ignored. */
static void engine_spm_irq_locked(struct poulsback_engine *e, u32 status1)
{
	u32 bits = status1 & EV_DONE;
	if (status1 & EV_TA_FINISHED) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	if ((status1 & (EV_OOM_MT | EV_OOM_GBL)) && e->spm != SPM_SETTLE &&
	    e->spm != SPM_ABORTING && e->spm != SPM_STEP) {
		drm_err(e->dev,
			"GPU: the TA of a split scene ran out of memory after its end: lost\n");
		engine_lose_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	if (e->spm == SPM_ABORTING && (status1 & EV_TA_TERMINATE)) {
		engine_spm_set_locked(e, SPM_HANDOFF);
	} else if (e->spm == SPM_RENDER && bits) {
		if (bits & e->spm_seen) {
			engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
			return;
		}
		e->spm_seen |= bits;
		if (e->spm_seen != EV_DONE)
			return;
		if (!engine_raster_end_locked(e))
			return;
		e->spm_pages = readl(e->regs + REG_DPM_PAGE_STATUS) >> 16;
		engine_spm_set_locked(e, SPM_END);
	} else {
		return;
	}
	queue_work(e->wq, &e->oom_work);
}

static int engine_spm_render_build(struct poulsback_engine *e, struct poulsback_job *job, u32 kind)
{
	const struct sgx_spm_render render = {
		.kind = kind,
		.client = job->raster,
		.client_count = job->raster_client,
		.scene = &job->binding,
		.planes = job->planes,
		.done = job->partials,
		.continuation = job->continuation,
		.mask = {job->mask, job->mask_depth, job->mask_stencil},
	};
	return e->gpu->programs->split_render(&render, &e->spm_program) ? POULSBACK_ERRSITE(-EPROTO)
									: 0;
}

/* One host write action of a program, under engine_dpm_write's rule. A loss can follow
 * engine_spm_run_on's own check. The final raster's actions always come here, the other programs'
 * without the MK or after a stale mk.ready read. */
static int engine_spm_write(struct poulsback_engine *e, const struct sgx_engine_action *a)
{
	void __iomem *reg = e->regs + a->offset;
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY;
	if (ready) {
		if (a->kind == SGX_SPM_SET_BITS)
			writel(readl(reg) | a->value, reg);
		else if (a->kind == SGX_SPM_CLEAR_BITS)
			writel(readl(reg) & ~a->value, reg);
		else
			writel(a->value, reg);
	}
	poulsback_engine_irq_unlock(irq);
	return ready ? 0 : POULSBACK_ERRSITE(-EIO);
}

/* Without ON_MK or the MK, or for a PAUSE or RELOAD, the host runs the step; the other steps go to
 * the MK in segments. The host waits for each segment, so ON_MK only while the overlap keeps 2D jobs
 * off the GPU (a TA runs): the feed of a long one holds the MK for longer than that wait. */
static int engine_spm_run_on(struct poulsback_engine *e, bool on_mk)
{
	const struct sgx_spm_program *p = &e->spm_program;
	void __iomem *regs = e->regs;
	int ret = 0;
	u32 i = 0;
	while (!ret && i < p->count) {
		const struct sgx_engine_action *a = &p->actions[i];
		if (READ_ONCE(e->state) != ENGINE_READY)
			return -EIO;
		if (on_mk && e->mk.ready && a->kind != SGX_SPM_PAUSE && a->kind != SGX_SPM_RELOAD) {
			u32 end = i + 1U;
			while (end < p->count && end - i < POULSBACK_MK_ACT_MAX &&
			       p->actions[end].kind != SGX_SPM_PAUSE &&
			       p->actions[end].kind != SGX_SPM_RELOAD)
				end++;
			ret = poulsback_mk_exec_spm_segment(&e->mk, e->state == ENGINE_READY,
							    &p->actions[i], end - i);
			i = end;
			continue;
		}
		switch (a->kind) {
		case SGX_SPM_SET_BITS:
		case SGX_SPM_CLEAR_BITS:
		case SGX_ENGINE_WRITE:
			ret = engine_spm_write(e, a);
			break;
		case SGX_SPM_PAUSE:
			ret = engine_dpm_pause(e);
			break;
		case SGX_SPM_RELOAD:
			ret = engine_dpm_reload(e);
			break;
		default:
			ret = engine_actions(regs, a, 1);
		}
		i++;
	}
	return ret;
}

static int engine_spm_run(struct poulsback_engine *e)
{
	return engine_spm_run_on(e, true);
}

/* Moves to the phase the program's events expect; false after a loss or a phase change. */
static bool engine_spm_enter(struct poulsback_engine *e, enum engine_spm from, enum engine_spm to)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool ok = e->state == ENGINE_READY && e->spm == from;
	if (ok) {
		engine_spm_set_locked(e, to);
		e->spm_seen = 0;
	}
	poulsback_engine_irq_unlock(irq);
	return ok;
}

/* M, both requesters denied (docs/re/findings/partial-render.md). Then the TA free list's
 * head is the MTE's last page; a TE step follows. The page is
 * then found as the tail of one region in the scene's stored state (at the
 * TE's next OOM, else at the handoff), and the handoff moves it: the render
 * context gets the state without it, the TA's context the page alone in its
 * region, as the MTE still writes it. The host reads and edits the stored
 * state and the page table directly (EMGD's microkernel switches its own
 * bank to the TA's for that), each word flushed from the CPU's cache before
 * it is read or written and after it is written. */
static u32 *engine_mte_table(struct poulsback_job *job)
{
	struct poulsback_scene *scene = job->scene;
	if (!scene || !scene->count || poulsback_scene_state_table(scene) != job->state_table)
		return NULL;
	return page_address(scene->pages[scene->count - 1]);
}

static u32 *engine_mte_pt(struct poulsback_engine *e, u32 page)
{
	return (u32 *)page_address(engine_links_page(e, page / 1024U)) + page % 1024U;
}

static u32 engine_mem_read(u32 *p)
{
	clflush_cache_range(p, sizeof(*p));
	return READ_ONCE(*p);
}

/* The DPM page table's first two entries, the pool's last two and the two after the pool (outside
 * the free list's range). */
static const u32 engine_pt_probe[6] = {
	0U,
	1U,
	ENGINE_DPM_PAGES - 2U,
	ENGINE_DPM_PAGES - 1U,
	ENGINE_DPM_PAGES,
	ENGINE_DPM_PAGES + 1U,
};
static void engine_pt_read(struct poulsback_engine *e, u32 *out)
{
	unsigned int i;
	/* A failed bring-up keeps what it allocated: each page is checked. */
	for (i = 0; i < ARRAY_SIZE(engine_pt_probe); i++)
		out[i] = e->dpm[1] && e->dpm[1][engine_pt_probe[i] / 1024U]
				 ? engine_mem_read(engine_mte_pt(e, engine_pt_probe[i]))
				 : 0U;
}

static void engine_mem_write(u32 *p, u32 v)
{
	clflush_cache_range(p, sizeof(*p));
	WRITE_ONCE(*p, v);
	clflush_cache_range(p, sizeof(*p));
}

/* Edits of words the DPM or the SPM may read without a new kick (the free list's links, the scene's
 * stored state): in order, in one IRQ-lock section and only while ready. -EIO after a loss, nothing
 * stored. */
struct engine_word {
	u32 *p, v;
};
static int engine_mem_write_ready(struct poulsback_engine *e, const struct engine_word *w, u32 n)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY;
	u32 i;
	if (ready) {
		for (i = 0; i < n; i++)
			engine_mem_write(w[i].p, w[i].v);
		wmb();
	}
	poulsback_engine_irq_unlock(irq);
	return ready ? 0 : POULSBACK_ERRSITE(-EIO);
}

static u32 engine_mte_pt_read(void *ctx, u32 page)
{
	return engine_mem_read(engine_mte_pt(ctx, page));
}

/* One DPM state operation on the LS context. */
static int engine_spm_state(struct poulsback_engine *e, u32 op)
{
	if (sgx535_spm_state_build(op, &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	return engine_spm_run(e);
}

/* Stores the TA context's state in the scene's table and looks for the region whose tail is the
 * MTE's page. */
static int engine_mte_find(struct poulsback_engine *e, struct poulsback_job *job)
{
	u32 *table = engine_mte_table(job), words[2 * SGX_SPM_RGNS], id, i;
	int ret;
	if (!table)
		return POULSBACK_ERRSITE(-EPROTO);
	id = readl(e->regs + REG_DPM_CONTEXT_ID);
	/* LS must equal ALLOC, as every B leaves them; else the shadow is off */
	if ((id & 1U) != (id >> 2 & 1U))
		return POULSBACK_ERRSITE(-EPROTO);
	ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_STATE_TABLE, ~0U, job->state_table);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_STORE);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(words); i++)
		words[i] = engine_mem_read(&table[i]);
	e->mte_rgn = (u16)sgx535_spm_mte_rgn(words, e->mte_page);
	return 0;
}

/* Debug spm (0x80), reads only: each region's count and tail page in the state the partial render
 * loads, and that page's last four non-zero words. No termination check: a tail page holds the ends
 * of many tiles' streams, and its words can be an older stream's (pages are not cleared). BOTH and
 * IDLE are the route at the render's entry, which the not-found path rewrites. */
static void engine_spm_tails(struct poulsback_engine *e, struct poulsback_job *job, bool both,
			     bool idle)
{
	u32 *table = engine_mte_table(job), *page, w0, w1, tail, last, j, tw[4];
	unsigned int r, k;
	if (!table || !poulsback_debug_on(POULSBACK_DEBUG_SPM))
		return;
	drm_info(e->dev, "spm tails: partial %u steps %u requesting %x both %u idle %u\n",
		 job->partials, e->spm_steps, e->spm_requesting, both, idle);
	for (r = 0; r < SGX_SPM_RGNS; r++) {
		w0 = engine_mem_read(&table[2 * r]);
		w1 = engine_mem_read(&table[2 * r + 1]);
		tail = w1 & 0xffffU;
		if (!(w0 >> 16) || tail >= ENGINE_DPM_PAGES)
			continue;
		page = page_address(e->dpm[0][tail]);
		clflush_cache_range(page, PAGE_SIZE);
		for (last = 1024; last && !READ_ONCE(page[last - 1]); last--)
			;
		j = last > ARRAY_SIZE(tw) ? last - ARRAY_SIZE(tw) : 0;
		for (k = 0; k < ARRAY_SIZE(tw); k++)
			tw[k] = READ_ONCE(page[j + k]);
		drm_info(e->dev,
			 "spm tails: rgn %u count %u tail %04x words %u.. %08x %08x %08x %08x\n", r,
			 w0 >> 16, tail, j, tw[0], tw[1], tw[2], tw[3]);
	}
}

/* The page move after the handoff's head: the TA's state stored, the page unlinked, the rest loaded
 * into the other context and the page alone into the TA's. *FOUND false: the page is in no region
 * and nothing is moved (the caller goes on with engine_mte_none). */
static int engine_mte_move(struct poulsback_engine *e, struct poulsback_job *job, bool *found)
{
	u32 *table = engine_mte_table(job), rgn[2], page = e->mte_page, r = e->mte_rgn, id, n = 0;
	struct sgx535_spm_mte_unlink u;
	struct engine_word w[4];
	int ret;
	*found = false;
	if (!table || readl(e->regs + REG_DPM_TA_TABLE_BASE) != POULSBACK_VM_TABLE_VA)
		return POULSBACK_ERRSITE(-EPROTO);
	if (r >= SGX_SPM_RGNS || page >= ENGINE_DPM_PAGES)
		return 0;
	ret = engine_dpm_write(e, REG_DPM_PARTIAL_CONTEXT, ~0U, 0);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_STATE_TABLE, ~0U, job->state_table);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_STORE);
	if (ret)
		return ret;
	rgn[0] = engine_mem_read(&table[2 * r]);
	rgn[1] = engine_mem_read(&table[2 * r + 1]);
	if (!sgx535_spm_mte_reachable(rgn, page, ENGINE_DPM_PAGES, engine_mte_pt_read, e))
		return 0;
	*found = true;
	id = engine_mte_pt_read(e, page);
	if ((id >> 16 != SGX_SPM_NO_PAGE && id >> 16 >= ENGINE_DPM_PAGES) ||
	    ((id & 0xffffU) != SGX_SPM_NO_PAGE && (id & 0xffffU) >= ENGINE_DPM_PAGES))
		return POULSBACK_ERRSITE(-EPROTO);
	u.word = id;
	u.prev_word = id >> 16 < ENGINE_DPM_PAGES ? engine_mte_pt_read(e, id >> 16) : 0;
	u.next_word = (id & 0xffffU) < ENGINE_DPM_PAGES ? engine_mte_pt_read(e, id & 0xffffU) : 0;
	u.rgn[0] = rgn[0];
	u.rgn[1] = rgn[1];
	sgx535_spm_mte_unlink(&u);
	w[n++] = (struct engine_word){engine_mte_pt(e, page), u.word};
	if (id >> 16 != SGX_SPM_NO_PAGE)
		w[n++] = (struct engine_word){engine_mte_pt(e, id >> 16), u.prev_word};
	w[n++] = (struct engine_word){&table[2 * r], u.rgn[0]};
	if ((id & 0xffffU) != SGX_SPM_NO_PAGE)
		w[n++] = (struct engine_word){engine_mte_pt(e, id & 0xffffU), u.next_word};
	else
		w[n++] = (struct engine_word){&table[2 * r + 1], u.rgn[1]};
	ret = engine_mem_write_ready(e, w, n);
	if (ret)
		return ret;
	/* the table holds the render's state only until the TA's replaces it below */
	engine_spm_tails(e, job, true, e->spm_idle);
	id = readl(e->regs + REG_DPM_CONTEXT_ID);
	ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id ^ 1U);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_LOAD);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id);
	if (ret)
		return ret;
	if (!readl(e->regs + REG_DPM_PARTIAL_CONTEXT)) {
		ret = engine_spm_state(e, SGX_SPM_STATE_CLEAR);
		if (!ret)
			ret = engine_spm_state(e, SGX_SPM_STATE_STORE);
		if (ret)
			return ret;
	}
	w[0] = (struct engine_word){&table[2 * r], page | 1U << 16};
	w[1] = (struct engine_word){&table[2 * r + 1], page};
	ret = engine_mem_write_ready(e, w, 2);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_LOAD);
	return ret ? ret : engine_dpm_write(e, REG_DPM_PARTIAL_CONTEXT, ~0U, 0);
}

/* The handoff's last steps after the store (the find's or the move's) when the page is in no
 * region: clear c, load !c. */
static int engine_mte_none(struct poulsback_engine *e)
{
	u32 id = readl(e->regs + REG_DPM_CONTEXT_ID);
	int ret = engine_spm_state(e, SGX_SPM_STATE_CLEAR);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id ^ 1U);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_LOAD);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id);
	return ret ? ret : engine_dpm_write(e, REG_DPM_PARTIAL_CONTEXT, ~0U, 0);
}

/* The idle abort (EMGD's microkernel timer): TE steps outstanding (spm_steps;
 * zls_raised also marks the reserve resume), no abort, no OOM or TA end
 * pending: ABORTALL alone, as EMGD's timer writes it; TA_TERMINATE then takes
 * B and C. */
static void engine_idle_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, idle_work.work);
	unsigned long irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY && e->spm == SPM_NONE && e->spm_steps && e->ta_job &&
	    !(readl(e->regs + REG_EVENT_STATUS) & (EV_OOM_MT | EV_OOM_GBL | EV_TA_FINISHED))) {
		writel(DPM_OOM_ABORTALL, e->regs + REG_DPM_OUTOFMEM);
		engine_spm_set_locked(e, SPM_ABORTING);
		e->spm_seen = 0;
		e->spm_idle = true;
		e->idles++;
	}
	poulsback_engine_irq_unlock(irq);
}

/* The deferred search: the CSM flushed to
 * the scene page, its first valid entry. The words are cleared first (ours). */
static int engine_csm_find(struct poulsback_engine *e, struct poulsback_job *job, u32 *rgn,
			   u32 *page)
{
	u32 *table = engine_mte_table(job), csm[SGX_SPM_RGNS], i;
	struct engine_word w[SGX_SPM_RGNS];
	int ret;
	if (!table ||
	    sgx535_spm_csm_flush_build(job->state_table + ENGINE_CSM_OFFSET, &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	for (i = 0; i < SGX_SPM_RGNS; i++)
		w[i] = (struct engine_word){&table[ENGINE_CSM_OFFSET / 4U + i], 0};
	ret = engine_mem_write_ready(e, w, SGX_SPM_RGNS);
	if (!ret)
		ret = engine_spm_run(e);
	if (ret)
		return ret;
	for (i = 0; i < SGX_SPM_RGNS; i++)
		csm[i] = engine_mem_read(&table[ENGINE_CSM_OFFSET / 4U + i]);
	*rgn = sgx535_spm_csm_find(csm, page);
	return 0;
}

/* The reissue, allocations paused: the TA's stored
 * state; the page already in region rgn's list leaves everything as it is; else, in
 * EMGD's order: the free list and counts read, the page
 * out of the free list, that list loaded into the TA's view (local pages + 1,
 * global + 1 for the global list, the pool sharing bits before the
 * task), the same list, prev and counts loaded into the 3D's view (which EMGD
 * does when the 3D's pool differs from the host's: always here, no
 * host pool), the page onto the region's end, then the state loaded. Without the 3D's
 * load, a moved page that was the list's tail stays the 3D's tail and the render's
 * frees are appended behind it, cutting the TA's chain. EMGD also reenables the
 * 3D's pixel tasks after it (DMS_CTRL bit 1); ours keeps its 3D idle as it is
 * (no render runs during the reissue). */
static int engine_mte_reissue(struct poulsback_engine *e, struct poulsback_job *job, u32 rgn,
			      u32 page, bool *moved)
{
	u32 *table = engine_mte_table(job), id, at, i, prev, next, fl, tail, count, list, counts;
	struct sgx535_spm_reissue r = {.page = page};
	struct engine_word w[4];
	u32 n = 0;
	int ret;
	*moved = false;
	if (!table || rgn >= SGX_SPM_RGNS || page >= ENGINE_DPM_PAGES)
		return POULSBACK_ERRSITE(-EPROTO);
	id = readl(e->regs + REG_DPM_CONTEXT_ID);
	ret = engine_dpm_write(e, REG_DPM_PARTIAL_CONTEXT, ~0U, 0);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, (id & ~1U) | (id >> 2 & 1U));
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_STATE_TABLE, ~0U, job->state_table);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_STORE);
	if (ret)
		return ret;
	r.rgn[0] = engine_mem_read(&table[2 * rgn]);
	r.rgn[1] = engine_mem_read(&table[2 * rgn + 1]);
	count = r.rgn[0] >> 16;
	tail = r.rgn[1] & 0xffffU;
	for (i = 0, at = r.rgn[0] & 0xffffU; i < count && at < ENGINE_DPM_PAGES; i++) {
		if (at == page)
			return engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id);
		at = engine_mte_pt_read(e, at) & 0xffffU;
	}
	r.word = engine_mte_pt_read(e, page);
	prev = r.word >> 16;
	next = r.word & 0xffffU;
	if ((prev != SGX_SPM_NO_PAGE && prev >= ENGINE_DPM_PAGES) ||
	    (next != SGX_SPM_NO_PAGE && next >= ENGINE_DPM_PAGES) ||
	    (prev == SGX_SPM_NO_PAGE && next == SGX_SPM_NO_PAGE))
		return POULSBACK_ERRSITE(-EPROTO);
	fl = readl(e->regs + REG_DPM_FREE_STATUS1);
	r.head = fl & 0xffffU;
	r.tail = fl >> 16;
	r.previous = readl(e->regs + REG_DPM_FREE_STATUS2) & 0xffffU;
	counts = ((readl(e->regs + REG_DPM_PAGE_STATUS) >> 16) + 1U) |
		 ((readl(e->regs + REG_DPM_GLOBAL_STATUS) & 0xffff0000U) +
		  (rgn == SGX_SPM_RGNS - 1U ? 1U << 16 : 0U));
	if (prev != SGX_SPM_NO_PAGE)
		r.prev_word = engine_mte_pt_read(e, prev);
	if (next != SGX_SPM_NO_PAGE)
		r.next_word = engine_mte_pt_read(e, next);
	if (count && tail >= ENGINE_DPM_PAGES)
		return POULSBACK_ERRSITE(-EPROTO);
	if (count)
		r.tail_word = engine_mte_pt_read(e, tail);
	sgx535_spm_reissue(&r);
	if (prev != SGX_SPM_NO_PAGE)
		w[n++] = (struct engine_word){engine_mte_pt(e, prev), r.prev_word};
	if (next != SGX_SPM_NO_PAGE)
		w[n++] = (struct engine_word){engine_mte_pt(e, next), r.next_word};
	list = r.head | r.tail << 16;
	ret = engine_mem_write_ready(e, w, n);
	if (!ret)
		ret = engine_dpm_load(e, &engine_dpm_ta, list, r.previous, counts, true);
	if (!ret)
		ret = engine_dpm_load(e, &engine_dpm_3d, list, r.previous, counts, true);
	if (ret)
		return ret;
	n = 0;
	if (count)
		w[n++] = (struct engine_word){engine_mte_pt(e, tail), r.tail_word};
	w[n++] = (struct engine_word){engine_mte_pt(e, page), r.word};
	w[n++] = (struct engine_word){&table[2 * rgn], r.rgn[0]};
	w[n++] = (struct engine_word){&table[2 * rgn + 1], r.rgn[1]};
	ret = engine_mem_write_ready(e, w, n);
	if (!ret)
		ret = engine_spm_state(e, SGX_SPM_STATE_LOAD);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_CONTEXT_ID, ~0U, id);
	if (ret)
		return ret;
	*moved = true;
	return 0;
}

/* At the OOM the armed threshold raised: the CSM search, the reissue when it found a page, ZLS
 * back, RESTART. */
static int engine_spm_find(struct poulsback_engine *e, struct poulsback_job *job)
{
	u32 rgn, page = SGX_SPM_NO_PAGE;
	unsigned long irq;
	bool moved = false;
	int ret;
	e->mte_find = false;
	ret = engine_csm_find(e, job, &rgn, &page);
	if (!ret)
		ret = engine_dpm_pause(e);
	if (!ret && rgn != SGX_SPM_NO_PAGE)
		ret = engine_mte_reissue(e, job, rgn, page, &moved);
	if (!ret) {
		ret = engine_dpm_write(e, REG_DPM_ZLS_THRESHOLD, ~0U, e->zls_saved);
		if (!ret)
			ret = engine_dpm_reload(e);
	}
	if (ret)
		return ret;
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY && e->spm == SPM_SETTLE) {
		engine_spm_set_locked(e, SPM_NONE);
		e->finds++;
		e->reissues += moved;
		writel(readl(e->regs + REG_DMS_CTRL) & ~REG_DMS_VERTEX, e->regs + REG_DMS_CTRL);
		writel(DPM_OOM_RESTART, e->regs + REG_DPM_OUTOFMEM);
	}
	poulsback_engine_irq_unlock(irq);
	return 0;
}

static int engine_zls(struct poulsback_engine *e, u32 zls);

/* A split's TA end after its program. PHASE is the one to leave: SPM_TA_END after the search's end,
 * SPM_END after route E's render. */
static int engine_spm_ta_end(struct poulsback_engine *e, struct poulsback_job *job,
			     enum engine_spm phase)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY && e->spm == phase && e->ta_job == job;
	if (ready) {
		engine_spm_set_locked(e, SPM_NONE);
		if (phase == SPM_END)
			e->wholes++;
		else
			e->mte_find = false;
		engine_ta_flush_locked(e, job);
	}
	poulsback_engine_irq_unlock(irq);
	return ready ? engine_ta_end(e, job, phase == SPM_END) : 0;
}

/* The TA finished with the deferred search pending (as EMGD:
 * FIND_MTE_PAGE cleared, pause, the saved threshold, reload): no out of memory
 * came to run it, so ZLS is restored from 0 here and the next scene starts at
 * the base; then the TA's ordinary end. No raster runs during a split. */
static int engine_spm_find_end(struct poulsback_engine *e, struct poulsback_job *job)
{
	int ret = engine_zls(e, e->zls_saved);
	return ret ? ret : engine_spm_ta_end(e, job, SPM_TA_END);
}

/* The program that moves a limit, then the TA goes on. STEPS: 1 for a raise, 0 where the global
 * list's limit goes down. */
static int engine_spm_step(struct poulsback_engine *e, u32 steps)
{
	unsigned long irq;
	int ret;

	if (!engine_spm_enter(e, SPM_SETTLE, SPM_STEP))
		return 0;
	ret = engine_spm_run(e);
	if (ret)
		return ret;
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY && e->spm == SPM_STEP) {
		engine_spm_set_locked(e, SPM_NONE);
		e->spm_steps += steps;
		e->te_steps += steps;
		e->zls_raised = true;
		writel(DPM_OOM_RESTART, e->regs + REG_DPM_OUTOFMEM);
		if (!e->gpu->programs->split_raises_last)
			mod_delayed_work(e->wq, &e->idle_work,
					 msecs_to_jiffies(ENGINE_IDLE_ABORT_MS));
	}
	poulsback_engine_irq_unlock(irq);
	return 0;
}

/* T, one TE step: the scene is not aborted. RESTART is written under the IRQ lock once the phase is
 * NONE again, so that the next out of memory starts a new settle. The vertex data master stays
 * paused, as in EMGD, whose step never restarts it: the TA finishes only work already issued, then
 * raises its own next event (an out of memory: MTE -> A, TE -> the next step; TA finished -> E) or
 * idles, and the idle abort (armed at each step: 10 ms with no out of memory or TA finished pending) ends
 * the steps. D's state-free steps, route E's start and the deferred search resume the master.
 * Resumed at each step, it let the MTE feed the TE until the ABORTALL that followed left macrotile
 * streams unterminated, and the ISP read vertex data as a stream link.
 *
 * Steps start at N - 477 + k as EMGD's. */
static int engine_spm_te_step(struct poulsback_engine *e, struct poulsback_job *job)
{
	u32 zls = ENGINE_ZLS_BASE + e->spm_steps;
	int ret;
	if (readl(e->regs + REG_DPM_ZLS_THRESHOLD) != zls)
		return POULSBACK_ERRSITE(-EPROTO);
	if ((e->spm_requesting & 3U) == 3U) {
		/* both denied: the free list's head, region unknown */
		e->mte_page = (u16)(readl(e->regs + REG_DPM_FREE_STATUS1) & 0xffffU);
		e->mte_rgn = SGX_SPM_NO_PAGE;
		e->mte_both = true;
		e->boths++;
	} else if (e->mte_both && e->mte_rgn == SGX_SPM_NO_PAGE) {
		ret = engine_dpm_write(e, 0xc74, 0x200U, 0);
		if (!ret)
			ret = engine_mte_find(e, job);
		if (ret)
			return ret;
	}
	if (sgx535_spm_te_step_build(zls, ENGINE_ZLS_TE_CEILING, &e->spm_program))
		return POULSBACK_ERRSITE(-ENOSPC);
	return engine_spm_step(e, 1);
}

/* The TA finished (lock held). After TE steps since the last render EMGD
 * renders the whole scene from the other context (route E: the handoff and
 * the state-free end); with the deferred
 * search still pending (ZLS 0, no out of memory since) it drops the search
 * and restores ZLS first, engine_spm_find_end.
 * Either way the job keeps the TA slot until the work ends; false then. */
static bool engine_spm_finish_fits_locked(struct poulsback_engine *e)
{
	if (!e->spm_steps && !e->mte_find)
		return true;
	engine_spm_set_locked(e, SPM_TA_END);
	queue_work(e->wq, &e->oom_work);
	return false;
}

/* The limit up for the rest of the scene: the last render freed fewer than two pages. */
static int engine_spm_raise(struct poulsback_engine *e)
{
	if (sgx545_spm_raise_build(engine_zls_base(e), &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	return engine_spm_step(e, 1);
}

/* Before a split where the vertex unit alone asks for a page. Ended at that stop, the TA kept a page for
 * one macrotile, and the next part's raster stopped in another; ended at a stop for the global list, it
 * kept one for each of the two. Why is not known: no page is handed out between the two stops, and the
 * vertex unit still asks at the second. So the global list's limit goes down to what the list holds, and
 * the TA goes on until it stops for that list. At that second stop, whichever unit's it is, the limit
 * comes back. */
static int engine_spm_global(struct poulsback_engine *e, struct poulsback_job *job)
{
	const u32 limit = job->global_limit;

	if (sgx545_spm_global_build(limit ? limit
					  : readl(e->regs + REG_DPM_GLOBAL_STATUS) >> 16 | 0x10000U,
				    !limit, &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	if (limit) {
		job->global_limit = 0;
		e->zls_raised = e->spm_steps;
		return engine_spm_run(e);
	}
	job->global_limit = readl(e->regs + REG_DPM_GLOBAL_LIST);
	e->globals++;
	return engine_spm_step(e, 0);
}

/* A scene that ended with a limit moved: both back, once the flush of its end is acknowledged. */
static int engine_spm_lower(struct poulsback_engine *e)
{
	int ret = engine_dpm_write(e, REG_HOST_CLEAR, ~0U, EV_TPC_FLUSH);

	if (ret)
		return ret;
	if (sgx545_spm_lower_build(engine_zls_base(e), &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	ret = engine_spm_run(e);
	if (!ret)
		e->zls_raised = false;
	return ret;
}

/* A: ABORTALL unless the limit is to go up first: when the TE asks and a step is left, or, on a core
 * that raises it last, after a render that freed too little; or unless the global list is to run out
 * first. */
static int engine_spm_abort(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (e->gpu->programs->split_raises_last) {
		e->spm_requesting = readl(e->regs + REG_DPM_REQUESTING);
		e->spm_before = readl(e->regs + REG_DPM_PAGE_STATUS) >> 16;
		if (job->split_little && !e->spm_steps)
			return engine_spm_raise(e);
	} else {
		usleep_range(100, 200);
		e->spm_requesting = readl(e->regs + REG_DPM_REQUESTING);
		/* At the step ceiling the TE is not stepped: A renders, where EMGD (no bound)
		 * would loop until its idle abort does (ours). */
		if ((e->spm_requesting & 1U) &&
		    ENGINE_ZLS_BASE + e->spm_steps + 1U <= ENGINE_ZLS_TE_CEILING)
			return engine_spm_te_step(e, job);
	}
	if (e->gpu->programs->split_global_first &&
	    (job->global_limit || !(e->spm_requesting & 1U))) {
		const int ret = engine_spm_global(e, job);

		if (ret || job->global_limit)
			return ret;
	}
	if (sgx_spm_abort_build(&e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	if (!engine_spm_enter(e, SPM_SETTLE, SPM_ABORTING))
		return 0;
	return engine_spm_run(e);
}

/* C, or route E's render, from the other context. */
static int engine_spm_kick(struct poulsback_engine *e, struct poulsback_job *job, u32 kind,
			   enum engine_spm from)
{
	unsigned long irq = poulsback_engine_irq_lock();
	int ret;
	e->dpm_id = SGX_SPM_HANDOFF_DPM_ID(e->dpm_id, job->dpm);
	poulsback_engine_irq_unlock(irq);
	ret = engine_spm_render_build(e, job, kind);
	if (ret)
		return ret;
	if (!engine_spm_enter(e, from, SPM_RENDER))
		return 0;
	/* under the IRQ lock: an unmap's pulse beside it would make one readback see the other's bit 3 */
	ret = engine_invaldc_ready(e);
	/* No ISP reset before a partial or whole render: the handoff runs straight
	 * into the render's registers (EMGD's handoff has no SOFT_RESET write). */
	/* the occlusion counters count from the scene's first render */
	if (!ret && job->query_mask && !job->partials)
		ret = engine_dpm_write(e, REG_ISP_VISTEST_CTRL, ~0U, job->query_mask);
	return ret ? ret : engine_spm_run(e);
}

/* B, then C. After both were denied (M) the handoff's last steps are the page move instead. */
static int engine_spm_render(struct poulsback_engine *e, struct poulsback_job *job)
{
	bool both = e->mte_both, idle = e->spm_idle, found = false;
	int ret;
	if (e->mte_both ? sgx535_spm_handoff_head_build(e->dpm_id, job->dpm, job->state_table,
							&e->spm_program)
			: e->gpu->programs->split_handoff(e->dpm_id, job->dpm, job->state_table, 1,
							  &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	ret = engine_spm_run(e);
	if (!ret && e->mte_both && e->mte_rgn == SGX_SPM_NO_PAGE)
		ret = engine_mte_find(e, job);
	if (!ret && e->mte_both) {
		ret = engine_mte_move(e, job, &found);
		/* Not in a region: the page is hidden in the free list (as EMGD),
		 * so the handoff's last steps run without the move and the render's end
		 * arms the deferred search. */
		if (!ret && !found) {
			e->mte_both = false;
			e->spm_idle = true;
			ret = engine_mte_none(e);
		} else if (!ret) {
			e->moves++;
		}
	}
	if (ret)
		return ret;
	if (!found) /* a move printed its own, before the TA's state replaced it */
		engine_spm_tails(e, job, both, idle);
	return engine_spm_kick(e, job, SGX_SPM_RENDER_PARTIAL, SPM_HANDOFF);
}

/* Route E's start (with STATE_FREE_ABORT): ZLS back to its base with every data master on (on a core
 * that raises the limit last, only after the flush of the scene's end), the both-denied record dropped
 * (E's handoff never moves a page), B without PARTIAL_RENDER, then the whole scene's render. No TPC
 * flush before it: EMGD flushes only in its TA-finished tail, after the state-free end. */
static int engine_spm_whole(struct poulsback_engine *e, struct poulsback_job *job)
{
	unsigned long irq;
	int ret;
	bool raised = e->gpu->programs->split_raises_last;

	if (!raised) {
		if (readl(e->regs + REG_DPM_ZLS_THRESHOLD) != ENGINE_ZLS_BASE + e->spm_steps)
			return POULSBACK_ERRSITE(-EPROTO);
		if (sgx535_spm_ta_end_build(e->spm_steps, ENGINE_ZLS_BASE, &e->spm_program))
			return POULSBACK_ERRSITE(-EPROTO);
		ret = engine_spm_run(e);
		if (ret)
			return ret;
	}
	irq = poulsback_engine_irq_lock();
	e->spm_steps = 0;
	e->zls_raised = raised;
	e->mte_both = false;
	e->spm_whole = 1;
	poulsback_engine_irq_unlock(irq);
	cancel_delayed_work(&e->idle_work);
	if (e->gpu->programs->split_handoff(e->dpm_id, job->dpm, job->state_table, 0,
					    &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	ret = engine_spm_run(e);
	return ret ? ret : engine_spm_kick(e, job, SGX_SPM_RENDER_WHOLE, SPM_TA_END);
}

/* Route E's end (state-free: the TA's state,
 * control and OTPM cleared), then EMGD's TA-finished tail as ours: the TA's
 * end (TPC flush, the overlap's TA finished) and at once the job's raster start and
 * end with no raster, as EMGD's 3D kick of a dummy-processed scene: the
 * occlusion counts, the fence. */
static int engine_spm_whole_end(struct poulsback_engine *e, struct poulsback_job *job)
{
	int ret;
	if (sgx_spm_end_build(SGX_SPM_END_WHOLE, 0, engine_zls_base(e), job->te_psg,
			      &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	ret = engine_spm_run(e);
	return ret ? ret : engine_spm_ta_end(e, job, SPM_END);
}

/* Whether JOB's render freed enough, on a core that raises the limit last: two pages, by which the
 * TA gets on; the first time that it did not, the next out of memory raises the limit. A scene that
 * stands still, or that gets on in small steps for too long, is lost: false. */
static bool engine_spm_freed(struct poulsback_engine *e, struct poulsback_job *job)
{
	const bool little = e->spm_pages + 2U > e->spm_before;
	unsigned long irq;

	job->split_poor += e->spm_pages > ENGINE_DPM_PAGES / 2U;
	if ((!little || !e->spm_steps) && job->split_poor <= ENGINE_SPM_POOR_MAX) {
		job->split_little = little;
		return true;
	}
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY)
		engine_oom_lose_locked(e);
	poulsback_engine_irq_unlock(irq);
	return false;
}

/* D: ZLS back to its base after TE steps, a control clear, RESTART. After route E's render: its
 * state-free end. */
static int engine_spm_end(struct poulsback_engine *e, struct poulsback_job *job)
{
	unsigned long irq;
	/* The deferred search (as EMGD): an idle abort without both denied leaves the MTE's page hidden in
	 * the free list: the search runs at the next OOM. */
	bool stays = e->gpu->programs->split_raises_last;
	bool steps = e->zls_raised && !stays, find = e->spm_idle && !e->mte_both;
	int ret;
	if (e->spm_whole)
		return engine_spm_whole_end(e, job);
	if (job->partials == ENGINE_SPM_PARTS_MAX) {
		irq = poulsback_engine_irq_lock();
		if (e->state == ENGINE_READY) {
			drm_err(e->dev, "GPU: a scene goes on after %u partial renders: lost\n",
				job->partials);
			engine_lose_locked(e, POULSBACK_ERRSITE(-ETIMEDOUT));
		}
		poulsback_engine_irq_unlock(irq);
		return 0;
	}
	if (stays && !engine_spm_freed(e, job))
		return 0;
	/* The render freed too little for the TA to go on below the base. */
	if (!stays && e->spm_pages >= ENGINE_ZLS_BASE)
		return POULSBACK_ERRSITE(-ENOSPC);
	if (sgx_spm_end_build(find ? SGX_SPM_END_PARTIAL : SGX_SPM_END_RESTART, steps,
			      engine_zls_base(e), job->te_psg, &e->spm_program))
		return POULSBACK_ERRSITE(-EPROTO);
	irq = poulsback_engine_irq_lock();
	if (e->state != ENGINE_READY || e->spm != SPM_END) {
		poulsback_engine_irq_unlock(irq);
		return 0;
	}
	engine_spm_set_locked(e, SPM_NONE);
	e->partials++;
	job->partials++;
	e->nostore_partials += job->planes && job->nostore;
	/* without the scratch the renders after this one draw outside the cut */
	if (job->mask_cut) {
		e->mask_partials++;
		e->mask_noscratch += !job->mask && !e->gpu->programs->split_keeps_mask;
	}
	job->oom_resumed = false;
	job->due_ns = 0;
	job->irqs_missed = 0;
	if (!stays) {
		e->zls_raised = false;
		e->spm_steps = 0;
	}
	e->spm_idle = false;
	e->mte_find = find;
	/* Ours: EMGD's release keeps both-denied set until an idle abort, so a
	 * later handoff would move the stale page again. */
	e->mte_both = false;
	poulsback_engine_irq_unlock(irq);
	cancel_delayed_work(&e->idle_work);
	/* The job's 2 s timeout counts again from this render's end: each fill and render has 2 s. */
	drm_sched_resume_timeout(&e->sched, e->sched.timeout);
	ret = engine_spm_run(e);
	if (ret || !find)
		return ret;
	/* ZLS threshold 0: the MTE's next allocation raises an OOM, whose handling runs the search */
	e->zls_saved = (u16)readl(e->regs + REG_DPM_ZLS_THRESHOLD);
	ret = engine_dpm_write(e, REG_DPM_ZLS_THRESHOLD, ~0U, 0);
	if (!ret)
		ret = engine_dpm_reload(e);
	if (!ret)
		(void)engine_dpm_write(e, REG_DPM_OUTOFMEM, ~0U, DPM_OOM_RESTART);
	return ret;
}

/* oom_work's split steps; false: no split in progress. True after a loss, so that no reserve resume
 * is written. */
static bool engine_spm_work(struct poulsback_engine *e)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool ready = e->state == ENGINE_READY;
	enum engine_spm phase = ready ? e->spm : SPM_NONE;
	struct poulsback_job *job = e->ta_job;
	int ret = 0;
	poulsback_engine_irq_unlock(irq);
	if (!ready)
		return true;
	if (phase == SPM_NONE)
		return false;
	if (!job)
		ret = POULSBACK_ERRSITE(-EPROTO);
	else if (phase == SPM_SETTLE)
		ret = e->mte_find ? engine_spm_find(e, job) : engine_spm_abort(e, job);
	else if (phase == SPM_HANDOFF)
		ret = engine_spm_render(e, job);
	else if (phase == SPM_END)
		ret = engine_spm_end(e, job);
	else if (phase == SPM_TA_END)
		ret = e->mte_find ? engine_spm_find_end(e, job) : engine_spm_whole(e, job);
	if (ret)
		engine_wedge(e, ret);
	return true;
}

/* F. */
static int engine_spm_final(struct poulsback_engine *e, struct poulsback_job *job)
{
	int ret = engine_spm_render_build(e, job, SGX_SPM_RENDER_FINAL);
	return ret ? ret : engine_spm_run_on(e, false);
}

/* Read at a job timeout while a scene is split, has TE steps outstanding or works on with the global
 * list's limit down, before the loss, and printed in this order: event status 1 and 2, PDS cache
 * status, ISP and TE region bases, DPM context and partial-render state, ISP render and status, DPM
 * free-list head, ZLS and IPFMISC, DMS, DPM pages, TE PSG and TPC, the requester; then the first
 * region headers at ISP_RGN_BASE from the scene's own pages. Reads only. */
#define ENGINE_SPM_SNAP_REGS 20U
#define ENGINE_SPM_SNAP_WORDS 9U /* three 3-word region headers */
static_assert(ENGINE_SPM_SNAP_REGS + ENGINE_SPM_SNAP_WORDS ==
	      ARRAY_SIZE(((struct poulsback_engine *)0)->spm_snap));

static const u16 engine_spm_snap_regs[ENGINE_SPM_SNAP_REGS] = {
	0x12c, 0x118, 0x138, 0x408, 0x21c, 0x630, 0x658, 0x65c, 0x63c, 0x404,
	0x4e0, 0x4e4, 0x700, 0x480, 0x414, 0xa74, 0x724, 0x218, 0x224, 0x734,
};

#define ENGINE_SPM_SNAP_ALL (ENGINE_SPM_SNAP_REGS + ENGINE_SPM_SNAP_WORDS)
#define ENGINE_SPM_SNAP_TEXT (ENGINE_SPM_SNAP_ALL * 9 + 1)

/* SNAP: a copy of spm_snap made under the IRQ lock, under which a later timeout replaces it. */
static void engine_spm_snap_text(const u32 snap[ENGINE_SPM_SNAP_ALL],
				 char text[ENGINE_SPM_SNAP_TEXT])
{
	size_t at = 0, i;
	text[0] = 0;
	for (i = 0; i < ENGINE_SPM_SNAP_ALL; i++)
		at += scnprintf(text + at, ENGINE_SPM_SNAP_TEXT - at, " %08x", snap[i]);
}

/* Under the IRQ lock. False, and spm_snap as it was, when there is no split. */
static bool engine_spm_snapshot_locked(struct poulsback_engine *e)
{
	struct poulsback_job *job = e->ta_job;
	/* TE steps outstanding: phase none, the vertex data master paused until a render or the TA's
	 * end. The global list's limit down: phase none, too. */
	bool split = e->state == ENGINE_READY && job && job->scene &&
		     (e->spm != SPM_NONE || e->spm_steps || job->global_limit);
	u32 *snap = e->spm_snap, i, base;
	u64 off;
	if (split) {
		memset(e->spm_snap, 0, sizeof(e->spm_snap));
		for (i = 0; i < ENGINE_SPM_SNAP_REGS; i++)
			snap[i] = engine_read(e, engine_spm_snap_regs[i]);
		base = snap[3] & ~3U;
		off = (u64)base - job->scene->node.start;
		if (base >= job->scene->node.start &&
		    off + ENGINE_SPM_SNAP_WORDS * 4 <= (u64)job->scene->count * PAGE_SIZE &&
		    (off & (PAGE_SIZE - 1)) + ENGINE_SPM_SNAP_WORDS * 4 <= PAGE_SIZE) {
			u32 *page = kmap_local_page(job->scene->pages[off >> PAGE_SHIFT]);
			/* Scene memory holds no dirty CPU line, so the flush only invalidates. */
			clflush_cache_range(page + (off & (PAGE_SIZE - 1)) / 4,
					    ENGINE_SPM_SNAP_WORDS * 4);
			for (i = 0; i < ENGINE_SPM_SNAP_WORDS; i++)
				snap[ENGINE_SPM_SNAP_REGS + i] =
					READ_ONCE(page[(off & (PAGE_SIZE - 1)) / 4 + i]);
			kunmap_local(page);
		}
		e->spm_snapped = 1;
	}
	return split;
}

static void engine_mk_complete_locked(struct poulsback_engine *e);

/* Whether JOB's fence signalled. With E, under the IRQ lock and after the completions the MK
 * counted without an interrupt yet. */
static bool engine_job_known(struct poulsback_engine *e, struct poulsback_job *job)
{
	struct dma_fence *done = READ_ONCE(job->done);
	if (e && e->state == ENGINE_READY && e->mk.ready)
		engine_mk_complete_locked(e);
	return dma_fence_is_signaled(&job->base.s_fence->finished) ||
	       (done && dma_fence_is_signaled(done));
}

/* JOB's timeout: the loss, unless JOB completed meanwhile (then false). */
static bool engine_spm_timeout(struct poulsback_engine *e, struct poulsback_job *job)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool known = engine_job_known(e, job), split = false;
	u32 snap[ENGINE_SPM_SNAP_ALL], spm = e->spm, steps = e->spm_steps;
	if (!known) {
		split = engine_spm_snapshot_locked(e);
		memcpy(snap, e->spm_snap, sizeof(snap));
		engine_lose_locked(e, -ETIMEDOUT);
	}
	poulsback_engine_irq_unlock(irq);
	if (split) {
		char text[ENGINE_SPM_SNAP_TEXT];
		engine_spm_snap_text(snap, text);
		drm_err(e->dev, "split-snapshot spm %u steps %u%s\n", spm, steps, text);
	}
	return !known;
}

static void engine_spm_show(struct seq_file *m, const struct poulsback_engine *e)
{
	char text[ENGINE_SPM_SNAP_TEXT];
	u32 snap[ENGINE_SPM_SNAP_ALL];
	unsigned long irq;
	bool snapped;
	seq_printf(
		m,
		"partials %u spm %u requesting %08x pages %u te_steps %u both %u moves %u wholes %u"
		" idles %u finds %u reissues %u",
		e->partials, e->spm, e->spm_requesting, e->spm_pages, e->te_steps, e->boths,
		e->moves, e->wholes, e->idles, e->finds, e->reissues);
	seq_printf(m, " globals %u mask_partials %u mask_noscratch %u nostore_partials %u\n",
		   e->globals, e->mask_partials, e->mask_noscratch, e->nostore_partials);
	irq = poulsback_engine_irq_lock();
	snapped = e->spm_snapped;
	memcpy(snap, e->spm_snap, sizeof(snap));
	poulsback_engine_irq_unlock(irq);
	if (!snapped)
		return;
	engine_spm_snap_text(snap, text);
	seq_printf(m, "split-snapshot%s\n", text);
}

/* Moves the MK's TA job to the raster slot once the MK has kicked its 3D pass, so that a TA or a 2D
 * job may start beside the raster; with one 3D job at a time nothing may, and the job stays until
 * its end. FORCE: its 3D completion came before the hand-off was seen. */
static bool engine_mk_promote_ta_locked(struct poulsback_engine *e, bool force)
{
	struct poulsback_job *job = e->ta_job;
	struct poulsback_overlap_start st;

	if (!job || !e->mk.ta3d_active || e->raster_job)
		return false;
	if (!force && (e->gpu->jobs_3d == 1U || !poulsback_mk_ta_handed_off(&e->mk)))
		return false;
	poulsback_transition(POULSBACK_TRANSITION_TA_END, job->serial,
			     force ? POULSBACK_TRANSITION_MK_LATE : POULSBACK_TRANSITION_MK);
	e->mk.ta3d_active = false;
	WRITE_ONCE(e->mk.ta3d_kicked, false);
	e->dpm_id = e->mk.ta3d_dpm_id;
	engine_metrics_ta(e, job);
	engine_root_ta_end_locked(e, job);
	e->ta_job = NULL;
	job->events = 0;
	job->run_start_ns = ktime_get_ns();
	e->raster_job = job;
	if (!poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_TA_FINISHED, engine_joins_locked(e),
				     engine_ro_locked(e), &st)) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EIO));
		return true;
	}
	st.raster = false;
	engine_route_locked(e);
	engine_apply_locked(e, true, &st);
	return true;
}

static void engine_ta_oom_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	job->ta_oom = true;
	if (e->mk.ta3d_active) {
		poulsback_mk_cancel_ta3d_locked(&e->mk, false);
		writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
	}
	engine_chain_cancel_locked(e);
}

static void engine_chain_settle_irq_locked(struct poulsback_engine *e);

/* A raster-only job frees no DPM pages (DPM_3D_DEALLOCATE 0), so no 3D memory free comes. */
static u32 engine_done_events(const struct poulsback_job *job)
{
	return job->raster_only ? EV_PIXELBE_END : EV_DONE;
}

/* The next job may use the target, so the raster must be idle, too. A clock that stays on is logged:
 * the events are the end. */
static void engine_raster_settle(struct poulsback_engine *e)
{
	const u32 *busy = e->gpu->raster_busy;
	u32 us;

	if (!busy[1])
		return;
	for (us = 0; readl(e->regs + busy[0]) & busy[1]; us++) {
		if (us == ENGINE_RASTER_BUSY_US) {
			drm_err_ratelimited(e->dev, "GPU: a raster works on after its end\n");
			break;
		}
		udelay(1);
	}
	e->raster_late += us != 0;
	e->raster_late_max_us = max(e->raster_late_max_us, us);
}

/* A raster's events are in. False: its last work faulted, which is a loss. The look comes after the
 * wait, as a raster that works on can still fault. */
static bool engine_raster_end_locked(struct poulsback_engine *e)
{
	engine_raster_settle(e);
	return !engine_fault_silent_lose_locked(e);
}

/* Takes every 3D completion the MK counted since the host last looked, in order. A completion
 * installs the chained job the MK started at it, whose own hand-off and completion may follow in
 * the same pass. */
static void engine_mk_complete_locked(struct poulsback_engine *e)
{
	while (e->state == ENGINE_READY) {
		engine_mk_promote_ta_locked(e, false);
		if (!(e->mk.ta3d_active || e->raster_job) || !poulsback_mk_poll_r3d_done(&e->mk))
			break;
		poulsback_mk_note_r3d_step(&e->mk);
		/* before the hand-off, which changes the directories */
		engine_raster_settle(e);
		if (!e->raster_job)
			engine_mk_promote_ta_locked(e, true);
		if (e->raster_job && !engine_fault_silent_lose_locked(e))
			engine_done3d_locked(e, e->raster_job);
	}
	if (e->state == ENGINE_READY)
		poulsback_mk_chain_retire_locked(&e->mk);
}

static void engine_irq_events(struct drm_device *dev, struct poulsback_engine *e, u32 status1,
			      u32 status2)
{
	void __iomem *regs = to_drm_psb_private(dev)->sgx_reg;
	struct poulsback_job *job;
	u32 host_mask;
	bool oom;
	poulsback_transition(POULSBACK_TRANSITION_IRQ, status1, status2);
	e->irqs++;
	e->last_event1 = status1;
	e->last_event2 = status2;
	/* Only the events the host owns: never the MK's EV_DONE, EV_TWOD_COMPLETE or EV_TA_FINISHED, nor
	 * the bits a program polls (DPM CLEAR, cache and MADD completions, STATUS2 loads). */
	host_mask = engine_host_enable_mask(e);
	/* The MK finishes a chained TA the host has not installed yet. */
	if (engine_chain_armed_locked(e))
		host_mask &= ~EV_TA_FINISHED;
	status1 &= host_mask;
	writel(status1, regs + REG_HOST_CLEAR);
	writel(status2 & ~e->gpu->polled2, regs + REG_HOST_CLEAR2);
	if (status1 & EV_SW_EVENT)
		poulsback_mk_irq_sw_event(&e->mk);
	/* A fault first: an MK abort in the same interrupt may be its consequence,
	 * and STATUS2 is already acknowledged. */
	if (status2 & e->gpu->events2) {
		engine_fault_take_locked(e);
		engine_lose_locked(e, -EFAULT);
		return;
	}
	if ((status1 & EV_SW_EVENT) && poulsback_mk_aborted(&e->mk)) {
		engine_lose_locked(e, POULSBACK_ERRSITE(-ETIMEDOUT));
		return;
	}
	if (e->state == ENGINE_READY)
		engine_chain_settle_irq_locked(e);
	if ((e->ta_job || e->ready3d[0] || e->raster_job || e->job2d) &&
	    (status1 & EV_FATAL & ~(e->spm == SPM_ABORTING ? EV_TA_TERMINATE : 0))) {
		if (e->gpu->programs->split_raises_last && (status1 & EV_OOM_ZLS))
			engine_oom_lose_locked(e);
		else
			engine_wedge_locked(e, -EIO);
		return;
	}
	while (e->state == ENGINE_READY && e->job2d && e->mk.twod_active &&
	       poulsback_mk_poll_twod_done(&e->mk))
		engine_done2d_locked(e, e->job2d);
	job = e->job2d;
	if (job && !e->mk.twod_active && (status1 & EV_TWOD_COMPLETE)) {
		/* room for more words, or the end */
		e->twod_irqs++;
		if (job->fed < job->count || engine_twod_check_locked(e, job) == TWOD_BUSY_DONE)
			queue_work(e->wq2d, &e->twod_work);
	}
	if (e->state != ENGINE_READY)
		return;
	if (e->spm) {
		engine_spm_irq_locked(e, status1);
		return;
	}
	/* The completions first: an out-of-memory event belongs to the TA that runs
	 * after them, which may be a chained job the MK started (its decision and
	 * r3d_done_seq are visible before its TA kick). A job whose raster the MK
	 * started has no TA left to run out, also while it stays in the TA's slot. */
	oom = status1 & (EV_OOM_MT | EV_OOM_GBL);
	engine_mk_complete_locked(e);
	if (e->state != ENGINE_READY)
		return;
	/* the drained raster queue split the TA's scene */
	if (e->spm)
		return;
	job = e->ta_job;
	if (job && oom && !poulsback_mk_ta_handed_off(&e->mk)) {
		engine_ta_oom_locked(e, job);
		if (engine_ctx_holder_locked(e)) {
			/* A TA job's raster will free pages into the list: restart then. */
			e->oom_deferred = true;
		} else if (e->raster_job || e->start_raster || e->ready3d[0]) {
			/* Raster-only rasters free no pages, and a split would render this scene before them: they read
			 * what jobs ahead of it wrote, it may read what they write. */
			e->oom_drain = job;
			e->oom_drains++;
		} else if (engine_ta_oom_now_locked(e, job)) {
			return;
		}
	}
	if (job && (status1 & EV_TA_FINISHED) && !e->ta_ending) {
		poulsback_transition(POULSBACK_TRANSITION_TA_END, job->serial,
				     POULSBACK_TRANSITION_HOST);
		if (engine_spm_finish_fits_locked(e)) {
			engine_ta_flush_locked(e, job);
			queue_work(e->wq, &e->ta_end_work);
		}
	}
	job = e->raster_job;
	if (!job || e->state != ENGINE_READY)
		return;
	job->events |= status1 & EV_DONE;
	if ((job->events & engine_done_events(job)) != engine_done_events(job))
		return;
	if (engine_raster_end_locked(e))
		engine_done3d_locked(e, job);
}

/* IN_IRQ marks the loss reports of the interrupt itself. */
static void engine_irq(struct drm_device *dev, u32 status1, u32 status2)
{
	struct poulsback_engine *e = READ_ONCE(engine);
	/* poulsback_sgx_service also polls the event registers while the SGX is off (the route is open from the
	 * power-down writes to the wake's program) and while the reset runs before its program: nothing
	 * there is an event of the running core. A BIF fault seen while off is still a loss report (a
	 * HOLD: no recovery while off). */
	if (!e || (e->off && !(status2 & e->gpu->events2)) ||
	    (e->recover_resetting && !e->recover_armed))
		return;
	e->in_irq = true;
	engine_irq_events(dev, e, status1, status2);
	e->in_irq = false;
}

static int engine_zls(struct poulsback_engine *e, u32 zls)
{
	u32 dms = readl(e->regs + REG_DMS_CTRL);
	int ret = engine_dpm_pause(e);
	if (!ret)
		ret = engine_dpm_write(e, REG_DPM_ZLS_THRESHOLD, ~0U, zls);
	if (!ret)
		ret = engine_dpm_reload(e);
	if (!ret)
		ret = engine_dpm_write(e, REG_DMS_CTRL, ~0U, dms & ~REG_DMS_VERTEX);
	return ret;
}

static void engine_oom_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, oom_work);
	int ret;
	if (engine_spm_work(e))
		return;
	ret = engine_zls(e, ENGINE_ZLS_RESERVE);
	if (ret) {
		engine_wedge(e, ret);
		return;
	}
	e->zls_raised = true;
	e->oom_resumes++;
	(void)engine_dpm_write(e, REG_DPM_OUTOFMEM, ~0U, DPM_OOM_RESTART);
}

/* The address of the region table of the raster-only job's tile box, written first when the scene
 * does not hold it. The flush after each page only writes back what was stored before a loss. False
 * after a loss, which holds the job. */
static bool engine_scene_empty_write(struct poulsback_engine *e, const struct poulsback_job *job,
				     u32 *regions)
{
	struct poulsback_scene *scene = job->scene;
	u32 w = job->binding.width, h = job->binding.height, box, page, offset, n;
	n = poulsback_scene_empty_pages(scene, w, h, &box, &page, &offset);
	for (; n; n--, page++) {
		unsigned long irq = poulsback_engine_irq_lock();
		void *v = NULL;
		if (e->state == ENGINE_READY)
			v = poulsback_scene_empty_page(scene, box, offset, page);
		poulsback_engine_irq_unlock(irq);
		if (!v)
			return false;
		clflush_cache_range(v, PAGE_SIZE);
	}
	*regions = (u32)(scene->node.start + offset);
	return true;
}

/* Builds the raster-only job's program after the client's writes. Beside a running TA it goes
 * without the USE cache invalidate. Nothing is stale then: JOB was queued when that TA started (the
 * overlap queues no raster during a TA), so its code was written before the TA's start invalidated
 * the cache (docs/internals/kernel/engine.md#raster-only-jobs). False after a loss. */
static bool engine_raster_only_build(struct poulsback_engine *e, struct poulsback_job *job,
				     bool beside_ta)
{
	struct sgx_engine_raster tail = {.no_ta = true,
					 .beside_ta = beside_ta,
					 .width = job->binding.width,
					 .height = job->binding.height};
	u32 i;
	if (e->gpu->programs->raster_only_regions) {
		if (!engine_scene_empty_write(e, job, &tail.regions))
			return false;
	} else {
		for (i = 0; i < job->raster_client; i++)
			if (job->raster[i].offset == REG_ISP_RENDER)
				tail.order = job->raster[i].value;
	}
	job->raster_count = job->raster_client +
			    (u32)e->gpu->programs->raster(&tail, job->raster + job->raster_client);
	return true;
}

/* The first pipe with a task: its slots' bits that no idle slot shows. 0: none has one. */
static u32 engine_use_busy(const struct poulsback_engine *e)
{
	const u32 *slots = e->gpu->use_slots;
	u32 busy = 0;

	for (; *slots && !busy; slots++)
		busy = readl(e->regs + *slots) ^ USE_DM_SLOTS_IDLE;
	return busy;
}

/* The due raster takes the raster slot; its job, NULL after a loss. */
static struct poulsback_job *engine_raster_take_locked(struct poulsback_engine *e, bool beside_ta,
						       u64 start)
{
	struct poulsback_job *job = e->start_raster;

	e->start_raster = NULL;
	if (!job || e->state != ENGINE_READY)
		return NULL;
	e->ro_beside_ta += beside_ta;
	job->events = 0;
	job->run_start_ns = start;
	e->raster_job = job;
	if (job->raster_only && beside_ta) {
		/* Beside a running TA of the same directory (JOINS): BASE0 already
		 * holds it and is not rewritten: the base that holds the
		 * job's directory is used as it is. Its context
		 * number names nothing: no chain arms beside a TA. */
	} else if (job->raster_only) {
		/* It takes no page: another space's list stays loaded, out of its reach. */
		engine_links_show_locked(e, job->vm == e->links_vm);
		/* Its context number only names a free one to a job chained behind it (the next TA's). */
		writel(poulsback_vm_directory(job->vm), e->regs + REG_BIF_BASE0);
		job->dpm = !e->dpm_next;
	} else {
		e->dpm_id = (e->dpm_id & ~DPM_CONTEXT_DALLOC(1)) | DPM_CONTEXT_DALLOC(job->dpm);
		writel(e->dpm_id, e->regs + REG_DPM_CONTEXT_ID);
	}
	engine_route_locked(e);
	if (job->raster_only && e->state == ENGINE_READY)
		poulsback_mk_r3d_no_free(&e->mk);
	return e->state == ENGINE_READY ? job : NULL;
}

/* Whether the MK's last task is over. A raster's program invalidates the USE cache, which a task runs
 * from. And before a raster-only raster the host writes r3d_events, which the MK clears just before it
 * counts a completion: only the SGX545's image fences that store before the count, the SGX535's may
 * still be on its way when the count shows. Every task ends with a store fence, so with no USE task it
 * is in memory. A later task writes the word only for an event of the raster to come.
 * The second look is for the task that raised this interrupt with its last instructions. On the SGX545
 * that task may have taken both ends of the raster while the other end's task is still to run: its busy
 * slot shows here, but not before it has one. */
static bool engine_mk_task_over(const struct poulsback_engine *e)
{
	return e->gpu->use_slots[0] && (!engine_use_busy(e) || !engine_use_busy(e));
}

/* Why JOB's raster, due now, does not start under the lock: that would take long, the raster or the
 * MK's task before it still works, or it shares the 3D core with a TA, whose program polls and acks
 * the same cache events. ov.ta stands from the event that starts a TA to its end, also while no slot
 * holds it; TA_DUE: this event starts it, after the raster. The job of a whole-scene render has no
 * raster. */
static enum engine_raster_later
engine_raster_later_locked(struct poulsback_engine *e, const struct poulsback_job *job, bool ta_due)
{
	const u32 *busy = e->gpu->raster_busy;
	u32 box, page, offset;

	if (e->ov.ta && !ta_due)
		return ENGINE_RASTER_TA;
	if (e->spm_whole || job->partials)
		return ENGINE_RASTER_SPLIT;
	if (busy[1] && (readl(e->regs + busy[0]) & busy[1]))
		return ENGINE_RASTER_BUSY;
	if (job->raster_only && e->gpu->programs->raster_only_regions &&
	    poulsback_scene_empty_pages(job->scene, job->binding.width, job->binding.height, &box,
					&page, &offset))
		return ENGINE_RASTER_TABLE;
	if (e->mk.ready && !engine_mk_task_over(e))
		return ENGINE_RASTER_MK;
	/* A raster-only job whose start would turn the links (show a set other than the one that stands
	 * now) is left to raster_work, not done in the event: nothing says the DPM has stored its last
	 * link to the space that just ended by its memory-free event, and a turn then could drop that
	 * store from the old list, which would be made anew. A turn in raster_work, later
	 * than the event, has never lost one. A job whose links already stand right starts now. */
	if (job->raster_only && e->links_shown != (job->vm == e->links_vm))
		return ENGINE_RASTER_TURN;
	return ENGINE_RASTER_NOW;
}

/* Runs A up to the kick at its end, or to a wait that is not over after ENGINE_ACTION_SPIN_READS
 * late reads in the whole list. The steps done. */
static u32 engine_actions_locked(struct poulsback_engine *e, const struct sgx_engine_action *a,
				 u32 n)
{
	u32 i, late = 0;

	for (i = 0; i < n; i++) {
		if (!engine_action_waits(&a[i])) {
			(void)engine_actions(e->regs, &a[i], 1);
			continue;
		}
		while ((readl(e->regs + a[i].offset) & a[i].mask) != a[i].value) {
			if (++late > ENGINE_ACTION_SPIN_READS)
				return i;
			cpu_relax();
		}
	}
	return n;
}

/* The due raster's registers from the ISP reset pulse on, which goes only with no TA running: beside
 * one the raster starts with no SOFT_RESET write
 * (docs/internals/kernel/engine.md#raster-only-jobs). The steps of its program done; the final
 * raster after partial renders has its own program, so 0. */
static u32 engine_raster_begin_locked(struct poulsback_engine *e, struct poulsback_job *job,
				      bool beside_ta)
{
	/* the job may be done and freed once its kick is written */
	u32 serial = job->serial, count = job->raster_count, done;

	if (!beside_ta)
		(void)engine_actions(e->regs, e->gpu->raster_begin.list,
				     e->gpu->raster_begin.count);
	if (job->partials)
		return 0;
	if (job->query_mask)
		writel(job->query_mask, e->regs + REG_ISP_VISTEST_CTRL);
	done = engine_actions_locked(e, job->raster, count);
	if (done == count)
		poulsback_transition(POULSBACK_TRANSITION_RASTER_START, serial, 0);
	return done;
}

/* Starts the due raster under the IRQ lock of the event that made it due, mostly in the interrupt.
 * False: it is still in start_raster, for raster_work. */
static bool engine_raster_now_locked(struct poulsback_engine *e, bool ta_due)
{
	struct poulsback_job *job = e->start_raster;
	u64 start = ktime_get_ns();
	enum engine_raster_later later = engine_raster_later_locked(e, job, ta_due);
	u32 count, done;

	if (later) {
		e->rasters_later[later]++;
		return false;
	}
	/* the region table is there: the build takes no lock */
	if (!engine_raster_take_locked(e, false, start) ||
	    (job->raster_only && !engine_raster_only_build(e, job, false)))
		return true;
	e->rasters_now++;
	count = job->raster_count;
	done = engine_raster_begin_locked(e, job, false);
	if (done < count) {
		e->raster_next = done;
		e->rasters_rest++;
		queue_work(e->wq, &e->raster_work);
	}
	e->raster_ns += ktime_get_ns() - start;
	return true;
}

/* The raster engine_raster_now_locked left: all of it, or the rest of its program. The rest goes on
 * where it stopped: a step run again could take the first run's event for its own. */
static void engine_raster_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, raster_work);
	u64 start = ktime_get_ns();
	unsigned long irq = poulsback_engine_irq_lock();
	struct poulsback_job *job = e->start_raster;
	u32 serial, left, next = e->raster_next;
	bool beside_ta = false, partials;
	int ret;

	e->raster_next = 0;
	if (next) {
		job = e->raster_job;
	} else {
		/* The overlap starts only a raster-only raster beside a running TA; anything else is an
		 * engine bug. A TA due after this raster's start kicks after it on the ordered queue. */
		beside_ta = job && (e->ta_job || (e->start_ta && e->start_ta->chain_id));
		if (beside_ta && !job->raster_only && e->state == ENGINE_READY)
			engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		job = engine_raster_take_locked(e, beside_ta, start);
		poulsback_engine_irq_unlock(irq);
		if (!job || (job->raster_only && !engine_raster_only_build(e, job, beside_ta)))
			return;
		irq = poulsback_engine_irq_lock();
	}
	if (e->state != ENGINE_READY) {
		poulsback_engine_irq_unlock(irq);
		return;
	}
	serial = job->serial;
	partials = job->partials;
	left = job->raster_count - next;
	if (!next)
		left -= engine_raster_begin_locked(e, job, beside_ta);
	poulsback_engine_irq_unlock(irq);
	/* with nothing left the raster runs, and the job may be gone */
	if (left) {
		ret = partials ? engine_spm_final(e, job)
			       : engine_actions_ready(e, job->raster + job->raster_count - left,
						      left);
		if (ret)
			engine_wedge(e, ret);
		else
			poulsback_transition(POULSBACK_TRANSITION_RASTER_START, serial, 0);
	}
	engine_add_ns(&e->raster_ns, start);
}

static int engine_start2d(struct poulsback_engine *e, struct poulsback_job *job, bool mk_feed)
{
	void __iomem *regs = e->regs;
	unsigned long irq;
	int ret = 0;
	/* The 2 s count from here: the job may have waited behind a TA pass, which its own timeout
	 * covers. */
	drm_sched_resume_timeout(&e->sched2d, msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
	/* CPU writes to WC surfaces reach memory before the core reads them. */
	mb();
	if (readl(regs + REG_TWOD_SOCIF) != TWOD_SOCIF_EMPTY ||
	    (readl(regs + REG_TWOD_BLIT_STATUS) & TWOD_BUSY))
		ret = POULSBACK_ERRSITE(-EIO);
	irq = poulsback_engine_irq_lock();
	if (ret || e->state != ENGINE_READY) {
		engine_start_lost_locked(e, job, &e->job2d, ret);
		poulsback_engine_irq_unlock(irq);
		return -EIO;
	}
	writel(poulsback_vm_directory(job->vm), regs + REG_BIF_BASE1);
	job->start = readl(regs + REG_TWOD_BLIT_STATUS) & TWOD_COUNT;
	if (mk_feed) {
		job->fed = job->count;
		e->mk.twod_active = true;
		e->mk.twod_chain_ready = false;
	} else if (e->mk.ready) {
		e->mk.twod_chain_ready = false;
		poulsback_mk_set_twod_fallback_locked(&e->mk, true);
		writel(engine_host_enable_mask(e), regs + REG_HOST_ENABLE);
	}
	e->job2d = job;
	if (e->raster_job)
		e->overlapped++;
	engine_route_locked(e);
	poulsback_transition(POULSBACK_TRANSITION_TWOD_START, job->serial,
			     mk_feed ? POULSBACK_TRANSITION_MK : POULSBACK_TRANSITION_HOST);
	poulsback_engine_irq_unlock(irq);
	return 0;
}

static bool engine_feed_twod_mk(struct poulsback_engine *e, struct poulsback_job *due, u64 start)
{
	u32 count = due->count;
	unsigned long irq;

	if (!poulsback_mk_enqueue_twod(&e->mk, e->state == ENGINE_READY, due->words, count,
				       due->expected)) {
		irq = poulsback_engine_irq_lock();
		e->twod_words += count;
		e->twod_ns += ktime_get_ns() - start;
		poulsback_engine_irq_unlock(irq);
		return true;
	}
	irq = poulsback_engine_irq_lock();
	if (e->job2d == due) {
		due->fed = 0;
		e->mk.twod_active = false;
		if (e->mk.ready) {
			poulsback_mk_set_twod_fallback_locked(&e->mk, true);
			writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
		}
	}
	poulsback_engine_irq_unlock(irq);
	return false;
}

/* Moves waiting 2D jobs into the MK chain. A chained job's words are read after the IRQ lock is
 * dropped: it stays allocated until they are enqueued, since the MK completes jobs in chain order,
 * one per TWOD_STREAM it ran, and a loss holds the job.
 *
 * Chain order is ring order only with one drain at a time: the overlap never starts two 2D jobs at
 * once, so twod_work's and run_job's drains never overlap, and run_job chains only while
 * twod_chain_ready is set, which a drain sets at its end. */
static void engine_twod_drain_waiters(struct poulsback_engine *e)
{
	for (;;) {
		struct poulsback_job *next = NULL;
		unsigned long irq;
		u64 start = ktime_get_ns();
		u32 c = 0, count = 0;

		irq = poulsback_engine_irq_lock();
		if (e->state == ENGINE_READY && e->mk.twod_active && e->job2d && !e->start2d &&
		    !e->wait3d[0] && e->wait2d[0] && e->wait2d[0]->vm == e->job2d->vm &&
		    engine_twod_mk_eligible(e, e->wait2d[0])) {
			while (c < POULSBACK_MK_BUF_SLOTS - 1U && e->chain2d[c])
				c++;
			if (c < POULSBACK_MK_BUF_SLOTS - 1U) {
				next = engine_pop_job_locked(e->wait2d, POULSBACK_MK_BUF_SLOTS);
				count = next->count;
				next->fed = count;
				next->run_start_ns = start;
				e->chain2d[c] = next;
			}
		}
		if (!next && e->state == ENGINE_READY && e->mk.twod_active && e->job2d &&
		    !e->start2d && !e->wait2d[0])
			e->mk.twod_chain_ready = true;
		poulsback_engine_irq_unlock(irq);
		if (!next)
			break;
		mb();
		if (poulsback_mk_enqueue_twod(&e->mk, READ_ONCE(e->state) == ENGINE_READY,
					      next->words, count, next->expected)) {
			engine_wedge(e, POULSBACK_ERRSITE(-EIO));
			break;
		}
		irq = poulsback_engine_irq_lock();
		e->twod_words += count;
		e->twod_ns += ktime_get_ns() - start;
		poulsback_engine_irq_unlock(irq);
	}
}

/* Starts a 2D job due to start, then feeds the running one's words: the slave port's only writer on
 * the host. A job cannot finish before its last word is fed, so it stays allocated while words
 * remain; otherwise it is touched only under the IRQ lock. Each burst runs under that lock, on a
 * READY engine with the job still the running one: no word follows a loss. */
static void engine_twod_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, twod_work);
	void __iomem *regs = e->regs;
	u64 start = ktime_get_ns(), end = start + ENGINE_WAIT_NS;
	unsigned long irq = poulsback_engine_irq_lock();
	struct poulsback_job *due = e->start2d;
	bool waited = false, mk_feed;
	e->start2d = NULL;
	poulsback_engine_irq_unlock(irq);
	mk_feed = due && engine_twod_mk_eligible(e, due);
	if (due)
		due->run_start_ns = start;
	if (due && engine_start2d(e, due, mk_feed))
		return;
	if (mk_feed && engine_feed_twod_mk(e, due, start)) {
		engine_twod_drain_waiters(e);
		return;
	}
	for (;;) {
		enum twod_state state = TWOD_RUNNING;
		struct poulsback_job *job;
		u32 room = 0, from, i;
		irq = poulsback_engine_irq_lock();
		job = e->job2d;
		/* An MK-fed job's words and completion are the MK's: a run queued for an earlier host-fed job
		 * ends here. */
		if (!job || e->mk.twod_active || e->state != ENGINE_READY) {
			poulsback_engine_irq_unlock(irq);
			break;
		}
		if (job->fed < job->count) {
			from = job->fed;
			room = min3(readl(regs + REG_TWOD_SOCIF) & TWOD_SOCIF_FREE, TWOD_BURST,
				    job->count - from);
			for (i = 0; i < room; i++)
				writel(job->words[from + i], regs + REG_TWOD_SLAVE_PORT + 4 * i);
			if (room) {
				(void)readl(regs + REG_TWOD_SLAVE_PORT + 4 * (room - 1));
				job->fed += room;
				e->twod_words += room;
			}
		} else {
			state = engine_twod_check_locked(e, job);
			if (state == TWOD_BUSY_DONE && !waited) {
				waited = true;
				e->twod_busy_waits++;
			}
		}
		poulsback_engine_irq_unlock(irq);
		if (room)
			continue;
		if (state != TWOD_BUSY_DONE)
			break;
		if (ktime_get_ns() > end) {
			/* a blit that never completes: a job timeout */
			irq = poulsback_engine_irq_lock();
			engine_lose_locked(e, POULSBACK_ERRSITE(-ETIMEDOUT));
			poulsback_engine_irq_unlock(irq);
			break;
		}
		usleep_range(5, 20);
	}
	engine_add_ns(&e->twod_ns, start);
}

/* Under the engine IRQ lock, at a TA start: whether its scene root (the sgx_engine scene clear
 * pages, the TA's tail-pointer area) needs the CPU clear, and why; the scene's root is then the
 * TA's until it ends. The root stays zero across ordinary TA ends, so
 * one clear serves them (docs/internals/kernel/engine.md#jobs). */
static enum engine_root_reason engine_root_reason(const struct poulsback_engine *e,
						  const struct poulsback_job *job)
{
	static const u8 reasons[] = {
		[POULSBACK_SCENE_ROOT_NEW] = ENGINE_ROOT_FIRST_USE,
		[POULSBACK_SCENE_ROOT_ZERO] = ENGINE_ROOT_SKIP,
		[POULSBACK_SCENE_ROOT_PARTIAL] = ENGINE_ROOT_PARTIAL,
		[POULSBACK_SCENE_ROOT_OOM] = ENGINE_ROOT_OOM_ABORT,
		[POULSBACK_SCENE_ROOT_TA] = ENGINE_ROOT_OOM_ABORT,
	};
	const struct poulsback_scene *scene = job->scene;
	enum engine_root_reason reason = reasons[scene->root];
	/* a TA start put back before its program (engine_ta_defer_locked) */
	if (scene->root == POULSBACK_SCENE_ROOT_TA && job->ta_alone)
		reason = ENGINE_ROOT_OTHER;
	else if (reason == ENGINE_ROOT_SKIP && scene->root_epoch != e->root_epoch)
		reason = ENGINE_ROOT_RECOVERY;
	else if (reason == ENGINE_ROOT_SKIP &&
		 job->clear_start + job->clear_count > scene->root_pages)
		reason = ENGINE_ROOT_OTHER; /* beyond the area the last ordinary TA left zero */
	return reason;
}

static enum engine_root_reason engine_root_reason_locked(struct poulsback_engine *e,
							 struct poulsback_job *job)
{
	enum engine_root_reason reason = engine_root_reason(e, job);
	job->scene->root = POULSBACK_SCENE_ROOT_TA;
	return reason;
}

static void engine_root_count_locked(struct poulsback_engine *e, enum engine_root_reason reason,
				     bool dirty, u32 at, u32 value)
{
	if (reason == ENGINE_ROOT_SKIP)
		e->root_skips++;
	else
		e->root_clears[reason]++;
	if (dirty && !e->root_violations++)
		drm_warn(e->dev, "scene root byte %#x not zero (%08x) at a skipped clear\n", at,
			 value);
}

/* The first non-zero word of a skipped root: its byte offset in *AT, its value in *VALUE. No loss:
 * the clear follows. */
static bool engine_root_dirty(struct poulsback_job *job, u32 *at, u32 *value)
{
	u32 i, k;
	for (i = job->clear_start; i < job->clear_start + job->clear_count; i++) {
		const u32 *w = page_address(job->scene->pages[i]);
		/* The flush only invalidates: the read sees what the GPU wrote. */
		clflush_cache_range((void *)w, PAGE_SIZE);
		for (k = 0; k < PAGE_SIZE / 4; k++) {
			if (!w[k])
				continue;
			*at = i * PAGE_SIZE + 4 * k;
			*value = w[k];
			return true;
		}
	}
	return false;
}

/* Clears the scene root unless REASON says it is zero; true when the selfcheck found a word in a
 * skipped one (engine_root_dirty). Each page is zeroed under the IRQ lock while ready and flushed
 * after it (a flush writes back what was stored before a loss); after a loss the start's locked
 * check holds or fails the job. */
static bool engine_clear_root(struct poulsback_engine *e, struct poulsback_job *job,
			      enum engine_root_reason reason, u32 *at, u32 *value)
{
	bool dirty = false;
	u32 i;
	if (reason == ENGINE_ROOT_SKIP) {
		dirty = POULSBACK_SELFCHECK && engine_root_dirty(job, at, value);
		if (!dirty)
			return false;
	}
	for (i = job->clear_start; i < job->clear_start + job->clear_count; i++) {
		void *v = page_address(job->scene->pages[i]);
		unsigned long irq = poulsback_engine_irq_lock();
		bool ready = e->state == ENGINE_READY;
		if (ready)
			memset(v, 0, PAGE_SIZE);
		poulsback_engine_irq_unlock(irq);
		if (!ready)
			break;
		clflush_cache_range(v, PAGE_SIZE);
	}
	mb();
	return dirty;
}

static bool engine_usse_drained(const struct poulsback_engine *e, u32 unused)
{
	const u32 *pixel = e->gpu->use_pixel;
	u32 empty = USE_SERV_EMPTY;

	if (READ_ONCE(e->state) == ENGINE_WEDGED || READ_ONCE(e->state) == ENGINE_RECOVERING)
		return true;
	for (; *pixel; pixel++)
		empty &= readl(e->regs + *pixel);
	return empty && !engine_use_busy(e);
}

/* The 3D's USSE idle: the PDS stops issuing vertex, pixel and event tasks (DMS_CTRL bits 2:0), then
 * the pipes' pixel queues drain and their task slots go idle. *DMS gets the value to restore. */
static int engine_usse_idle(struct poulsback_engine *e, u32 *dms)
{
	int ret;
	*dms = readl(e->regs + REG_DMS_CTRL);
	ret = engine_dpm_write(e, REG_DMS_CTRL, ~0U, *dms | DMS_DISABLE_VERTEX_PIXEL_EVENT);
	if (ret)
		return ret;
	/* DMS stays disabled until the USSEs drain: the wait spins first. A pixel
	 * task can legally run longer (a looped draw on a tiny target): then
	 * DMS_CTRL gets the value read above back, so that the PDS issues again
	 * and the task can end, and the TA waits. */
	if (!engine_poll(e, &e->usse_wait, engine_usse_drained, 0, ENGINE_WAIT_US)) {
		ret = engine_dpm_write(e, REG_DMS_CTRL, ~0U, *dms);
		return ret ? ret : ENGINE_DRAIN_LATE;
	}
	return 0;
}

/* A TA's program and USE cache invalidate, up to the kick. Beside a raster all of it runs with the
 * 3D's USSE idle: the invalidate requires it, and the plan's PDS and MADD invalidates and DPM
 * CLEARs then reach no pixel task either. */
static int engine_ta_program_setup(struct poulsback_engine *e, const struct poulsback_job *job,
				   bool beside_raster)
{
	void __iomem *regs = e->regs;
	unsigned long irq;
	u32 dms = 0;
	int ret = 0;
	if (beside_raster)
		ret = engine_usse_idle(e, &dms);
	if (!ret)
		ret = engine_actions_ready_spin(e, job->ta, job->ta_count - 1,
						ENGINE_ACTION_SPIN_READS);
	if (ret)
		return ret;
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY) {
		writel(1, regs + REG_USE_CACHE);
		(void)readl(regs + REG_USE_CACHE);
		if (beside_raster)
			writel(dms, regs + REG_DMS_CTRL);
	} else {
		ret = POULSBACK_ERRSITE(-EIO);
	}
	poulsback_engine_irq_unlock(irq);
	return ret;
}

static int engine_ta_program(struct poulsback_engine *e, const struct poulsback_job *job,
			     bool beside_raster)
{
	int ret = engine_ta_program_setup(e, job, beside_raster);
	if (!ret)
		ret = engine_actions_ready(e, job->ta + job->ta_count - 1, 1);
	return ret;
}

static void engine_mk_arm_ta3d_locked(struct poulsback_engine *e, const struct poulsback_job *job,
				      u32 *raster_dpm_id, u32 *ta3d_expect, bool *notify_waiter)
{
	*raster_dpm_id = (e->dpm_id & ~DPM_CONTEXT_DALLOC(1)) | DPM_CONTEXT_DALLOC(job->dpm);
	*ta3d_expect = poulsback_mk_ta3d_jobs(&e->mk) + 1U;
	*notify_waiter = e->wait2d[0] || e->wait3d[0];
	e->mk.ta3d_active = true;
	e->mk.ta3d_dpm_id = *raster_dpm_id;
	e->mk.ta3d_expect = *ta3d_expect;
	writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
}

static void engine_mk_abort_ta3d_locked(struct poulsback_engine *e)
{
	/* nothing may wait for a completion of the MK TA that never ran */
	if (engine_chain_armed_locked(e))
		engine_chain_cancel_locked(e);
	poulsback_mk_cancel_ta3d_locked(&e->mk, e->spm != SPM_NONE);
	writel(engine_host_enable_mask(e), e->regs + REG_HOST_ENABLE);
}

/* The MK job chain (docs/hardware/microkernel.md "Job chain"). The host clears an armed job's id
 * only with its decision known, its command never sent, or with a cancel the MK sees before it
 * could start the entry. */

/* The 3D job on the GPU that the chain may follow, or NULL while a pipe pair or a start is pending.
 * The overlap says what runs: a TA start_work, run_job or a dropped settle took (ov.ta) is in no
 * slot until engine_start_ta names it, and the MK would start the chained TA on top of it. An MK TA
 * counts once its EXEC_TA3D is in the ring (ta3d_kicked): until then its enqueue may still fail and
 * fall back to a host TA the MK never counts. */
static struct poulsback_job *engine_chain_gpu_job_locked(const struct poulsback_engine *e)
{
	if (e->ov.ta + !!e->ov.ready + e->ov.raster != 1 || e->ready3d[0] || e->start_raster ||
	    e->start_ta)
		return NULL;
	if (!e->ov.ta)
		return e->ov.raster ? e->raster_job : NULL;
	if (!e->ta_job || !e->mk.ta3d_active || !READ_ONCE(e->mk.ta3d_kicked) || e->raster_job)
		return NULL;
	return e->ta_job;
}

/* Why JOB may not follow PRED, or NO_REASONS. K is the job on the GPU. */
static int engine_chain_refusal_locked(const struct poulsback_engine *e,
				       const struct poulsback_job *k,
				       const struct poulsback_job *pred,
				       const struct poulsback_job *job)
{
	u32 end = job->clear_start + job->clear_count;
	bool root_zero;
	/* another space, or one whose free list is not loaded */
	if (job->vm != pred->vm || e->links_vm != job->vm)
		return POULSBACK_MK_CHAIN_NO_VM;
	/* ov.run2d and ov.wait2d cover a 2D job no slot names yet */
	if (e->job2d || e->start2d || e->wait2d[0] || e->chain2d[0] || e->ov.run2d || e->ov.wait2d)
		return POULSBACK_MK_CHAIN_NO_2D;
	if (e->spm || k->ta_split)
		return POULSBACK_MK_CHAIN_NO_SPLIT;
	if (e->zls_raised || e->oom_deferred || e->oom_drain || k->ta_oom || k->oom_resumed)
		return POULSBACK_MK_CHAIN_NO_OOM;
	/* its counts are read after the raster, before the next one may run */
	if (pred->query_mask)
		return POULSBACK_MK_CHAIN_NO_QUERY;
	/* JOINS: a TA that samples textures waits for the rasters ahead */
	if (job->chain_dep || job->ta_samples)
		return POULSBACK_MK_CHAIN_NO_DEP;
	/* No CPU clear before a chained TA: its root must be zero already. A job before it on the same
	 * scene leaves [0, its end) zero at an ordinary TA end; running out of memory cancels the
	 * chain. */
	if (pred->scene == job->scene && (pred == e->ta_job || pred->chain_id))
		root_zero = end <= pred->clear_start + pred->clear_count;
	else
		root_zero = engine_root_reason(e, job) == ENGINE_ROOT_SKIP;
	if (!root_zero)
		return POULSBACK_MK_CHAIN_NO_ROOT;
	if (poulsback_mk_chain_full(&e->mk))
		return POULSBACK_MK_CHAIN_NO_FULL;
	return POULSBACK_MK_CHAIN_NO_REASONS;
}

/* The next waiting job to arm, or NULL (a refusal counts its reason). Its id, the completion it
 * starts at, its hand-off count and its DPM selectors are fixed here, in order with completions and
 * cancels. */
static struct poulsback_job *engine_chain_reserve_locked(struct poulsback_engine *e,
							 struct poulsback_mk_quad *head,
							 u32 *raster_dpm_id)
{
	struct poulsback_job *k, *pred, *job;
	u32 i = 0;
	int why;
	if (e->state != ENGINE_READY)
		return NULL;
	while (i < POULSBACK_MK_CHAIN_DEPTH && e->wait3d[i] && e->wait3d[i]->chain_id)
		i++;
	/* A raster-only job has no TA to chain, and none behind it may follow its raster before the host
	 * started it. */
	if (i == POULSBACK_MK_CHAIN_DEPTH || !e->wait3d[i] || e->wait3d[i]->raster_only)
		return NULL;
	if (!e->mk.ready || e->chain_inflight) {
		e->mk.chain_no[POULSBACK_MK_CHAIN_NO_BUSY]++;
		return NULL;
	}
	k = engine_chain_gpu_job_locked(e);
	if (!k) {
		e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU]++;
		return NULL;
	}
	job = e->wait3d[i];
	pred = i ? e->wait3d[i - 1] : k;
	poulsback_mk_chain_retire_locked(&e->mk);
	why = engine_chain_refusal_locked(e, k, pred, job);
	if (why != POULSBACK_MK_CHAIN_NO_REASONS) {
		e->mk.chain_no[why]++;
		return NULL;
	}
	/* The directory cache before the MK writes BIF_BASE0. */
	if (engine_invaldc(e->regs)) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EIO));
		return NULL;
	}
	job->dpm = !pred->dpm;
	job->chain_dpm_id = DPM_CONTEXT_DALLOC(pred->dpm) | DPM_CONTEXT_ALLOC_LS(job->dpm);
	*raster_dpm_id = DPM_CONTEXT_ALLOC_LS(job->dpm) | DPM_CONTEXT_DALLOC(job->dpm);
	job->chain_wait = (i ? pred->chain_wait : e->mk.r3d_seen_seq) + 1U;
	job->chain_expect = (i		      ? pred->chain_expect
			     : k == e->ta_job ? e->mk.ta3d_expect
					      : poulsback_mk_ta3d_jobs(&e->mk)) +
			    1U;
	job->chain_id = poulsback_mk_chain_reserve_locked(&e->mk);
	head[0] = (struct poulsback_mk_quad){REG_BIF_BASE0 >> 2, poulsback_vm_directory(job->vm),
					     REG_DPM_CONTEXT_ID >> 2, job->chain_dpm_id};
	head[1] = (struct poulsback_mk_quad){REG_HOST_ENABLE >> 2,
					     e->gpu->microkernel->host & ~EV_TA_FINISHED,
					     POULSBACK_MK_PKT_NOP, 0U};
	/* The head starts after the raster and needs no TA hand-off doorbell. */
	if (!i && k == e->ta_job)
		poulsback_mk_quiet_ta_notify(&e->mk, e->mk.ta3d_expect);
	e->chain_inflight = job;
	return job;
}

static bool engine_chain_doorbell_locked(struct poulsback_engine *e, u32 expect);

/* Sends one command at a time, so entries reach the ring in id order. */
static void engine_chain_arm(struct poulsback_engine *e)
{
	for (;;) {
		struct poulsback_mk_quad head[POULSBACK_MK_CHAIN_HEAD_QUADS];
		struct poulsback_job *job;
		u32 raster_dpm_id = 0, id = 0, wait = 0, serial = 0;
		unsigned long irq = poulsback_engine_irq_lock();
		int ret;
		job = engine_chain_reserve_locked(e, head, &raster_dpm_id);
		if (job) {
			id = job->chain_id;
			wait = job->chain_wait;
			serial = job->serial;
		}
		poulsback_engine_irq_unlock(irq);
		if (!job)
			return;
		/* chain_inflight keeps JOB in the engine until its entry is decided. */
		ret = poulsback_mk_enqueue_chain_ta3d(&e->mk, READ_ONCE(e->state) == ENGINE_READY,
						      job, head, raster_dpm_id, wait, id);
		irq = poulsback_engine_irq_lock();
		e->chain_inflight = NULL;
		if (ret) {
			/* Never sent: the job waits as before, with the hand-off doorbell back for it. */
			poulsback_mk_chain_void_locked(&e->mk, id);
			e->mk.chain_no[ret == -EBUSY ? POULSBACK_MK_CHAIN_NO_FULL
						     : POULSBACK_MK_CHAIN_NO_SEND]++;
			if (job->chain_id == id)
				job->chain_id = 0;
			wake_up_all(&e->mk.wait);
			engine_twod_arrive_locked(e);
			if (e->state == ENGINE_READY && e->ta_job &&
			    engine_chain_doorbell_locked(e, e->mk.ta3d_expect))
				engine_mk_promote_ta_locked(e, false);
		} else {
			e->mk.chain_armed++;
			poulsback_transition(POULSBACK_TRANSITION_CHAIN_ARM, serial, wait);
		}
		poulsback_engine_irq_unlock(irq);
		if (ret)
			return;
	}
}

/* Ends the chaining of every armed job (out of memory or a split of the TA before them, a decline).
 * The cancel generation makes the MK drop the entries it has not decided or is about to receive
 * (chain_inflight, whose id stays for its waiter), before any could start: each waits for a
 * completion still to come. */
static void engine_chain_cancel_locked(struct poulsback_engine *e)
{
	bool undecided = e->chain_inflight != NULL;
	u32 i;
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->wait3d[i]; i++) {
		struct poulsback_job *job = e->wait3d[i];
		if (!job->chain_id || job == e->chain_inflight)
			continue;
		undecided |= !poulsback_mk_chain_result(&e->mk, job->chain_id);
		job->chain_id = 0;
	}
	if (undecided)
		poulsback_mk_chain_cancel_locked(&e->mk);
	poulsback_mk_chain_retire_locked(&e->mk);
	engine_twod_arrive_locked(e);
}

/* A job that waits for the MK TA's hand-off (a 2D job, or a 3D job not armed) asks for its
 * doorbell; true when it already passed. Arming quietened it. */
static bool engine_chain_doorbell_locked(struct poulsback_engine *e, u32 expect)
{
	if (!e->mk.ta3d_active || !(e->wait2d[0] || (e->wait3d[0] && !e->wait3d[0]->chain_id)))
		return false;
	return poulsback_mk_request_ta_notify(&e->mk, expect);
}

/* JOB, started by the MK, becomes the TA job, as after an EXEC_TA3D. */
static void engine_chain_install_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	poulsback_transition(POULSBACK_TRANSITION_TA_START, job->serial,
			     POULSBACK_TRANSITION_MK_CHAIN);
	job->chain_id = 0;
	job->ta_start_ns = ktime_get_ns();
	job->scene->root = POULSBACK_SCENE_ROOT_TA;
	e->root_skips++;
	e->dpm_id = job->chain_dpm_id;
	e->dpm_next = !job->dpm;
	e->ta_job = job;
	e->mk.ta3d_active = true;
	WRITE_ONCE(e->mk.ta3d_kicked, true);
	e->mk.ta3d_dpm_id = DPM_CONTEXT_ALLOC_LS(job->dpm) | DPM_CONTEXT_DALLOC(job->dpm);
	e->mk.ta3d_expect = job->chain_expect;
	/* a hand-off already counted is promoted by the completion loop after this */
	(void)engine_chain_doorbell_locked(e, job->chain_expect);
}

/* At the 3D completion an armed head waits for, before the route. Started: it is the TA job now.
 * Dropped: ST.ta starts it as any other. Undecided (its command not run yet): start_work waits for
 * the decision. */
static void engine_chain_take_locked(struct poulsback_engine *e, struct poulsback_overlap_start *st)
{
	struct poulsback_job *job = e->wait3d[0];
	int r;
	u32 i;
	if (!job || !job->chain_id)
		return;
	r = poulsback_mk_chain_result(&e->mk, job->chain_id);
	if (!st->ta) {
		/* A TA the overlap rules do not admit: unknown state. */
		if (r > 0)
			engine_wedge_locked(e, POULSBACK_ERRSITE(-EIO));
		return;
	}
	if (r < 0) {
		job->chain_id = 0;
		engine_chain_cancel_locked(e);
		return;
	}
	st->ta = false;
	(void)engine_pop_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D);
	if (!r) {
		e->start_ta = job;
		queue_work(e->wq, &e->start_work);
		return;
	}
	engine_chain_install_locked(e, job);
	/* start_work arms the next waiting job */
	for (i = 0; i < POULSBACK_OVERLAP_JOBS_3D && e->wait3d[i]; i++)
		if (!e->wait3d[i]->chain_id) {
			queue_work(e->wq, &e->start_work);
			break;
		}
}

/* ID is JOB's chain id when start_work took it. The interrupt may settle JOB meanwhile, after which
 * it may complete and be freed: its fields are read only under the IRQ lock while start_ta still
 * holds it with that id. */
static bool engine_chain_decided(struct poulsback_engine *e, struct poulsback_job *job, u32 id)
{
	unsigned long irq = poulsback_engine_irq_lock();
	bool decided = e->state != ENGINE_READY || e->start_ta != job || job->chain_id != id ||
		       poulsback_mk_chain_result(&e->mk, id);
	poulsback_engine_irq_unlock(irq);
	return decided;
}

/* JOB, the chained start_ta, decided R. Started (> 0), it leaves start_ta, becomes the TA job and
 * its completions are taken; dropped (< 0), it is returned for a standalone start and stays in
 * start_ta. */
static struct poulsback_job *engine_chain_settle_locked(struct poulsback_engine *e,
							struct poulsback_job *job, int r)
{
	if (r > 0) {
		e->start_ta = NULL;
		engine_chain_install_locked(e, job);
		engine_mk_complete_locked(e);
		job = NULL;
	} else {
		job->chain_id = 0;
		engine_chain_cancel_locked(e);
	}
	engine_twod_arrive_locked(e);
	return job;
}

/* start_work's side of an undecided chained job. The MK decides it in the ring pass its command
 * reaches; no decision within 200 ms is an unknown GPU state (HOLD). The feed of a long 2D job holds
 * the MK for longer than that, so none may be ahead of the command: no job is armed while a 2D job
 * runs or waits (engine_chain_refusal_locked), and none starts while one is armed (run_job,
 * engine_twod_arrive_locked). Returns a dropped job for the caller to start. */
static struct poulsback_job *engine_chain_settle(struct poulsback_engine *e,
						 struct poulsback_job *job, u32 id)
{
	unsigned long irq;
	int r;
	(void)wait_event_timeout(e->mk.wait, engine_chain_decided(e, job, id),
				 msecs_to_jiffies(POULSBACK_MK_TIMEOUT_MS));
	irq = poulsback_engine_irq_lock();
	/* Settled or held meanwhile, or the slot holds another job: not ours. */
	if (e->state != ENGINE_READY || e->start_ta != job ||
	    (job->chain_id && job->chain_id != id)) {
		poulsback_engine_irq_unlock(irq);
		return NULL;
	}
	r = job->chain_id ? poulsback_mk_chain_result(&e->mk, job->chain_id) : -1;
	if (!r) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-ETIMEDOUT));
		poulsback_engine_irq_unlock(irq);
		return NULL;
	}
	job = engine_chain_settle_locked(e, job, r);
	if (job)
		e->start_ta = NULL;
	poulsback_engine_irq_unlock(irq);
	return job;
}

/* From the interrupt: settles a chained start_ta the MK has decided, so that its TA's out-of-memory
 * or fatal event finds it the TA job. */
static void engine_chain_settle_irq_locked(struct poulsback_engine *e)
{
	struct poulsback_job *job = e->start_ta;
	int r;
	if (!job || !job->chain_id)
		return;
	r = poulsback_mk_chain_result(&e->mk, job->chain_id);
	if (r)
		(void)engine_chain_settle_locked(e, job, r);
}

static int engine_dpm_build(const struct poulsback_gpu *gpu, struct sgx_engine_action *actions,
			    size_t *n);

/* Page I of the loaded list's table as before a list's first load; the caller flushes it. */
static void *engine_table_page(struct poulsback_engine *e, u32 i)
{
	u32 *words = page_address(engine_links_page(e, i)), n,
	    page = i * (u32)(PAGE_SIZE / sizeof(u32));

	if (!e->gpu->dpm.links || i >= ENGINE_TABLE_LIVE_PAGES) {
		clear_page(words);
		return words;
	}
	for (n = 0; n < PAGE_SIZE / sizeof(u32); n++, page++)
		words[n] = ((page ? page - 1U : 0xffffU) << 16) |
			   (page == ENGINE_DPM_PAGES - 1U ? 0xffffU : page + 1U);
	return words;
}

/* The loaded list anew, every page of the pool in it: its links as before a list's first load, then
 * the DPM program engine_program runs, which also puts ZLS at its base. Each page only while ready,
 * as the root's clear; a loss keeps the rest. */
static int engine_links_make(struct poulsback_engine *e)
{
	struct sgx_engine_action actions[SGX_ENGINE_DPM_ACTIONS];
	unsigned long irq;
	size_t n;
	int ret;
	u32 i;
	for (i = 0; i < ENGINE_TABLE_LIVE_PAGES; i++) {
		bool ready;
		irq = poulsback_engine_irq_lock();
		ready = e->state == ENGINE_READY;
		if (ready)
			(void)engine_table_page(e, i);
		poulsback_engine_irq_unlock(irq);
		if (!ready)
			return POULSBACK_ERRSITE(-EIO);
		clflush_cache_range(page_address(engine_links_page(e, i)), PAGE_SIZE);
	}
	mb();
	ret = engine_dpm_write(e, REG_DPM_CONTEXT_PB_BASE, ~0U, DPM_PB_SHARED_TA_3D);
	if (!ret)
		ret = engine_dpm_build(e->gpu, actions, &n);
	if (!ret)
		ret = engine_actions_ready(e, actions, n);
	if (!ret)
		e->zls_raised = false;
	return ret;
}

/* Follows L from its head: every page of the pool once, each back link right, up to the tail. The
 * head's back link and the tail's next say nothing. */
static bool engine_links_whole(const struct poulsback_vm_links *l)
{
	u32 at = l->list & 0xffffU, before = 0, word, n;

	for (n = 0; n < POULSBACK_VM_LINK_PAGES; n++)
		clflush_cache_range(page_address(l->pages[n]), PAGE_SIZE);
	for (n = 0; n < ENGINE_DPM_PAGES && at < ENGINE_DPM_PAGES; n++) {
		word = READ_ONCE(((const u32 *)page_address(l->pages[at / 1024U]))[at % 1024U]);
		if (n && word >> 16 != before)
			return false;
		if (n == ENGINE_DPM_PAGES - 1U)
			return at == l->list >> 16 && before == l->previous;
		before = at;
		at = word & 0xffffU;
	}
	return false;
}

static bool engine_links_broken(struct poulsback_engine *e, const struct poulsback_vm_links *l,
				const char *what)
{
	if (!e->links_broken++)
		drm_warn(e->dev, "GPU: %s: %08x, before its tail %u\n", what, l->list, l->previous);
	return false;
}

/* Under POULSBACK_SELFCHECK, walk L to confirm it is whole, and warn once (WHAT names the case) when
 * it is not; a no-op that reports whole when the self-check is off. */
static bool engine_links_recheck(struct poulsback_engine *e, const struct poulsback_vm_links *l,
				 const char *what)
{
	return !POULSBACK_SELFCHECK || engine_links_whole(l) || engine_links_broken(e, l, what);
}

/* Link PAGE of L as memory has it. */
static u32 engine_link(const struct poulsback_vm_links *l, u32 page)
{
	u32 *at = (u32 *)page_address(l->pages[page / 1024U]) + page % 1024U;

	clflush_cache_range(at, sizeof(*at));
	return READ_ONCE(*at);
}

/* Whether L's last two pages name each other in memory, as after the DPM's last store. */
static bool engine_links_stored(const struct poulsback_vm_links *l)
{
	const u32 tail = l->list >> 16;

	return tail < ENGINE_DPM_PAGES && l->previous < ENGINE_DPM_PAGES &&
	       engine_link(l, tail) >> 16 == l->previous &&
	       (engine_link(l, l->previous) & 0xffffU) == tail;
}

/* Notes where the loaded list, L, begins and ends: no DPM context is held, so every page of the pool
 * should be back in it. One that is not whole is made anew before its space's next TA. No event says
 * that the DPM has stored the last link, and the caller turns the entries next, so its end is looked
 * at in memory. */
static void engine_links_note(struct poulsback_engine *e, struct poulsback_vm_links *l)
{
	static const char what[] = "a free list came back broken";
	void __iomem *regs = e->regs;
	bool stored;

	l->list = readl(regs + REG_DPM_FREE_STATUS1);
	l->previous = readl(regs + REG_DPM_FREE_STATUS2) & 0xffffU;
	l->whole = !(readl(regs + REG_DPM_PAGE_STATUS) >> 16) &&
		   !(readl(regs + REG_DPM_GLOBAL_STATUS) >> 16);
	e->links_taken += !l->whole;
	if (!l->whole)
		return;
	if (!engine_links_stored(l)) {
		read_poll_timeout(engine_links_stored, stored, stored, ENGINE_SLEEP_US,
				  ENGINE_LINKS_LATE_US, false, l);
		e->links_late += stored;
		if (!stored) {
			/* a core that was lost meanwhile answers 0 */
			l->whole = READ_ONCE(e->state) == ENGINE_READY &&
				   engine_links_broken(e, l, what);
			return;
		}
	}
	l->whole = engine_links_recheck(e, l, what);
}

static bool engine_links_loaded(const struct poulsback_engine *e,
				const struct poulsback_vm_links *l)
{
	return readl(e->regs + REG_DPM_FREE_STATUS1) == l->list &&
	       !(readl(e->regs + REG_DPM_PAGE_STATUS) >> 16);
}

/* Before a TA of VM that starts alone: no DPM context is held, no TA, raster or 2D job runs, so
 * nothing follows the links while they change. VM's list is still loaded and only shown again, or it
 * is loaded as VM's last TA left it, or made anew. The list of the space that ran before stays with
 * that space. */
static int engine_links_take(struct poulsback_engine *e, struct poulsback_vm *vm)
{
	struct poulsback_vm_links *l = poulsback_vm_links(vm);
	struct poulsback_vm *before = e->links_vm;
	unsigned long irq;
	u64 start, ns;
	bool whole;
	int ret;

	if (before == vm && e->links_shown)
		return 0;
	start = ktime_get_ns();
	if (before)
		engine_links_note(e, poulsback_vm_links(before));
	irq = poulsback_engine_irq_lock();
	if (e->state == ENGINE_READY) {
		if (before != vm) {
			e->links_vm = poulsback_vm_get(vm);
			e->links_shown = false;
		}
		/* the entries are shown before the INVALDC, so a job after it never translates
		 * through the space that ran before */
		engine_links_show_locked(e, true);
		ret = engine_invaldc(e->regs);
	} else {
		ret = POULSBACK_ERRSITE(-EIO);
		/* the note above set before's whole flag from the core's status; a lost core reads
		 * those registers 0, falsely whole, so before's list is not known whole here */
		if (before)
			poulsback_vm_links(before)->whole = false;
	}
	poulsback_engine_irq_unlock(irq);
	if (before != e->links_vm)
		poulsback_vm_put(before);
	whole = l->whole;
	/* what a loss or a power-down finds loaded */
	l->whole = false;
	if (!ret && whole && before == vm) {
		e->links_reshown++;
		return 0;
	}
	if (!ret && whole) {
		ret = engine_dpm_load(e, &engine_dpm_ta, l->list, l->previous, 0, true);
		if (!ret)
			ret = engine_dpm_load(e, &engine_dpm_3d, l->list, l->previous, 0, true);
		if (!ret)
			read_poll_timeout(engine_links_loaded, whole, whole, ENGINE_SLEEP_US,
					  ENGINE_LINKS_LATE_US, false, e, l);
		if (!ret && whole)
			whole = engine_links_recheck(e, l, "the loaded free list is not whole");
	}
	if (!ret && !whole)
		ret = engine_links_make(e);
	if (ret)
		return ret;
	ns = ktime_get_ns() - start;
	if (whole) {
		e->links_switched++;
		e->links_switch_max_ns = max(e->links_switch_max_ns, ns);
	} else {
		e->links_made++;
		e->links_make_max_ns = max(e->links_make_max_ns, ns);
	}
	return 0;
}

/* JOB's TA started beside a raster whose USSE did not drain (ENGINE_DRAIN_LATE: DMS issues again,
 * nothing of the TA program ran). Undoes the start and puts JOB back at the head of the wait, to
 * start alone once no raster runs or waits. DPM_NEXT and DPM_ID are the values before the start. */
static void engine_ta_defer_locked(struct poulsback_engine *e, struct poulsback_job *job,
				   bool mk_armed, u32 dpm_next, u32 dpm_id, bool beside_ro)
{
	struct poulsback_overlap_start st;
	bool fits;
	if (e->state != ENGINE_READY || e->ta_job != job)
		return;
	if (mk_armed)
		engine_mk_abort_ta3d_locked(e);
	e->ta_job = NULL;
	e->ta_in_raster--;
	e->ta_beside_ro -= beside_ro;
	e->dpm_next = dpm_next;
	e->dpm_id = (e->dpm_id & DPM_CONTEXT_DALLOC(1)) | (dpm_id & ~DPM_CONTEXT_DALLOC(1));
	writel(e->dpm_id, e->regs + REG_DPM_CONTEXT_ID);
	job->ta_alone = true;
	if (!engine_push_front_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D, job)) {
		engine_wedge_locked(e, POULSBACK_ERRSITE(-EPROTO));
		return;
	}
	if (!e->ta_deferred++)
		drm_info(
			e->dev,
			"GPU: a TA waits for the raster's end: the 3D's USSE did not drain in %llu ms\n",
			ENGINE_WAIT_US / 1000U);
	fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_TA_DEFERRED,
				       engine_joins_locked(e), engine_ro_locked(e), &st);
	engine_route_locked(e);
	engine_apply_locked(e, fits, &st);
}

/* The overlap rules start a TA only with the TA slot free and no 2D job starting or running, so no
 * scene is split here and JOB had no partial render; a raster may run. */
static void engine_start_ta(struct poulsback_engine *e, struct poulsback_job *job)
{
	void __iomem *regs = e->regs;
	struct poulsback_job *holder;
	unsigned long irq;
	enum engine_root_reason root;
	bool ready, alone, mk_standalone, mk_pipe, dirty, beside_ro = false;
	/* the job may be done and freed once its kick is written or sent */
	u32 dirty_at = 0, dirty_value = 0, serial = job->serial, dpm_next, dpm_id;
	int ret = 0;
	irq = poulsback_engine_irq_lock();
	ready = e->state == ENGINE_READY;
	alone = !e->ready3d[0] && !e->start_raster && !e->raster_job;
	root = engine_root_reason_locked(e, job);
	poulsback_engine_irq_unlock(irq);
	if (alone && ready)
		ret = engine_links_take(e, job->vm);
	/* Back from the reserve only while the TA is idle and no raster frees pages into the list. */
	if (!ret && e->zls_raised && alone && ready) {
		ret = engine_zls(e, engine_zls_base(e));
		e->zls_raised = ret != 0;
	}
	dirty = engine_clear_root(e, job, root, &dirty_at, &dirty_value);
	irq = poulsback_engine_irq_lock();
	if (ret || e->state != ENGINE_READY) {
		engine_start_lost_locked(e, job, &e->ta_job, ret);
		poulsback_engine_irq_unlock(irq);
		return;
	}
	engine_root_count_locked(e, root, dirty, dirty_at, dirty_value);
	/* Beside another job BASE0 already holds the directory (joins). */
	holder = e->raster_job ? e->raster_job : e->start_raster ? e->start_raster : e->ready3d[0];
	dpm_next = e->dpm_next;
	dpm_id = e->dpm_id;
	if (holder) {
		struct poulsback_job *ctx = engine_ctx_holder_locked(e);
		e->ta_in_raster++;
		beside_ro = engine_ro_beside_locked(e);
		e->ta_beside_ro += beside_ro;
		job->dpm = ctx ? !ctx->dpm : e->dpm_next;
	} else {
		writel(poulsback_vm_directory(job->vm), regs + REG_BIF_BASE0);
		job->dpm = e->dpm_next;
	}
	/* the first one alone where no TA runs beside a raster: the TA's program sets up that one */
	e->dpm_next = !job->dpm & (e->gpu->jobs_3d > 1U);
	e->dpm_id = (e->dpm_id & DPM_CONTEXT_DALLOC(1)) | DPM_CONTEXT_ALLOC_LS(job->dpm);
	writel(e->dpm_id, regs + REG_DPM_CONTEXT_ID);
	e->ta_job = job;
	engine_route_locked(e);
	mk_standalone = !holder && e->mk.ready;
	mk_pipe = holder && holder == e->raster_job && !e->start_raster && !e->ready3d[0] &&
		  !holder->query_mask && e->mk.ready;
	if (mk_standalone || mk_pipe) {
		u32 raster_dpm_id, ta3d_expect, expect_r3d_seq = e->mk.r3d_seen_seq + 1U;
		bool notify_waiter;
		engine_mk_arm_ta3d_locked(e, job, &raster_dpm_id, &ta3d_expect, &notify_waiter);
		poulsback_engine_irq_unlock(irq);
		if (mk_pipe)
			ret = engine_ta_program_setup(e, job, true);
		if (!ret) {
			/* Only while the arm still owns the MK TA (a loss clears mk.ready). */
			if (notify_waiter) {
				irq = poulsback_engine_irq_lock();
				if (e->ta_job == job && e->mk.ta3d_active)
					(void)poulsback_mk_request_ta_notify(&e->mk, ta3d_expect);
				poulsback_engine_irq_unlock(irq);
			}
			if (!(mk_pipe ? poulsback_mk_enqueue_pipe_ta3d(
						&e->mk, READ_ONCE(e->state) == ENGINE_READY, job,
						raster_dpm_id, expect_r3d_seq)
				      : poulsback_mk_enqueue_ta3d(
						&e->mk, READ_ONCE(e->state) == ENGINE_READY, job,
						raster_dpm_id))) {
				poulsback_transition(POULSBACK_TRANSITION_TA_START, serial,
						     mk_pipe ? POULSBACK_TRANSITION_MK_PIPE
							     : POULSBACK_TRANSITION_MK);
				return;
			}
		}
		irq = poulsback_engine_irq_lock();
		if (e->state != ENGINE_READY) {
			poulsback_engine_irq_unlock(irq);
			return;
		}
		if (ret == ENGINE_DRAIN_LATE) {
			engine_ta_defer_locked(e, job, true, dpm_next, dpm_id, beside_ro);
			poulsback_engine_irq_unlock(irq);
			return;
		}
		if (ret) {
			engine_wedge_locked(e, ret);
			poulsback_engine_irq_unlock(irq);
			return;
		}
		engine_mk_abort_ta3d_locked(e);
		if (mk_pipe) {
			poulsback_engine_irq_unlock(irq);
			ret = engine_actions_ready(e, job->ta + job->ta_count - 1, 1);
			if (ret)
				engine_wedge(e, ret);
			else
				poulsback_transition(POULSBACK_TRANSITION_TA_START, serial,
						     POULSBACK_TRANSITION_HOST);
			return;
		}
	}
	poulsback_engine_irq_unlock(irq);
	ret = engine_ta_program(e, job, holder != NULL);
	if (ret == ENGINE_DRAIN_LATE) {
		irq = poulsback_engine_irq_lock();
		engine_ta_defer_locked(e, job, false, dpm_next, dpm_id, beside_ro);
		poulsback_engine_irq_unlock(irq);
	} else if (ret)
		engine_wedge(e, ret);
	else
		poulsback_transition(POULSBACK_TRANSITION_TA_START, serial,
				     POULSBACK_TRANSITION_HOST);
}

static void engine_start_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, start_work);
	unsigned long irq = poulsback_engine_irq_lock();
	struct poulsback_job *job = e->start_ta;
	u64 start = ktime_get_ns();
	u32 chain_id = job ? job->chain_id : 0;
	/* Queued before raster_work got the rest of a raster's program: behind it. */
	if (e->raster_next) {
		queue_work(e->wq, &e->start_work);
		poulsback_engine_irq_unlock(irq);
		return;
	}
	/* A chained job keeps its slot (and BANK0.TA) until its decision. */
	if (!chain_id)
		e->start_ta = NULL;
	poulsback_engine_irq_unlock(irq);
	if (chain_id)
		job = engine_chain_settle(e, job, chain_id);
	if (job)
		job->ta_start_ns = start;
	if (job)
		engine_start_ta(e, job);
	engine_chain_arm(e);
	engine_add_ns(&e->run_ns, start);
}

static void engine_wake_locked(struct poulsback_engine *e);
static void engine_power_work(struct work_struct *work);

/* Runs under the fence lock both fences share. */
static void engine_clipped_done(struct dma_fence *prev, struct dma_fence_cb *cb)
{
	dma_fence_signal_locked(container_of(cb, struct poulsback_job, clip_cb)->done);
}

/* sched2d's bound on running jobs, under twod_limit_lock: 1 without a ready MK or while any pushed
 * 2D job waits on another context's fence, whichever context pushed last: a push of one client must
 * not lift another's blocked job's bound. drm_sched still runs a job only after its dependencies;
 * the bound decides how early poulsback-2d wakes. */
static void engine_twod_limit_locked(struct poulsback_engine *e)
{
	bool one = !mk || (!e->mk.ready && !e->off) || e->twod_blocked;

	poulsback_sched_bound(&e->sched2d, one ? 1U : POULSBACK_MK_BUF_SLOTS);
}

static void engine_twod_unblock(struct poulsback_engine *e, struct poulsback_job *job)
{
	if (!e || !job->push_blocked)
		return;
	spin_lock(&e->twod_limit_lock);
	job->push_blocked = false;
	e->twod_blocked--;
	engine_twod_limit_locked(e);
	spin_unlock(&e->twod_limit_lock);
}

static struct dma_fence *engine_run_job(struct drm_sched_job *sched_job)
{
	struct poulsback_job *job = container_of(sched_job, struct poulsback_job, base);
	struct poulsback_engine *e = READ_ONCE(engine);
	struct poulsback_job *direct_twod = NULL, *chain_twod = NULL, *direct_ta = NULL;
	struct poulsback_overlap_start st;
	struct dma_fence *done, *prev = NULL;
	unsigned long irq;
	u32 ta_notify_expect = 0U;
	bool fits = true, want_ta_notify = false;
	bool failed = false, tail;
	u32 wakes, recoveries;
	poulsback_transition(POULSBACK_TRANSITION_RUN, job->serial, 0);
	engine_twod_unblock(e, job);
	/* Until it arrives under the IRQ lock the job is not on the GPU, and its timeout puts it back
	 * (engine_timedout_job). */
	wakes = READ_ONCE(e->power_wakes);
	recoveries = READ_ONCE(e->recoveries);
	WRITE_ONCE(job->waking, true);
	wait_event(e->recover_wait, READ_ONCE(e->state) != ENGINE_RECOVERING);
	if (e->state != ENGINE_READY || sched_job->s_fence->finished.error) {
		WRITE_ONCE(job->waking, false);
		return ERR_PTR(e->state != ENGINE_READY ? -EIO : -ECANCELED);
	}
	done = job->spare;
	job->spare = NULL;
	__module_get(THIS_MODULE);
	atomic_inc(&e->fences);
	dma_fence_init(done, &engine_fence_ops, &e->fence_lock, e->fence_context + job->twod,
		       ++e->seqno[job->twod]);
	WRITE_ONCE(job->done, done);
	if (job->twod && !job->count) {
		/* Every operation was clipped away: done once the 2D jobs ahead are, so that its fence never
		 * stands in a reservation for a running job. */
		WRITE_ONCE(job->waking, false);
		rcu_read_lock();
		prev = READ_ONCE(e->last2d);
		prev = prev ? dma_fence_get_rcu(prev) : NULL;
		rcu_read_unlock();
		WRITE_ONCE(e->last2d, done);
		if (!prev || dma_fence_add_callback(prev, &job->clip_cb, engine_clipped_done))
			dma_fence_signal(done);
		dma_fence_put(prev);
		return dma_fence_get(done);
	}

	/* power_lock across the wake and the job's arrival: the idle power-down either ran before (the job
	 * wakes the SGX) or sees the job. */
	mutex_lock(&e->power_lock);
	cancel_delayed_work(&e->power_work);
	engine_qos_busy(e);
	if (e->off && e->state == ENGINE_READY)
		engine_wake_locked(e);
	/* The timer ran through a wake or a recovery since run_job began: from here the job's 2 s count.
	 * No earlier job of this scheduler is on the GPU: a power-down needs both schedulers idle, and a
	 * recovery lost every job in the engine. */
	if (e->power_wakes != wakes || e->recoveries != recoveries)
		drm_sched_resume_timeout(sched_job->sched, sched_job->sched->timeout);
	irq = poulsback_engine_irq_lock();
	WRITE_ONCE(job->waking, false);
	if (e->state == ENGINE_READY && e->mk.ready)
		engine_mk_complete_locked(e);
	if (e->state != ENGINE_READY) {
		engine_lose_job_locked(e, job);
		failed = !job->held;
	} else if (engine_recover_held_locked(e, job->vm)) {
		engine_fail_job_locked(e, job);
		failed = true;
	} else if (job->twod) {
		bool mk_eligible = engine_twod_mk_eligible(e, job);
		if (mk_eligible && e->mk.twod_active && e->mk.twod_chain_ready && e->job2d &&
		    !e->start2d && !e->wait2d[0] && !e->wait3d[0] && job->vm == e->job2d->vm) {
			u32 c = 0;
			while (c < POULSBACK_MK_BUF_SLOTS - 1U && e->chain2d[c])
				c++;
			if (c < POULSBACK_MK_BUF_SLOTS - 1U) {
				job->fed = job->count;
				job->run_start_ns = ktime_get_ns();
				e->chain2d[c] = job;
				chain_twod = job;
			}
		}
		if (!chain_twod) {
			u32 i = 0, limit = mk ? POULSBACK_MK_BUF_SLOTS : 1U;
			while (i < limit && e->wait2d[i])
				i++;
			fits = i < limit;
			if (fits) {
				e->wait2d[i] = job;
				/* While chained TAs may start, it arrives after them (engine_twod_arrive_locked). */
				if (i == 0U && !e->ov.wait2d && !e->ov.run2d &&
				    !engine_chain_armed_locked(e)) {
					fits = poulsback_overlap_event(
						&e->ov, POULSBACK_OVERLAP_ARRIVE2D,
						engine_joins_locked(e), engine_ro_locked(e), &st);
					if (!fits) {
						e->wait2d[0] = NULL;
					} else if (st.twod && mk_eligible && e->wait2d[0] == job) {
						direct_twod = engine_pop_job_locked(
							e->wait2d, POULSBACK_MK_BUF_SLOTS);
					} else {
						engine_apply_locked(e, fits, &st);
					}
				}
				if (fits && e->wait2d[0] == job && e->mk.ta3d_active) {
					ta_notify_expect = e->mk.ta3d_expect;
					want_ta_notify = true;
				}
			}
		}
	} else {
		u32 i = 0;
		while (i < POULSBACK_OVERLAP_JOBS_3D && e->wait3d[i])
			i++;
		fits = i < POULSBACK_OVERLAP_JOBS_3D;
		if (fits) {
			e->wait3d[i] = job;
			fits = poulsback_overlap_event(&e->ov, POULSBACK_OVERLAP_ARRIVE3D,
						       engine_joins_locked(e), engine_ro_locked(e),
						       &st);
			if (!fits)
				e->wait3d[i] = NULL;
			else
				e->jobs3d_max =
					max(e->jobs3d_max, (u32)(e->ov.wait3d + e->ov.ta +
								 e->ov.ready + e->ov.raster));
		}
		if (fits && st.ta && e->mk.ready && e->wait3d[0] == job && !e->raster_job &&
		    !e->ready3d[0] && !e->start_raster && !e->zls_raised) {
			direct_ta = engine_pop_job_locked(e->wait3d, POULSBACK_OVERLAP_JOBS_3D);
		} else {
			engine_apply_locked(e, fits, &st);
			if (fits && e->wait3d[0] == job && e->mk.ta3d_active) {
				ta_notify_expect = e->mk.ta3d_expect;
				want_ta_notify = true;
			}
		}
	}
	if (!fits && !job->held)
		engine_hold_job_locked(e, job);
	/* A job that took no slot has no completion to queue the idle work engine_qos_busy cancelled. */
	if (failed || job->held)
		engine_qos_idle(e);
	/* A lost job's fence signalled at once, out of order: never a clipped job's predecessor. */
	if (job->twod && !job->held && !failed)
		WRITE_ONCE(e->last2d, done);
	/* In the section that saw the waiter: if the apply above lost the engine, mk.ready is clear and
	 * nothing is stored. */
	if (want_ta_notify && poulsback_mk_request_ta_notify(&e->mk, ta_notify_expect))
		engine_mk_promote_ta_locked(e, false);
	/* What follows writes registers and MK words outside the lock: a recovery's reset waits for it. */
	tail = e->state == ENGINE_READY;
	e->tails += tail;
	poulsback_engine_irq_unlock(irq);
	mutex_unlock(&e->power_lock);
	if (chain_twod) {
		u64 start = ktime_get_ns();
		u32 count = chain_twod->count;
		mb();
		if (poulsback_mk_enqueue_twod(&e->mk, READ_ONCE(e->state) == ENGINE_READY,
					      chain_twod->words, count, chain_twod->expected)) {
			engine_wedge(e, POULSBACK_ERRSITE(-EIO));
		} else {
			irq = poulsback_engine_irq_lock();
			e->twod_words += count;
			e->twod_ns += ktime_get_ns() - start;
			poulsback_engine_irq_unlock(irq);
		}
	} else if (direct_twod) {
		u64 start = ktime_get_ns();
		direct_twod->run_start_ns = start;
		if (!engine_start2d(e, direct_twod, true)) {
			if (engine_feed_twod_mk(e, direct_twod, start))
				engine_twod_drain_waiters(e);
			else
				queue_work(e->wq2d, &e->twod_work);
		}
	} else if (direct_ta) {
		u64 start = ktime_get_ns();
		direct_ta->ta_start_ns = start;
		engine_start_ta(e, direct_ta);
		engine_add_ns(&e->run_ns, start);
	}
	if (!job->twod)
		engine_chain_arm(e);
	if (tail) {
		irq = poulsback_engine_irq_lock();
		e->tails--;
		poulsback_engine_irq_unlock(irq);
		if (READ_ONCE(e->state) == ENGINE_RECOVERING)
			wake_up_all(&e->recover_wait);
	}
	return dma_fence_get(done);
}

/* On a core without an event for a fault the 3D timer comes every ENGINE_FAULT_LOOK_MS. True while
 * the job goes on: its 2 s last and no fault stands. They count from one period before the first look,
 * and only once run_job has brought the job into the engine. */
static bool engine_look_early_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	u64 now;

	if (e->gpu->events2 || job->twod)
		return false;
	if (READ_ONCE(job->waking))
		return true;
	now = ktime_get_ns();
	if (!job->due_ns)
		job->due_ns =
			now + (u64)(ENGINE_JOB_TIMEOUT_MS - ENGINE_FAULT_LOOK_MS) * NSEC_PER_MSEC;
	return now < job->due_ns && !engine_fault_silent_locked(e);
}

/* On such a core: whether an event of the host's stands. Its handler may be waiting for the lock. */
static bool engine_event_stands_locked(struct poulsback_engine *e)
{
	return !e->gpu->events2 && e->state == ENGINE_READY && !e->off &&
	       (readl(e->regs + REG_EVENT_STATUS) & engine_host_enable_mask(e));
}

/* On such a core every look also serves the microkernel's event if it still stands: left behind, it would
 * refuse sleep and might hold back every later interrupt. It is no sign that the job stands still, so
 * it costs the job neither its 2 s nor one of its missed events. False when serving it lost the
 * engine. */
static bool engine_mk_answer_locked(struct poulsback_engine *e)
{
	if (e->gpu->events2 || e->state != ENGINE_READY || !e->mk.ready ||
	    !(readl(e->regs + REG_EVENT_STATUS) & EV_SW_EVENT))
		return true;
	e->irqs_missed++;
	drm_err(e->dev, "GPU: the microkernel's event raised no interrupt, served at a look\n");
	engine_irq(e->dev, EV_SW_EVENT, readl(e->regs + REG_EVENT_STATUS2));
	return e->state == ENGINE_READY;
}

/* On a core without an event for a fault, which nothing but a job's timeout finds, the timeout also
 * looks for an event of the host's that raised no interrupt. True when it served one: the job has
 * another 2 s. One that asks for more than ENGINE_IRQS_MISSED_MAX hangs. */
static bool engine_irq_missed_locked(struct poulsback_engine *e, struct poulsback_job *job)
{
	u32 status1;

	if (e->gpu->events2 || job->irqs_missed == ENGINE_IRQS_MISSED_MAX ||
	    e->state != ENGINE_READY || e->off || engine_fault_silent_locked(e))
		return false;
	status1 = readl(e->regs + REG_EVENT_STATUS) & engine_host_enable_mask(e);
	if (!status1)
		return false;
	e->irqs_missed++;
	job->irqs_missed++;
	job->due_ns = 0;
	drm_err(e->dev, "GPU: event %08x raised no interrupt, served at a job's timeout\n",
		status1);
	engine_irq(e->dev, status1, readl(e->regs + REG_EVENT_STATUS2));
	return e->state == ENGINE_READY;
}

/* A look before the job's 2 s are over is no timeout yet (engine_look_early_locked). Three timeouts
 * are spurious: a job whose fence signalled, also between the two looks at it; a 2D
 * job that is not yet the running one (it waits behind a TA pass, which its own timeout covers); a
 * job run_job has not brought into the engine yet (a wake or a recovery runs). Such a job goes back
 * to the head of the pending list, which the scheduler's timeout work took it from, and the timer
 * runs again or cleanup frees it. Any other timeout is a loss. */
static enum drm_gpu_sched_stat engine_timedout_job(struct drm_sched_job *sched_job)
{
	struct poulsback_job *job = container_of(sched_job, struct poulsback_job, base);
	struct poulsback_engine *e = READ_ONCE(engine);
	bool waits = false, known;
	if (e) {
		unsigned long irq = poulsback_engine_irq_lock();
		if (engine_event_stands_locked(e)) {
			/* Leaves one whose handler is on its way to the handler. */
			poulsback_engine_irq_unlock(irq);
			usleep_range(1000, 2000);
			irq = poulsback_engine_irq_lock();
		}
		waits = engine_mk_answer_locked(e) &&
			(engine_look_early_locked(e, job) || engine_irq_missed_locked(e, job));
		known = engine_job_known(e, job);
		waits = waits || (job->twod && e->state == ENGINE_READY && e->job2d != job) ||
			READ_ONCE(job->waking);
		poulsback_engine_irq_unlock(irq);
	} else {
		known = engine_job_known(NULL, job);
	}
	/* After a loss that a recovery takes the job goes back too: cleanup frees it once it finished,
	 * keeping a held job's references. After a HOLD nothing is freed. */
	if (!waits && !known && e)
		known = !engine_spm_timeout(e, job) || READ_ONCE(e->state) != ENGINE_WEDGED;
	return waits || known ? poulsback_sched_requeue(sched_job) : DRM_GPU_SCHED_STAT_RESET;
}

static void engine_free_job(struct drm_sched_job *sched_job)
{
	struct poulsback_job *job = container_of(sched_job, struct poulsback_job, base);
	engine_twod_unblock(READ_ONCE(engine), job);
	engine_metrics_job(job);
	drm_sched_job_cleanup(sched_job);
	/* A held job's buffers, scene and address space stay referenced; after a recovery (no HOLD freezes
	 * the admission) they no longer count as reclaimable. */
	if (!job->held)
		poulsback_job_release(job);
	else if (!poulsback_vm_frozen())
		poulsback_job_retain(job);
}

static const struct drm_sched_backend_ops engine_sched_ops = {
	.run_job = engine_run_job,
	.timedout_job = engine_timedout_job,
	.free_job = engine_free_job,
};

/* Two divisions: UNIT times the count may not fit u32. */
static u64 engine_avg(u64 sum, u32 count, u32 unit)
{
	return count ? div_u64(div_u64(sum, count), unit) : 0;
}

static void engine_show_regs(struct seq_file *m, const struct poulsback_engine *e, const char *name,
			     const u32 *offset)
{
	seq_printf(m, " %s", name);
	for (; *offset; offset++)
		seq_printf(m, " %08x", readl(e->regs + *offset));
}

static int engine_show(struct seq_file *m, void *unused)
{
	struct poulsback_engine *e = m->private;
	const struct poulsback_gpu *gpu = e->gpu;
	const u32 *later = e->rasters_later;
	void __iomem *regs = e->regs;
	static const char *const states[] = {"down", "ready", "wedged", "recovering"};
	u32 kept_maps, kept_spaces, fb[5], pt[6], submits, twod_submits, i;
	u64 kept_bytes, submit_ns, run_ns, raster_ns, phase[POULSBACK_SUBMIT_PHASES], bos;
	u64 twod_submit_ns, twod_ns;
	unsigned long irq;
	mutex_lock(&engine_lock);
	mutex_lock(&e->power_lock);
	irq = poulsback_engine_irq_lock();
	submits = e->submits;
	submit_ns = e->submit_ns;
	run_ns = e->run_ns;
	raster_ns = e->raster_ns;
	memcpy(phase, e->submit_phase_ns, sizeof(phase));
	bos = e->submit_bos;
	twod_submits = e->twod_submits;
	twod_submit_ns = e->twod_submit_ns;
	twod_ns = e->twod_ns;
	poulsback_engine_irq_unlock(irq);
	seq_printf(m, "jobs %u oom_resumes %u zls_raised %u ta_pages %u max %u\n", e->jobs,
		   e->oom_resumes, e->zls_raised, e->ta_pages, e->ta_pages_max);
	engine_spm_show(m, e);
	seq_printf(m, "cpu_us_per_job submit %llu run %llu raster %llu (submits %u)\n",
		   engine_avg(submit_ns, submits, 1000), engine_avg(run_ns, e->jobs, 1000),
		   engine_avg(raster_ns, e->jobs, 1000), submits);
	seq_printf(
		m,
		"submit_us_per_job begin %llu resolve %llu build %llu push %llu bos_per_job %llu\n",
		engine_avg(phase[POULSBACK_SUBMIT_BEGIN], submits, 1000),
		engine_avg(phase[POULSBACK_SUBMIT_RESOLVE], submits, 1000),
		engine_avg(phase[POULSBACK_SUBMIT_BUILD], submits, 1000),
		engine_avg(phase[POULSBACK_SUBMIT_PUSH], submits, 1000),
		engine_avg(bos, submits, 1));
	seq_printf(
		m,
		"twod jobs %u submits %u words %u irqs %u busy_waits %u cpu_us_per_job submit %llu run %llu\n",
		e->twod_jobs, twod_submits, e->twod_words, e->twod_irqs, e->twod_busy_waits,
		engine_avg(twod_submit_ns, twod_submits, 1000),
		engine_avg(twod_ns, e->twod_jobs, 1000));
	seq_printf(
		m,
		"polls tpc_flush count %u late %u max_ns %u usse_drain count %u slept %u max_ns %u"
		" dpm_load count %u slept %u max_ns %u\n",
		e->tpc_wait.count, e->tpc_wait.late, e->tpc_wait.max_ns, e->usse_wait.count,
		e->usse_wait.slept, e->usse_wait.max_ns, e->dpm_wait.count, e->dpm_wait.slept,
		e->dpm_wait.max_ns);
	seq_printf(m,
		   "rasters_now %u rest %u later ta %u split %u busy %u table %u mk %u turn %u\n",
		   e->rasters_now, e->rasters_rest, later[ENGINE_RASTER_TA],
		   later[ENGINE_RASTER_SPLIT], later[ENGINE_RASTER_BUSY],
		   later[ENGINE_RASTER_TABLE], later[ENGINE_RASTER_MK], later[ENGINE_RASTER_TURN]);
	if (gpu->raster_busy[1])
		seq_printf(m, "raster_late count %u max_us %u\n", e->raster_late,
			   e->raster_late_max_us);
	poulsback_vm_kept(&kept_maps, &kept_bytes, &kept_spaces);
	seq_printf(m, "state %s error %d bringup_us %llu irqs %u\n", states[e->state], e->error,
		   div_u64(e->bringup_ns, 1000), e->irqs);
	/* Software state only, no modeset, GTT or admission lock. fb_pending: destroyed framebuffers
	 * neither freed nor held; signed, as the counts are not read as one snapshot. */
	poulsback_framebuffer_counts(fb);
	seq_printf(
		m,
		"lost held %u kept_maps %u kept_bytes %llu kept_spaces %u held_bytes %llu fb_held %u fb_pending %d\n",
		e->held, kept_maps, kept_bytes, kept_spaces, poulsback_bo_held_bytes(), fb[4],
		(int)(fb[1] - fb[3] - fb[4]));
	seq_printf(m, "recovery enabled %d recoveries %u failures %u storms %u absorbed %u",
		   gpu_recovery, e->recoveries, e->recover_failures, e->recover_storms,
		   e->recover_absorbed);
	seq_printf(m, " failed_jobs %u retained %u cause %d ret %d late %d", e->recover_failed,
		   e->retained, e->recover_cause, e->recover_ret, e->recover_late);
	seq_printf(
		m,
		" pending %u drain %u drain_total %u spank_clears %u reset_us %llu total_us %llu",
		e->recover_pending, e->recover_drain, e->recover_drain_total,
		e->recover_spank_clears, div_u64(e->recover_reset_ns, 1000),
		div_u64(e->recover_total_ns, 1000));
	seq_printf(m, " spaces %u ceilings %u\n", e->recover_spaces, e->recover_ceilings);
	for (i = 0; i < min(e->recover_drain, ENGINE_RESET_FAULTS); i++)
		seq_printf(m, "recovery drain %u stat %08x addr %08x\n", i,
			   e->recover_fault_stat[i], e->recover_fault_addr[i]);
	if (e->recoveries || e->recover_failures) {
		seq_puts(m, "recovery regs");
		for (i = 0; i < ENGINE_RESET_SNAP; i++)
			seq_printf(m, " %03x=%08x", engine_reset_snap_reg(e, i), e->recover_pre[i]);
		seq_puts(m, "\n");
	}
	seq_printf(
		m,
		"power off %u downs %u wakes %u kept_on %u wake_us avg %llu max %llu idle_off_ms %d\n",
		e->off, e->power_downs, e->power_wakes, e->power_refusals,
		engine_avg(e->wake_ns, e->power_wakes, 1000), div_u64(e->wake_ns_max, 1000),
		engine_idle_off_ms(e));
	seq_printf(m, "last_event %08x %08x fault %08x at %08x\n", e->last_event1, e->last_event2,
		   e->fault_stat, e->fault_addr);
	if (e->fault_stat)
		seq_printf(m, "fault_cause %s\n", engine_fault_cause(gpu, e->fault_stat));
	seq_printf(m, "mk_protect_faults %u\nfaults %u irqs_missed %u\n", e->mk_protect_faults,
		   e->faults, e->irqs_missed);
	seq_printf(m,
		   "root skips %u clears first_use %u partial %u oom_abort %u recovery %u other %u"
		   " violations %u\n",
		   e->root_skips, e->root_clears[ENGINE_ROOT_FIRST_USE],
		   e->root_clears[ENGINE_ROOT_PARTIAL], e->root_clears[ENGINE_ROOT_OOM_ABORT],
		   e->root_clears[ENGINE_ROOT_RECOVERY], e->root_clears[ENGINE_ROOT_OTHER],
		   e->root_violations);
	seq_printf(m,
		   "dpm_lists switched %u max_ns %llu made %u max_ns %llu shown_again %u taken %u"
		   " broken %u late %u\n",
		   e->links_switched, e->links_switch_max_ns, e->links_made, e->links_make_max_ns,
		   e->links_reshown, e->links_taken, e->links_broken, e->links_late);
	/* The lines below read the SGX's registers. */
	if (e->off)
		goto unlock;
	seq_printf(m, "overlap twod_in_raster %u ta_beside_3d %u ta_deferred %u base1 %08x\n",
		   e->overlapped, e->ta_in_raster, e->ta_deferred, readl(regs + REG_BIF_BASE1));
	seq_printf(m, "bank0 %08x base0 %08x base15 %08x directory %08x\n",
		   readl(regs + REG_BIF_BANK0), readl(regs + REG_BIF_BASE0),
		   readl(regs + REG_BIF_BASE15),
		   e->directory ? (u32)page_to_phys(e->directory) : 0);
	seq_printf(m, "host_enable %08x %08x event %08x %08x\n", readl(regs + REG_HOST_ENABLE),
		   readl(regs + REG_HOST_ENABLE2), readl(regs + REG_EVENT_STATUS),
		   readl(regs + REG_EVENT_STATUS2));
	seq_printf(m, "dpm 620 %08x 624 %08x 628 %08x 668 %08x\n",
		   readl(regs + REG_DPM_TA_THRESHOLD), readl(regs + REG_DPM_ZLS_THRESHOLD),
		   readl(regs + REG_DPM_GLOBAL_LIST), readl(regs + REG_DPM_PDS_THRESHOLD));
	seq_printf(m, "dpm context_id %08x (shadow %08x, next TA %u) pb_base %08x pages %08x\n",
		   readl(regs + REG_DPM_CONTEXT_ID), e->dpm_id, e->dpm_next,
		   readl(regs + REG_DPM_CONTEXT_PB_BASE), readl(regs + REG_DPM_PAGE_STATUS));
	irq = poulsback_engine_irq_lock(); /* the loaded list's space may change and go */
	engine_pt_read(e, pt);
	poulsback_engine_irq_unlock(irq);
	seq_printf(
		m,
		"diag isp_depthsort %08x dpm_pt 0 1 %u %u %u %u boot %08x %08x %08x %08x %08x %08x "
		"now %08x %08x %08x %08x %08x %08x\n",
		readl(regs + 0x4e8), ENGINE_DPM_PAGES - 2U, ENGINE_DPM_PAGES - 1U, ENGINE_DPM_PAGES,
		ENGINE_DPM_PAGES + 1U, e->pt_boot[0], e->pt_boot[1], e->pt_boot[2], e->pt_boot[3],
		e->pt_boot[4], e->pt_boot[5], pt[0], pt[1], pt[2], pt[3], pt[4], pt[5]);
	seq_printf(m, "req twod %08x ta %08x 3d %08x pds %08x\ncore_id %08x revision %08x\n",
		   engine_read(e, REG_TWOD_REQ_BASE), readl(regs + REG_TA_REQ_BASE),
		   readl(regs + REG_3D_REQ_BASE), readl(regs + REG_PDS_EXEC_BASE),
		   readl(regs + gpu->reg_core_id), readl(regs + gpu->reg_core_revision));
	seq_printf(m, "twod blit_status %08x socif %08x\n", engine_read(e, REG_TWOD_BLIT_STATUS),
		   engine_read(e, REG_TWOD_SOCIF));
	seq_printf(m, "use dms %08x", readl(regs + REG_DMS_CTRL));
	engine_show_regs(m, e, "dm_slot", gpu->use_slots);
	engine_show_regs(m, e, "serv_pixel", gpu->use_pixel);
	seq_printf(m, " pds %08x use_moe %08x\n", readl(regs + REG_PDS), readl(regs + REG_USE_MOE));
unlock:
	mutex_unlock(&e->power_lock);
	mutex_unlock(&engine_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(engine);

static int engine_memory(struct poulsback_engine *e)
{
	static const u32 area_va[2] = {POULSBACK_VM_PARAM_VA, POULSBACK_VM_TABLE_VA};
	static const u32 area_pages[2] = {ENGINE_DPM_PAGES, ENGINE_TABLE_PAGES};
	u32 area, i, t = 0, *dir, *table, word;
	/* directory and tables below 4 GiB: BIF_BASE15 and a PDE hold 32 bits */
	e->directory = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	if (!e->directory)
		return -ENOMEM;
	dir = page_address(e->directory);
	for (area = 0; area < 2; area++) {
		e->dpm[area] = poulsback_colour_alloc_pages(area == 0 ? POULSBACK_COLOUR_DPM
								      : POULSBACK_COLOUR_NONE,
							    area_pages[area], POULSBACK_VM_GFP);
		if (!e->dpm[area])
			return -ENOMEM;
		for (i = 0; i < area_pages[area]; i++)
			clflush_cache_range(page_address(e->dpm[area][i]), PAGE_SIZE);
		for (i = 0; i < ENGINE_AREA_TABLES(area_pages[area]); i++, t++) {
			u32 j;
			e->tables[t] = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
			if (!e->tables[t])
				return -ENOMEM;
			table = page_address(e->tables[t]);
			for (j = 0; j < 1024 && i * 1024 + j < area_pages[area]; j++)
				if (poulsback_vm_pte(page_to_phys(e->dpm[area][i * 1024 + j]), 0,
						     &table[j]))
					return POULSBACK_ERRSITE(-EFAULT);
			clflush_cache_range(table, PAGE_SIZE);
			if (poulsback_vm_pde(page_to_phys(e->tables[t]), &word))
				return POULSBACK_ERRSITE(-EFAULT);
			e->table_index[t] = poulsback_vm_pde_index(area_va[area]) + i;
			e->table_pde[t] = word;
			dir[e->table_index[t]] = word;
		}
	}
	memcpy(e->link_ptes, page_address(e->tables[ENGINE_LINK_TABLE]), sizeof(e->link_ptes));
	poulsback_mk_link(&e->mk, e->directory);
	clflush_cache_range(dir, PAGE_SIZE);
	/* The core reset's directory and table (all invalid) and dummy page. */
	if (!gpu_recovery)
		return 0;
	e->reset_pd = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	e->reset_pt = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	e->reset_page = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	if (!e->reset_pd || !e->reset_pt || !e->reset_page)
		return -ENOMEM;
	clflush_cache_range(page_address(e->reset_pd), PAGE_SIZE);
	clflush_cache_range(page_address(e->reset_pt), PAGE_SIZE);
	clflush_cache_range(page_address(e->reset_page), PAGE_SIZE);
	return 0;
}

/* The banks that no task of ours names point at address 0, which no directory maps. */
static int engine_code_banks(const struct poulsback_gpu *gpu, void __iomem *regs)
{
	u32 w, dm;
	for (w = 0; gpu->code_banks.unused >> w; w++)
		if (gpu->code_banks.unused >> w & 1U)
			writel(0, regs + REG_USE_CODE_BASE0 + 4 * w);
	for (w = 0; w < gpu->code_banks.windows; w++)
		for (dm = 0; dm < 2; dm++) {
			struct sgx_use_code_bank_input in = {
				.bank_index = poulsback_gpu_code_bank(gpu, w, dm),
				.data_master = dm,
				.code_va_bytes = POULSBACK_VM_CODE_VA + w * POULSBACK_VM_CODE_BANK,
				.code_size_bytes = 8,
				.entry_va_bytes = POULSBACK_VM_CODE_VA + w * POULSBACK_VM_CODE_BANK,
			};
			struct sgx_use_code_bank_projection bank;
			if (sgx_use_code_bank_project(&in, &bank) != SGX_USE_CODE_BANK_OK)
				return POULSBACK_ERRSITE(-EINVAL);
			writel(bank.register_word, regs + bank.register_offset_bytes);
		}
	writel(POULSBACK_VM_PDS_EXEC_BASE, regs + REG_PDS_EXEC_BASE);
	return 0;
}

/* The parameter pool is not cleared: the DPM hands its pages out again uncleared while running
 * anyway (the TA writes before the raster reads), and clearing 32 MiB would delay every wake. */
static void engine_fill_tables(struct poulsback_engine *e)
{
	u32 i;
	for (i = 0; i < ENGINE_TABLE_PAGES; i++)
		clflush_cache_range(engine_table_page(e, i), PAGE_SIZE);
}

static void engine_recover_work(struct work_struct *work);

/* The memory half of bring-up: nothing touches the SGX. A refusal undoes all but the memory, which
 * engine_free_memory frees. */
static int engine_alloc(struct poulsback_engine *e)
{
	int ret = engine_memory(e);
	if (ret)
		return ret;
	e->wq = alloc_ordered_workqueue("poulsback-engine", WQ_HIGHPRI);
	e->wq2d = alloc_ordered_workqueue("poulsback-engine-2d", WQ_HIGHPRI);
	if (!e->wq || !e->wq2d) {
		ret = -ENOMEM;
		goto queues;
	}
	INIT_WORK(&e->start_work, engine_start_work);
	INIT_WORK(&e->raster_work, engine_raster_work);
	INIT_WORK(&e->oom_work, engine_oom_work);
	INIT_WORK(&e->ta_end_work, engine_ta_end_work);
	INIT_DELAYED_WORK(&e->idle_work, engine_idle_work);
	INIT_WORK(&e->twod_work, engine_twod_work);
	INIT_WORK(&e->recover_work, engine_recover_work);
	init_waitqueue_head(&e->recover_wait);
	INIT_DELAYED_WORK(&e->qos_relax, engine_qos_relax);
	mutex_init(&e->qos_lock);
	INIT_DELAYED_WORK(&e->power_work, engine_power_work);
	mutex_init(&e->power_lock);
	poulsback_mk_init(&e->mk, e->regs, mk ? e->gpu->microkernel : NULL);
	cpu_latency_qos_add_request(&e->cpu_qos, PM_QOS_DEFAULT_VALUE);
	spin_lock_init(&e->fence_lock);
	spin_lock_init(&e->twod_limit_lock);
	e->fence_context = dma_fence_context_alloc(2);
	ret = poulsback_sched_init(
		&e->sched, &engine_sched_ops, e->gpu->jobs_3d,
		msecs_to_jiffies(e->gpu->events2 ? ENGINE_JOB_TIMEOUT_MS : ENGINE_FAULT_LOOK_MS),
		"poulsback", e->dev->dev);
	if (ret)
		goto qos;
	ret = poulsback_sched_init(&e->sched2d, &engine_sched_ops, mk ? POULSBACK_MK_BUF_SLOTS : 1,
				   msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS), "poulsback-2d",
				   e->dev->dev);
	if (!ret)
		return 0;
	poulsback_sched_fini(&e->sched, true);
qos:
	cpu_latency_qos_remove_request(&e->cpu_qos);
queues:
	if (e->wq)
		destroy_workqueue(e->wq);
	if (e->wq2d)
		destroy_workqueue(e->wq2d);
	e->wq = NULL;
	e->wq2d = NULL;
	return ret;
}

static int engine_route_idle(struct poulsback_engine *e, u32 base_reg, u32 base)
{
	writel((u32)page_to_phys(e->directory), e->regs + REG_BIF_BASE15);
	writel(ENGINE_BANK0_IDLE, e->regs + REG_BIF_BANK0);
	writel(base, e->regs + base_reg);
	return engine_invaldc(e->regs);
}

static int engine_dpm_build(const struct poulsback_gpu *gpu, struct sgx_engine_action *actions,
			    size_t *n)
{
	const struct sgx_engine_dpm dpm = {
		.table_storage = 1,
		.table_gpu_va_bytes = POULSBACK_VM_TABLE_VA,
		.table_allocation_bytes = (u64)ENGINE_TABLE_PAGES * PAGE_SIZE,
		.parameter_storage = 2,
		.parameter_gpu_va_bytes = POULSBACK_VM_PARAM_VA,
		.parameter_bytes = (u64)ENGINE_DPM_PAGES * PAGE_SIZE,
		.raster_geometry_base_bytes = POULSBACK_VM_PARAM_VA,
		.thresholds = gpu->dpm.thresholds,
		.load_waits = gpu->dpm.load_waits,
	};
	if (sgx_engine_dpm_build(&dpm, actions, SGX_ENGINE_DPM_ACTIONS, n))
		return POULSBACK_ERRSITE(-EINVAL);
	return 0;
}

/* Needs allocated memory, no job in the engine and the SGX as probe or psb_sgx_restore left it. */
static int engine_program(struct poulsback_engine *e)
{
	struct sgx_engine_action actions[SGX_ENGINE_DPM_ACTIONS];
	struct poulsback_vm *held = NULL;
	void __iomem *regs = e->regs;
	unsigned long irq;
	size_t n;
	int ret = 0;
	if (!poulsback_sgx_known(e->dev) || readl(regs + REG_SOFT_RESET) ||
	    (readl(regs + REG_EVENT_STATUS) & ~(1U << 31)) || readl(regs + REG_EVENT_STATUS2) ||
	    readl(regs + REG_BIF_BANK0) || readl(regs + REG_3D_REQ_BASE) != POULSBACK_VM_PARAM_VA ||
	    (e->gpu->twod && readl(regs + REG_TWOD_REQ_BASE) != POULSBACK_VM_TWOD_REQ_BASE))
		return POULSBACK_ERRSITE(-ENODEV);
	memset(&e->ov, 0, sizeof(e->ov));
	e->root_epoch++;
	e->dpm_id = e->dpm_next = 0;
	/* The list made here is that of the space that ran last, unless a loss took it. */
	irq = poulsback_engine_irq_lock();
	if (e->links_vm && poulsback_vm_held(e->links_vm)) {
		held = e->links_vm;
		e->links_vm = NULL;
	}
	engine_links_show_locked(e, e->links_vm);
	poulsback_engine_irq_unlock(irq);
	poulsback_vm_put(held);
	e->zls_raised = e->mte_both = e->spm_idle = e->mte_find = false;
	if (e->programmed || e->gpu->dpm.links) /* new pages are zeros */
		engine_fill_tables(e);
	ret = engine_code_banks(e->gpu, regs);
	if (ret)
		return ret;
	ret = engine_actions(regs, e->gpu->start_up.list, e->gpu->start_up.count);
	if (ret)
		return ret;
	ret = engine_route_idle(e, REG_TA_REQ_BASE, POULSBACK_VM_PARAM_VA);
	if (ret)
		return ret;
	/* The pool sharing compare bits before the pools' first load tasks (the DPM
	 * program's 0x684 and 0x680), as EMGD's TA and 3D pool loads write them
	 * before each load (engine_dpm_load); left at reset, they held 0 until the
	 * first reissue. */
	writel(DPM_PB_SHARED_TA_3D, regs + REG_DPM_CONTEXT_PB_BASE);
	ret = engine_dpm_build(e->gpu, actions, &n);
	if (ret)
		return ret;
	ret = engine_actions(regs, actions, n);
	if (ret)
		return ret;
	if (e->gpu->start_up_events2)
		writel(e->gpu->start_up_events2, regs + REG_HOST_CLEAR2);
	engine_pt_read(e, e->pt_boot);
	irq = poulsback_engine_irq_lock();
	if (!e->routed) {
		ret = poulsback_engine_irq_bind_executor_locked(e->dev, engine_irq);
		e->routed = !ret;
	}
	if (!ret) {
		writel(e->gpu->events2, regs + REG_HOST_ENABLE2);
		writel(mk ? e->gpu->microkernel->host : e->gpu->engine_events,
		       regs + REG_HOST_ENABLE);
		(void)readl(regs + REG_HOST_ENABLE);
		e->programmed = true;
		e->recover_armed = true;
	}
	poulsback_engine_irq_unlock(irq);
	e->rearm_ns = 0;
	if (!ret && mk) {
		u64 start = ktime_get_ns();

		ret = poulsback_mk_rearm(&e->mk);
		e->rearm_ns = ktime_get_ns() - start;
	}
	return ret;
}

/* The readout before a power-down, in one IRQ-lock section with the deinit writes. With no event
 * raised no MK task can start after it. */
static struct poulsback_teardown_idle engine_idle_readout(struct poulsback_engine *e)
{
	const u32 *clocks = e->gpu->rest_clocks;

	return (struct poulsback_teardown_idle){
		.event1 = readl(e->regs + REG_EVENT_STATUS),
		.event2 = readl(e->regs + REG_EVENT_STATUS2),
		.blit_status = engine_read(e, REG_TWOD_BLIT_STATUS),
		.bif_int_stat = readl(e->regs + REG_BIF_INT_STAT) & ~e->gpu->fault.rest,
		.use_busy = engine_use_busy(e),
		.mk_pending = poulsback_mk_ring_pending(&e->mk),
		.clocks = clocks[1] ? readl(e->regs + clocks[0]) & clocks[1] : 0,
	};
}

/* EMGD's power-down writes (the host enables 6th and 7th), under the engine
 * IRQ lock, so no SGX event is handled half way through them. */
static void engine_deinit_writes(struct poulsback_engine *e)
{
	const u32(*clock)[2] = e->gpu->clocks;
	u32 i;
	poulsback_mk_disarm_locked(&e->mk);
	for (i = 0; i < POULSBACK_TEARDOWN_POWER_DOWN_WRITES; i++)
		writel(poulsback_teardown_power_down[i].value,
		       e->regs + poulsback_teardown_power_down[i].offset);
	/* The core's other clock words; CLKGATECTL was the last write above. */
	for (; (*clock)[0]; clock++)
		writel(0, e->regs + (*clock)[0]);
	(void)readl(e->regs + REG_HOST_ENABLE);
}

/* power_lock held, the SGX off. A failure is a HOLD; the registers stay readable once the island is
 * on. */
static void engine_wake_locked(struct poulsback_engine *e)
{
	u64 start = ktime_get_ns(), ns;
	int ret = psb_sgx_power(e->dev, true);
	if (ret) {
		engine_wedge(e, POULSBACK_ERRSITE(ret));
		return;
	}
	e->off = false;
	ret = engine_program(e);
	if (ret) {
		engine_wedge(e, ret);
		return;
	}
	ns = ktime_get_ns() - start;
	e->power_wakes++;
	e->wake_ns += ns;
	e->wake_ns_max = max(e->wake_ns_max, ns);
}

/* 1000 core clocks at the vendor's rate: 5 us at 200 MHz; 10 us after a posting read. */
static void engine_reset_wait(void __iomem *regs)
{
	(void)readl(regs + REG_SOFT_RESET);
	udelay(10);
}

static void engine_reset_invaldc(void __iomem *regs)
{
	writel(BIF_CTRL_INVALDC, regs + REG_BIF_CTRL);
	engine_reset_wait(regs);
	writel(0, regs + REG_BIF_CTRL);
	engine_reset_wait(regs);
}

static void engine_reset_word(u32 *table, u32 index, u32 word)
{
	table[index] = word;
	clflush_cache_range(&table[index], sizeof(*table));
}

/* The core reset (HW-BOOT-005/006, docs/hardware/platforms.md "Core reset after a loss"), IRQ lock
 * held and the host enables zero. With all but the BIF out of reset, a request still in flight
 * faults in the reset directory and completes once the dummy page is mapped at its address for one
 * reset cycle. BIF_MEM_ARB_CONFIG stays as found; the bring-up writes it. Leaves the core in full
 * reset for the wake path's own reset (poulsback_sgx_reset). 0, or -ETIMEDOUT when more than
 * ENGINE_RESET_DRAIN_MAX faults came. */
static int engine_reset_locked(struct poulsback_engine *e)
{
	const u32 faults = e->gpu->fault.requesters;
	void __iomem *regs = e->regs;
	u32 *pd = page_address(e->reset_pd), *pt = page_address(e->reset_pt);
	const u32 all = e->gpu->soft_reset, all_but_bif = all & ~1U;
	u32 i, pde, pte;
	if (poulsback_vm_pde(page_to_phys(e->reset_pt), &pde) ||
	    poulsback_vm_pte(page_to_phys(e->reset_page), 0, &pte))
		return POULSBACK_ERRSITE(-EFAULT);
	if (e->gpu->reset_pauses_bif) {
		writel(BIF_CTRL_PAUSE, regs + REG_BIF_CTRL);
		engine_reset_wait(regs);
		if (readl(regs + REG_BIF_INT_STAT) & faults) {
			e->recover_pending++;
			writel(BIF_CTRL_PAUSE | BIF_CTRL_CLEAR_FAULT, regs + REG_BIF_CTRL);
			engine_reset_wait(regs);
			writel(BIF_CTRL_PAUSE, regs + REG_BIF_CTRL);
			engine_reset_wait(regs);
		}
	}
	writel(all, regs + REG_SOFT_RESET);
	engine_reset_wait(regs);
	writel(0, regs + REG_BIF_CTRL);
	writel(0, regs + REG_BIF_BANK_SET);
	writel(0, regs + REG_BIF_BANK0);
	writel(0, regs + REG_BIF_BASE0);
	for (i = 0; i < BIF_REQUESTER_BASES - 1U; i++)
		writel(0, regs + REG_BIF_BASE1 + 4U * i);
	writel((u32)page_to_phys(e->reset_pd), regs + REG_BIF_BASE0);
	engine_reset_wait(regs);
	writel(all_but_bif, regs + REG_SOFT_RESET);
	engine_reset_wait(regs);
	engine_reset_invaldc(regs);
	e->recover_drain = 0;
	while (readl(regs + REG_BIF_INT_STAT) & faults) {
		u32 addr = readl(regs + REG_BIF_FAULT), pdi = poulsback_vm_pde_index(addr),
		    pti = poulsback_vm_pte_index(addr);
		if (e->recover_drain < ENGINE_RESET_FAULTS) {
			e->recover_fault_stat[e->recover_drain] = readl(regs + REG_BIF_INT_STAT);
			e->recover_fault_addr[e->recover_drain] = addr;
		}
		if (++e->recover_drain > ENGINE_RESET_DRAIN_MAX)
			return POULSBACK_ERRSITE(-ETIMEDOUT);
		writel(all, regs + REG_SOFT_RESET);
		engine_reset_word(pd, pdi, pde);
		engine_reset_word(pt, pti, pte);
		writel(readl(regs + REG_EVENT_STATUS), regs + REG_HOST_CLEAR);
		writel(readl(regs + REG_EVENT_STATUS2), regs + REG_HOST_CLEAR2);
		engine_reset_wait(regs);
		/* the requests in flight go through the page tables from the BIF's first cycle on */
		if (e->gpu->bypass_after_reset)
			writel(0, regs + REG_BIF_CTRL);
		writel(all_but_bif, regs + REG_SOFT_RESET);
		engine_reset_wait(regs);
		engine_reset_invaldc(regs);
		engine_reset_word(pd, pdi, 0);
		engine_reset_word(pt, pti, 0);
	}
	e->recover_drain_total += e->recover_drain;
	writel(all, regs + REG_SOFT_RESET);
	engine_reset_wait(regs);
	/* Every unit is held: no event bit set now belongs to the core the program starts. */
	writel(readl(regs + REG_EVENT_STATUS), regs + REG_HOST_CLEAR);
	writel(readl(regs + REG_EVENT_STATUS2), regs + REG_HOST_CLEAR2);
	return 0;
}

/* What the lost jobs left in the engine's software state; the loss emptied the slots and
 * engine_program resets the rest. */
static void engine_recover_clear_locked(struct poulsback_engine *e)
{
	e->spm = SPM_NONE;
	e->spm_steps = 0;
	e->spm_whole = 0;
	e->oom_deferred = false;
	e->oom_drain = NULL;
	e->ta_ending = NULL;
	e->chain_inflight = NULL;
	e->mk.lost = false;
	e->mk.ready = false;
}

static void engine_recover_work(struct work_struct *work)
{
	struct poulsback_engine *e = container_of(work, struct poulsback_engine, recover_work);
	struct drm_psb_private *dev_priv = to_drm_psb_private(e->dev);
	unsigned long irq;
	u32 clears, i, drained, recoveries;
	u64 start, total;
	int ret, cause;
	/* Nothing that saw the engine ready before the loss may write during the reset or after it:
	 * run_job's tails end, then the work items. */
	wait_event(e->recover_wait, !READ_ONCE(e->tails));
	flush_workqueue(e->wq);
	flush_workqueue(e->wq2d);
	mutex_lock(&e->power_lock);
	irq = poulsback_engine_irq_lock();
	if (e->state != ENGINE_RECOVERING) {
		/* A quiesce at its limit may put a new loss in HOLD before this work runs. */
		WARN_ON(e->state != ENGINE_WEDGED);
		poulsback_engine_irq_unlock(irq);
		mutex_unlock(&e->power_lock);
		wake_up_all(&e->recover_wait);
		return;
	}
	for (i = 0; i < ENGINE_RESET_SNAP; i++)
		e->recover_pre[i] = engine_read(e, engine_reset_snap_reg(e, i));
	e->recover_resetting = true;
	e->recover_armed = false;
	start = ktime_get_ns();
	writel(0, e->regs + REG_HOST_ENABLE);
	writel(0, e->regs + REG_HOST_ENABLE2);
	/* The PDS has no reset bit: no event starts a task of the lost program while the units leave reset
	 * and drain. */
	writel(0, e->regs + POULSBACK_MK_REG_EVENT_PDS_ENABLE);
	poulsback_mk_disarm_locked(&e->mk);
	ret = engine_reset_locked(e);
	if (!ret)
		engine_recover_clear_locked(e);
	poulsback_engine_irq_unlock(irq);
	e->recover_reset_ns = ktime_get_ns() - start;
	if (!ret) {
		clears = dev_priv->bif_reset_fault_clears;
		ret = psb_sgx_restore(e->dev);
		e->recover_spank_clears += dev_priv->bif_reset_fault_clears - clears;
	}
	if (!ret) {
		/* engine_program wants no event pending */
		writel(readl(e->regs + REG_EVENT_STATUS), e->regs + REG_HOST_CLEAR);
		writel(readl(e->regs + REG_EVENT_STATUS2), e->regs + REG_HOST_CLEAR2);
		ret = engine_program(e);
	}
	irq = poulsback_engine_irq_lock();
	if (!ret && e->recover_late)
		ret = e->recover_late;
	if (!ret && (e->mk.lost || (mk && !e->mk.ready)))
		ret = POULSBACK_ERRSITE(-EIO);
	e->recover_resetting = false;
	e->recover_ret = ret;
	if (ret) {
		e->recover_failures++;
		engine_hold_all_locked(e, ret);
	} else {
		/* the jobs it held keep their spaces; the engine no longer holds them */
		e->retained += e->held;
		e->held = 0;
		e->recoveries++;
		e->state = ENGINE_READY;
		engine_hang_latest_locked()->outcome = ENGINE_HANG_RECOVERED;
	}
	e->recover_total_ns = ktime_get_ns() - e->recover_lost_ns;
	cause = e->recover_cause;
	total = e->recover_total_ns;
	drained = e->recover_drain;
	recoveries = e->recoveries;
	poulsback_engine_irq_unlock(irq);
	mutex_unlock(&e->power_lock);
	wake_up_all(&e->recover_wait);
	if (ret)
		drm_err(e->dev, "GPU reset after a loss (%d) failed (%d)\n", cause, ret);
	else
		drm_warn(
			e->dev,
			"GPU reset after a loss (%d): ready in %llu us, %u faults drained, recovery %u\n",
			cause, div_u64(total, 1000), drained, recoveries);
}

static int mk_show(struct seq_file *m, void *unused)
{
	struct poulsback_engine *e = m->private;

	(void)unused;
	poulsback_mk_show(m, &e->mk);
	return 0;
}

static int mk_open(struct inode *inode, struct file *file)
{
	return single_open(file, mk_show, inode->i_private);
}

static const struct file_operations mk_fops = {
	.owner = THIS_MODULE,
	.open = mk_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/* Idle power-down: with no job anywhere and quiesce's idle readout clean, the EMGD power-down
 * writes (in poulsback_teardown_power_down's order: the MK's registers, the host enables, the clock
 * gating), then psb_sgx_power cuts the island. Without an island engine_idle_off_ms is 0 and nothing
 * is powered down. A failure of the cut leaves the SGX in an unknown state (HOLD). */
static void engine_power_work(struct work_struct *work)
{
	struct poulsback_engine *e =
		container_of(to_delayed_work(work), struct poulsback_engine, power_work);
	struct poulsback_teardown_idle idle;
	unsigned long irq;
	int ret;
	mutex_lock(&e->power_lock);
	irq = poulsback_engine_irq_lock();
	/* A job between its slots (start_work, twod_work) is in no slot, but its scheduler counts it until
	 * its hardware fence signals. */
	if (e->off || e->power_closed || e->state != ENGINE_READY || engine_busy_locked(e) ||
	    poulsback_sched_running(&e->sched) || poulsback_sched_running(&e->sched2d) ||
	    engine_idle_off_ms(e) <= 0 || engine_hp_failed) {
		poulsback_engine_irq_unlock(irq);
		goto unlock;
	}
	if (!bitmap_empty(engine_cpus_down, NR_CPUS)) {
		poulsback_engine_irq_unlock(irq);
		if (!engine_hp_noted)
			drm_info(
				e->dev,
				"GPU idle power-down held: CPU %*pbl offline (%s); the GPU stays powered until it returns\n",
				nr_cpu_ids, engine_cpus_down,
				engine_hp_seeded
					? "first offline at load: nosmt, maxcpus= or SMT off"
					: "taken offline: SMT turned off or a CPU unplugged");
		engine_hp_noted = true;
		goto unlock;
	}
	idle = engine_idle_readout(e);
	if (poulsback_teardown_idle(&idle)) {
		e->power_refusals++;
		poulsback_engine_irq_unlock(irq);
		goto unlock;
	}
	engine_deinit_writes(e);
	e->off = true;
	poulsback_engine_irq_unlock(irq);
	ret = psb_sgx_power(e->dev, false);
	if (ret)
		engine_wedge(e, POULSBACK_ERRSITE(ret));
	else
		e->power_downs++;
unlock:
	mutex_unlock(&e->power_lock);
}

/* Runs before the CPU leaves; a failure keeps it online. The CPUs suspend to RAM takes offline
 * itself pass by: cpuidle is paused by then and the firmware takes over right after. A lost engine
 * is left as it is. */
static int engine_cpu_down(unsigned int cpu)
{
	struct poulsback_engine *e;
	int ret = 0;

	if (cpuhp_tasks_frozen && pm_suspend_target_state == PM_SUSPEND_MEM)
		return 0;
	mutex_lock(&engine_hp_lock);
	e = engine_hp;
	if (e)
		mutex_lock(&e->power_lock);
	if (e && e->off && !engine_hp_island && e->state == ENGINE_READY) {
		ret = psb_sgx_island(e->dev, true);
		if (ret) {
			ret = POULSBACK_ERRSITE(ret);
			engine_wedge(e, ret);
		} else {
			engine_hp_island = true;
		}
	}
	if (!ret)
		set_bit(cpu, engine_cpus_down);
	if (e)
		mutex_unlock(&e->power_lock);
	mutex_unlock(&engine_hp_lock);
	return ret;
}

static int engine_cpu_up(unsigned int cpu)
{
	struct poulsback_engine *e;
	int ret;

	mutex_lock(&engine_hp_lock);
	e = engine_hp;
	if (e)
		mutex_lock(&e->power_lock);
	if (test_and_clear_bit(cpu, engine_cpus_down) && bitmap_empty(engine_cpus_down, NR_CPUS) &&
	    e) {
		if (engine_hp_island && e->off && e->state == ENGINE_READY) {
			ret = psb_sgx_island(e->dev, false);
			if (ret)
				engine_wedge(e, POULSBACK_ERRSITE(ret));
		}
		engine_hp_island = false;
		if (engine_hp_noted)
			drm_info(e->dev, "GPU idle power-down resumed: all CPUs online\n");
		engine_hp_noted = engine_hp_seeded = false;
		if (!e->off && !e->power_closed && e->state == ENGINE_READY)
			engine_qos_idle(e);
	}
	if (e)
		mutex_unlock(&e->power_lock);
	mutex_unlock(&engine_hp_lock);
	return 0;
}

/* System sleep kept the island on because a CPU was offline at its entry: the hold owns it from
 * here. */
void poulsback_engine_sleep_island(struct drm_device *dev)
{
	mutex_lock(&engine_hp_lock);
	if (engine_hp && engine_hp->dev == dev)
		engine_hp_island = true;
	mutex_unlock(&engine_hp_lock);
}

/* Outside engine_lock: registration takes the hotplug lock the callbacks run under. */
static void engine_hp_start(struct poulsback_engine *e)
{
	int ret;

	if (!psb_sgx_has_island(e->dev))
		return;
	/* The hotplug lock throughout: no CPU changes state between the seed and the registration.
	 * engine_hp_failed keeps the idle power-down off until registered. */
	cpus_read_lock();
	mutex_lock(&engine_hp_lock);
	mutex_lock(&e->power_lock);
	engine_hp = e;
	bitmap_andnot(engine_cpus_down, cpumask_bits(cpu_present_mask),
		      cpumask_bits(cpu_online_mask), NR_CPUS);
	engine_hp_seeded = !bitmap_empty(engine_cpus_down, NR_CPUS);
	engine_hp_noted = false;
	engine_hp_failed = true;
	mutex_unlock(&e->power_lock);
	mutex_unlock(&engine_hp_lock);
	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN, "poulsback/engine:online",
						   engine_cpu_up, engine_cpu_down);
	if (ret >= 0) {
		engine_hp_state = ret;
		mutex_lock(&engine_hp_lock);
		mutex_lock(&e->power_lock);
		engine_hp_failed = false;
		mutex_unlock(&e->power_lock);
		mutex_unlock(&engine_hp_lock);
	}
	cpus_read_unlock();
	if (ret < 0)
		drm_warn(
			e->dev,
			"GPU island hold for CPU hotplug not registered (%d): no idle power-down\n",
			ret);
}

static void engine_hp_stop(void)
{
	if (engine_hp_state >= 0)
		cpuhp_remove_state_nocalls(engine_hp_state);
	engine_hp_state = -1;
	mutex_lock(&engine_hp_lock);
	engine_hp = NULL;
	engine_hp_island = false;
	engine_hp_failed = false;
	engine_hp_noted = engine_hp_seeded = false;
	bitmap_zero(engine_cpus_down, NR_CPUS);
	mutex_unlock(&engine_hp_lock);
}

/* Closes the idle power-down. WAKE (unload): also wakes the SGX for the teardown writes. */
static int engine_power_close(struct drm_device *dev, bool wake)
{
	struct poulsback_engine *e;
	int ret = 0;
	mutex_lock(&engine_lock);
	e = engine;
	if (e && e->dev == dev) {
		/* a recovery ends first (it takes no engine_lock) */
		flush_work(&e->recover_work);
		if (!wake && e->state != ENGINE_READY) {
			ret = POULSBACK_ERRSITE(-EBUSY);
			goto unlock;
		}
		mutex_lock(&e->power_lock);
		e->power_closed = true;
		if (wake && e->off && e->state == ENGINE_READY)
			engine_wake_locked(e);
		mutex_unlock(&e->power_lock);
		cancel_delayed_work_sync(&e->power_work);
	}
unlock:
	mutex_unlock(&engine_lock);
	return ret;
}

/* The first claim. *UNTOUCHED: a refused claim or allocation: no register touched, nothing
 * published, the claim given back. Published only after the allocation, so that no lockless reader
 * (poulsback_engine_vm_unmapped) sees an engine an unwind frees; the IRQ route bound in
 * engine_program reads it. */
static int engine_bringup(struct poulsback_engine *e, bool *untouched)
{
	int ret = poulsback_epoch_executor_claim(e->dev);
	if (!ret) {
		ret = engine_alloc(e);
		if (ret)
			poulsback_epoch_executor_release(e->dev);
	}
	*untouched = ret != 0;
	if (ret)
		return ret;
	WRITE_ONCE(engine, e);
	return engine_program(e);
}

static struct poulsback_teardown_engine engine_teardown_state(struct poulsback_engine *e)
{
	unsigned long irq = poulsback_engine_irq_lock();
	u32 i;
	struct poulsback_teardown_engine s = {
		.ready = e->state == ENGINE_READY,
		.quiesced = e->quiesced,
		.held = e->held,
		.fences = (u32)atomic_read(&e->fences),
	};
	for (i = 0; i < ENGINE_SLOTS; i++)
		s.slots += e->slots[i] != NULL;
	poulsback_engine_irq_unlock(irq);
	return s;
}

static void engine_unpark(struct poulsback_engine *e)
{
	poulsback_sched_unpark(&e->sched);
	poulsback_sched_unpark(&e->sched2d);
}

static enum poulsback_teardown_refusal engine_drain_state(struct poulsback_engine *e)
{
	struct poulsback_teardown_engine s = engine_teardown_state(e);
	enum poulsback_teardown_refusal r;

	/* A recovery ends first (it takes no engine_lock). A loss changes the state and queues the work in
	 * one IRQ-lock section, so once S shows the loss the flush finds the work, which ends ready or in
	 * the HOLD. Only a new loss, from ready, asks for another turn, and ENGINE_RECOVER_STORM bounds
	 * those; nothing leaves the HOLD or, under engine_lock, down. */
	while (!s.ready && READ_ONCE(e->state) != ENGINE_WEDGED &&
	       READ_ONCE(e->state) != ENGINE_DOWN) {
		flush_work(&e->recover_work);
		s = engine_teardown_state(e);
	}
	r = poulsback_teardown_drained(&s);
	if (!r && (poulsback_sched_running(&e->sched) || poulsback_sched_running(&e->sched2d)))
		r = POULSBACK_TEARDOWN_BUSY;
	return r;
}

/* Frees SCHED's finished jobs and starts the 2 s of the next. The timeout judges the head alone, so
 * a finished job left there would hide a hung one behind it. */
static void engine_drain_reap(struct drm_gpu_scheduler *sched)
{
	if (poulsback_sched_reap(sched))
		drm_sched_resume_timeout(sched, sched->timeout);
}

/* Changes only as a job gets on: with both schedulers parked no job starts, so the counts only fall, at
 * each job's end; a split scene's render (engine_spm_end) and an event served late
 * (engine_irq_missed_locked) give their job another 2 s; and the microkernel's event, served at a look,
 * tells of a step it finished. */
static u32 engine_drain_mark(const struct poulsback_engine *e)
{
	return READ_ONCE(e->partials) + READ_ONCE(e->irqs_missed) -
	       poulsback_sched_running(&e->sched) - poulsback_sched_running(&e->sched2d);
}

/* Parks both schedulers and waits for the jobs in the engine; those still queued in their entities
 * stay there. The scheduler's timeout judges each job as ever, and a recovery it starts is part of
 * the drain. SLEEP: a queue that outlasts ENGINE_SLEEP_DRAIN_MS refuses (-EAGAIN), the schedulers
 * run again and nothing is lost. An unload cannot be refused: it waits for as long as jobs end. */
static int engine_quiesce(struct drm_device *dev, bool sleep)
{
	enum poulsback_teardown_refusal r;
	struct poulsback_engine *e;
	bool late = false;
	u64 now, start, moved;
	u32 mark, seen;
	int ret = 0;
	mutex_lock(&engine_lock);
	e = engine;
	if (!e || e->dev != dev || e->quiesced)
		goto unlock;
	r = engine_drain_state(e);
	if (r == POULSBACK_TEARDOWN_LOST || r == POULSBACK_TEARDOWN_HELD) {
		ret = POULSBACK_ERRSITE(-EBUSY);
		goto unlock;
	}
	poulsback_sched_park(&e->sched);
	poulsback_sched_park(&e->sched2d);
	mark = engine_drain_mark(e);
	start = moved = ktime_get_ns();
	for (;;) {
		engine_drain_reap(&e->sched);
		engine_drain_reap(&e->sched2d);
		r = engine_drain_state(e);
		if (r != POULSBACK_TEARDOWN_BUSY)
			break;
		now = ktime_get_ns();
		seen = engine_drain_mark(e);
		if (seen != mark) {
			mark = seen;
			moved = now;
		}
		if (now - moved >= (u64)ENGINE_QUIESCE_MS * NSEC_PER_MSEC) {
			unsigned long irq = poulsback_engine_irq_lock();
			engine_hold_all_locked(e, POULSBACK_ERRSITE(-ETIMEDOUT));
			poulsback_engine_irq_unlock(irq);
			break;
		}
		late = sleep && now - start >= (u64)ENGINE_SLEEP_DRAIN_MS * NSEC_PER_MSEC;
		if (late)
			break;
		msleep(1);
	}
	if (!r) {
		/* A completion can clear its slot before the worker returns. */
		flush_workqueue(e->wq);
		flush_workqueue(e->wq2d);
		cancel_delayed_work_sync(&e->idle_work);
		cancel_delayed_work_sync(&e->sched.work_tdr);
		cancel_delayed_work_sync(&e->sched2d.work_tdr);
		/* A timeout that ran put its finished job back. */
		engine_drain_reap(&e->sched);
		engine_drain_reap(&e->sched2d);
		r = engine_drain_state(e);
		/* Work that arrived during the flushes: busy, not held. */
		late = r == POULSBACK_TEARDOWN_BUSY;
	}
	if (r) {
		engine_unpark(e);
		ret = POULSBACK_ERRSITE(late ? -EAGAIN : -EBUSY);
	} else {
		e->quiesced = true;
	}
unlock:
	mutex_unlock(&engine_lock);
	return ret;
}

static int engine_power_down(struct drm_device *dev)
{
	struct poulsback_engine *e;
	unsigned long irq;
	int ret = 0;
	mutex_lock(&engine_lock);
	e = engine;
	if (!e || e->dev != dev)
		goto unlock;
	irq = poulsback_engine_irq_lock();
	if (!e->quiesced || e->state != ENGINE_READY || e->held) {
		poulsback_engine_irq_unlock(irq);
		ret = POULSBACK_ERRSITE(-EBUSY);
		goto unlock;
	}
	/* The idle readout and the deinit writes in one IRQ-lock section: system sleep reaches here long
	 * after its quiesce. A refusal writes nothing. */
	if (!e->off) {
		struct poulsback_teardown_idle idle = engine_idle_readout(e);

		if (poulsback_teardown_idle(&idle))
			ret = POULSBACK_ERRSITE(-EBUSY);
		else
			engine_deinit_writes(e);
	}
	poulsback_engine_irq_unlock(irq);
unlock:
	mutex_unlock(&engine_lock);
	return ret;
}

/* Idle power work closes before the schedulers park: a job already running may still need
 * power_lock. */
int poulsback_engine_sleep_prepare(struct drm_device *dev)
{
	int ret;

	ret = engine_power_close(dev, false);
	if (ret)
		return ret;
	ret = engine_quiesce(dev, true);
	if (ret)
		poulsback_engine_sleep_complete(dev);
	return ret;
}

void poulsback_engine_sleep_complete(struct drm_device *dev)
{
	struct poulsback_engine *e;

	mutex_lock(&engine_lock);
	e = engine;
	if (e && e->dev == dev) {
		mutex_lock(&e->power_lock);
		if (e->state != ENGINE_WEDGED) { /* a recovery under way ends ready */
			e->power_closed = false;
			engine_qos_idle(e);
		}
		mutex_unlock(&e->power_lock);
		if (e->quiesced) {
			e->quiesced = false;
			/* Lost jobs drain through run_job without touching the GPU. */
			engine_unpark(e);
		}
	}
	mutex_unlock(&engine_lock);
}

int poulsback_engine_sleep_suspend(struct drm_device *dev)
{
	struct poulsback_engine *e;
	int ret = engine_power_down(dev);

	if (ret)
		return ret;
	mutex_lock(&engine_lock);
	e = engine;
	if (e && e->dev == dev) {
		mutex_lock(&e->power_lock);
		e->off = true;
		mutex_unlock(&e->power_lock);
	}
	mutex_unlock(&engine_lock);
	return 0;
}

/* The masked IRQ installation leaves gma500's host-enable defaults: engine_program replaces them
 * before the platform publishes the interrupt route. A failed restore or program is a HOLD. */
int poulsback_engine_sleep_resume(struct drm_device *dev, int restore_error)
{
	struct poulsback_engine *e;
	int ret = restore_error;

	mutex_lock(&engine_lock);
	e = engine;
	if (!e || e->dev != dev)
		goto unlock;
	mutex_lock(&e->power_lock);
	if (!ret && (!e->quiesced || !e->off || e->state != ENGINE_READY))
		ret = POULSBACK_ERRSITE(-EIO);
	if (!ret) {
		ret = engine_program(e);
		drm_info(dev, "System resume: GPU engine programmed (%d), MK re-arm %llu us\n", ret,
			 div_u64(e->rearm_ns, 1000));
	}
	/* Diagnostics may read registers only after a successful restore. */
	e->off = !!ret;
	if (ret)
		engine_wedge(e, ret);
	mutex_unlock(&e->power_lock);
unlock:
	mutex_unlock(&engine_lock);
	return ret;
}

static u32 engine_free_memory(struct poulsback_engine *e)
{
	u32 area, i, pages = 0;

	poulsback_vm_put(e->links_vm);
	for (area = 0; area < 2; area++) {
		u32 count = area ? ENGINE_TABLE_PAGES : ENGINE_DPM_PAGES;

		if (e->dpm[area]) {
			pages += count;
			poulsback_colour_free_pages(e->dpm[area], count);
		}
	}
	for (i = 0; i < ENGINE_DEVICE_TABLES; i++)
		if (e->tables[i]) {
			__free_page(e->tables[i]);
			pages++;
		}
	if (e->directory) {
		__free_page(e->directory);
		pages++;
	}
	pages += poulsback_mk_free_pages(&e->mk);
	for (i = 0; i < 3; i++) {
		struct page **pg = i == 0 ? &e->reset_pd : i == 1 ? &e->reset_pt : &e->reset_page;
		if (*pg) {
			__free_page(*pg);
			*pg = NULL;
			pages++;
		}
	}
	return pages;
}

/* Stops everything that runs module text and unpublishes the engine; engine_lock held. The claim
 * goes back only when unload certified the teardown (RELEASE) and the engine is ready and powered;
 * otherwise it stays and keeps gma500's teardown from the SGX (HOLD). The debugfs files went with
 * the minor's directory at drm_dev_unplug, before unload; removing them again oopses. */
static void engine_stop(struct poulsback_engine *e, bool release)
{
	unsigned long irq;
	poulsback_sched_fini(&e->sched, release);
	poulsback_sched_fini(&e->sched2d, release);
	flush_work(&e->recover_work); /* a recovery programs host enables: before the unbind */
	irq = poulsback_engine_irq_lock();
	poulsback_engine_irq_unbind_executor_locked(e->dev);
	poulsback_engine_irq_unlock(irq);
	cancel_work_sync(&e->start_work);
	cancel_work_sync(&e->raster_work);
	cancel_work_sync(&e->oom_work);
	cancel_work_sync(&e->ta_end_work);
	cancel_delayed_work_sync(&e->idle_work);
	cancel_work_sync(&e->twod_work);
	flush_work(&e->recover_work);
	destroy_workqueue(e->wq);
	destroy_workqueue(e->wq2d);
	cancel_delayed_work_sync(&e->qos_relax);
	cancel_delayed_work_sync(&e->power_work);
	cpu_latency_qos_remove_request(&e->cpu_qos);
	if (release && !e->off && e->state == ENGINE_READY)
		poulsback_epoch_executor_release(e->dev);
	WRITE_ONCE(engine, NULL);
}

/* Quiesce, power-down, then the free once no hardware fence is alive. At rmmod a refusal is a bug
 * (nothing pins the module, so the engine is idle); a PCI shutdown can find jobs of closed files,
 * and a lost one refuses. Either is made harmless: the engine's code stops, the SGX gets no further
 * write and no page is freed. */
void poulsback_engine_unload(struct drm_device *dev)
{
	struct poulsback_teardown_engine s;
	struct poulsback_engine *e;
	int ret;
	u32 pages;
	/* Every fence free that dropped a module reference has returned. */
	rcu_barrier();
	/* First, so that no power-down runs once the hotplug hold has ended. */
	engine_power_close(dev, true);
	engine_hp_stop();
	ret = engine_quiesce(dev, false);
	if (!ret)
		ret = engine_power_down(dev);
	mutex_lock(&engine_lock);
	e = engine;
	if (e && e->dev == dev) {
		s = engine_teardown_state(e);
		if (!ret && poulsback_teardown_may_free(&s))
			ret = POULSBACK_ERRSITE(-EBUSY);
		engine_stop(e, !ret);
		if (ret) {
			drm_err(dev, "GPU engine kept at unload (%d) until reboot\n", ret);
		} else {
			pages = engine_free_memory(e);
			drm_info(dev, "GPU engine freed: %u pages, %u holds\n", pages, s.held);
			kfree(e);
		}
	}
	mutex_unlock(&engine_lock);
}

/* A lost engine: the PCI shutdown then touches nothing, as HOLD requires. */
bool poulsback_engine_lost(struct drm_device *dev)
{
	bool lost;
	mutex_lock(&engine_lock);
	lost = engine && engine->dev == dev && (engine->state != ENGINE_READY || engine->held);
	mutex_unlock(&engine_lock);
	return lost;
}

struct poulsback_engine *poulsback_engine_get(struct drm_device *dev)
{
	struct poulsback_engine *e;
	unsigned long irq;
	bool lost, untouched, fresh = false;
	u64 start;
	int ret;
	mutex_lock(&engine_lock);
	e = engine;
	if (e) {
		ret = e->state == ENGINE_READY || e->state == ENGINE_RECOVERING ? 0 : -EIO;
		goto unlock;
	}
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e) {
		ret = -ENOMEM;
		goto unlock;
	}
	e->dev = dev;
	e->gpu = to_drm_psb_private(dev)->ops->gpu;
	e->regs = to_drm_psb_private(dev)->sgx_reg;
	/* The MK's pages first: refused, nothing is claimed or written, no HOLD, and the next claim tries
	 * again. */
	ret = poulsback_mk_alloc_pages(&e->mk);
	if (ret) {
		kfree(e);
		goto unlock;
	}
	start = ktime_get_ns();
	ret = engine_bringup(e, &untouched);
	e->bringup_ns = ktime_get_ns() - start;
	if (untouched) {
		/* Nothing was written or published: no HOLD, the next claim tries again. */
		engine_free_memory(e);
		kfree(e);
		goto unlock;
	}
	/* A failed bring-up keeps everything it allocated or wrote (HOLD). An interrupt that lost the
	 * engine during bring-up (the route is bound before the MK init) has already frozen, pinned and
	 * recorded its cause. */
	irq = poulsback_engine_irq_lock();
	lost = e->state == ENGINE_WEDGED;
	if (lost) {
		ret = e->error;
	} else {
		if (ret)
			engine_hang_note_locked(e, ret, ENGINE_HANG_HELD);
		e->state = ret ? ENGINE_WEDGED : ENGINE_READY;
		e->error = ret;
	}
	poulsback_engine_irq_unlock(irq);
	if (ret && !lost) {
		poulsback_bo_freeze();
		__module_get(THIS_MODULE);
	}
	if (dev->primary && dev->primary->debugfs_root) {
		debugfs_create_file("poulsback_engine", 0444, dev->primary->debugfs_root, e,
				    &engine_fops);
		debugfs_create_file("poulsback_mk", 0444, dev->primary->debugfs_root, e, &mk_fops);
	}
	drm_info(dev, "GPU engine %s in %llu us (%d)\n", ret ? "wedged" : "ready",
		 div_u64(e->bringup_ns, 1000), ret);
	if (ret) {
		if (!lost)
			engine_lost_note(e, 0);
		ret = -EIO;
	}
	fresh = !ret;
	/* No idle power-down before the hold is registered: no other client reaches the engine before
	 * engine_lock drops. */
	if (fresh && psb_sgx_has_island(dev))
		engine_hp_failed = true;
	if (fresh)
		engine_idle_off_note(e);
unlock:
	mutex_unlock(&engine_lock);
	if (fresh)
		engine_hp_start(e);
	return ret ? ERR_PTR(ret) : e;
}

void poulsback_engine_account_submit(struct poulsback_engine *e,
				     const u64 ns[POULSBACK_SUBMIT_PHASES], u32 bos)
{
	unsigned long irq = poulsback_engine_irq_lock();
	u32 i;
	for (i = 0; i < POULSBACK_SUBMIT_PHASES; i++) {
		e->submit_phase_ns[i] += ns[i];
		e->submit_ns += ns[i];
	}
	e->submit_bos += bos;
	e->submits++;
	poulsback_engine_irq_unlock(irq);
}

void poulsback_engine_account_submit_2d(struct poulsback_engine *e, u64 ns)
{
	unsigned long irq = poulsback_engine_irq_lock();
	e->twod_submit_ns += ns;
	e->twod_submits++;
	poulsback_engine_irq_unlock(irq);
}

struct drm_gpu_scheduler *poulsback_engine_scheduler(struct poulsback_engine *e, bool twod)
{
	return twod ? &e->sched2d : &e->sched;
}

/* Whether a dependency of a job to push, of another context than its own (FENCE), is
 * unsignalled. */
static bool engine_waits_other_context(struct drm_sched_job *sched_job,
				       const struct dma_fence *fence)
{
	struct dma_fence *dep;
	unsigned long idx;

	xa_for_each(&sched_job->dependencies, idx, dep)
	{
		if (dep->context != fence->context && !dma_fence_is_signaled(dep))
			return true;
	}
	return false;
}

void poulsback_engine_prepare_push3d(struct poulsback_job *job, const struct dma_fence *fence)
{
	job->chain_dep = engine_waits_other_context(&job->base, fence);
}

void poulsback_engine_twod_prepare_push(struct poulsback_engine *e, struct poulsback_job *job,
					const struct dma_fence *fence)
{
	spin_lock(&e->twod_limit_lock);
	job->push_blocked = mk && engine_waits_other_context(&job->base, fence);
	e->twod_blocked += job->push_blocked;
	engine_twod_limit_locked(e);
	spin_unlock(&e->twod_limit_lock);
}

bool poulsback_engine_mk_enabled(const struct poulsback_engine *e)
{
	return mk && e->mk.enabled;
}

bool poulsback_engine_vm_lost(const struct poulsback_engine *e, const struct poulsback_vm *vm)
{
	unsigned long irq;
	bool lost;

	/* A hold marks the space before it lists it, and never clears the mark. */
	if (!poulsback_vm_held(vm))
		return false;
	irq = poulsback_engine_irq_lock();
	lost = engine_recover_held_locked(e, vm);
	poulsback_engine_irq_unlock(irq);
	return lost;
}

void poulsback_engine_link_vm(struct poulsback_engine *e, struct poulsback_vm *vm)
{
	poulsback_vm_link(vm, e->table_index, e->table_pde, ENGINE_DEVICE_TABLES);
}
