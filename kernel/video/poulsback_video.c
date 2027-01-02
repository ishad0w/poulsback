// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_video.h"
#include "msvdx_proto.h"
#include "msvdx_validate.h"
#include "poulsback_bo.h"
#include "poulsback_compat.h"
#include "poulsback_errsite.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_msvdx_hw.h"
#include "poulsback_msvdx_platform.h"
#include "poulsback_msvdx_regs.h"
#include "poulsback_sched_compat.h"
#include "poulsback_sched_resv.h"
#include "poulsback_video_uapi.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"
#include "psb_drv.h"
#include "psb_intel_reg.h"
#include "poulsback_debug.h"

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/ratelimit.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/ww_mutex.h>

#define VIDEO_JOB_TIMEOUT msecs_to_jiffies(2000U)
#define VIDEO_QUIESCE_MS 3000U
/* Jobs that must complete after an MMU fault's reset before another fault may reset again
 * (video_fault_resets_locked). The faults seen came about one per 1000-3000 jobs; a fault the reset
 * does not cure recurs on the first job fed after it. */
#define VIDEO_FAULT_REARM_JOBS 16U
/* After this many jobs that each needed a resubmit, with none between them that completed at once,
 * the next failure of the same class (bit 26, or a VC-1 picture's own words) fails its picture. It
 * bounds a row only: a client that sends a good picture after each damaged one gets a resubmit for
 * every damaged one. */
#define VIDEO_RETRY_STORM_RUN 3U

/* Resubmits of one picture; the second waits VIDEO_RETRY_DELAY_US first. */
#define VIDEO_RETRY_MAX 2U
/* The state page bytes a replay restores: the MPEG-4 front-end state and the CDMAT block
 * (msvdx_validate.c check_lldma_desc bounds both inside them). */
#define VIDEO_STATE_SNAP_BYTES 0x440U

/* Selfcheck builds only: every Nth completed job that a resubmit may replay is replayed once
 * through the resubmit path, so that a probe can compare the picture with its first decode. 0:
 * off. */
static unsigned int video_replay_every;
#if POULSBACK_SELFCHECK
module_param(video_replay_every, uint, 0644);
MODULE_PARM_DESC(
	video_replay_every,
	"Probe: replay every Nth completed resubmittable picture through the bit-26 resubmit path (0 off)");
#endif
#define VIDEO_RETRY_DELAY_US 5000U
/* The post-reset watch (video_watch_work): 500 polls are about the 2 s job timeout. */
#define VIDEO_WATCH_MS 4U
#define VIDEO_WATCH_POLLS 500U

/* The validator admits exactly these four (codec modes 1-4). */
#define VIDEO_FW_CODECS                                                                            \
	(POULSBACK_VIDEO_CAP_CODEC_MPEG2 | POULSBACK_VIDEO_CAP_CODEC_H264 |                        \
	 POULSBACK_VIDEO_CAP_CODEC_MPEG4 | POULSBACK_VIDEO_CAP_CODEC_VC1)

/* Kernel memory a file's unreleased jobs may hold (video_job_charge); a file with nothing queued
 * always queues one. A submit waiting for room rechecks for HOLD every VIDEO_CHARGE_POLL_MS. */
#define VIDEO_FILE_QUEUE_BYTES (4U << 20)
#define VIDEO_CHARGE_POLL_MS 100U

enum video_state { VIDEO_DOWN = 0, VIDEO_PRESENT, VIDEO_READY, VIDEO_WEDGED };

struct poulsback_video;

/* `ref`: the file's own and one for each charged job until its release. The close flushes and
 * finishes the entity, but the scheduler still completes entity_idle after the run_job of a popped
 * last job, and a dependency callback may still read the entity under its fence lock, so the memory
 * goes after the last job, through RCU. */
struct poulsback_video_file {
	struct drm_sched_entity entity;
	struct kref ref;
	struct rcu_head rcu;
	/* The charges of the file's jobs not yet released, under charge_lock; a release wakes
	 * `drain`. */
	spinlock_t charge_lock;
	u32 queued;
	wait_queue_head_t drain;
	struct mutex push_lock;
	struct list_head link;
	struct poulsback_video *owner;
	/* From 1, never given out again. */
	u64 file_id;
	/* Codec state (H.264/VC-1 preload, MPEG-4 FE state) of each 8-bit hardware
	 * context, allocated on its first job under push_lock: SAVE and RESTORE
	 * DMA only this page, never user memory (a RESTORE feeds the MTX). */
	struct page *state[256];
};

struct video_hw_fence {
	struct dma_fence base;
	struct poulsback_video *owner;
};

struct video_resubmits {
	/* run, vc1_run: jobs in a row that bit 26 or a VC-1 picture's own words had resubmitted.
	 * count: every resubmit; again: those after a picture's first. */
	u32 run, vc1_run, count, again, ok, failed, storms;
	/* From a picture's last CMD_FAILED to its end. */
	u32 us_max;
	u64 us_sum;
};

struct poulsback_video_job {
	struct drm_sched_job base;
	struct poulsback_vm *vm;
	/* Referenced, and charged `charge` bytes, from the admission to the release. */
	struct poulsback_video_file *file;
	u32 charge;
	struct drm_gem_object **bos;
	struct msvdx_validate_bo *bo_info;
	u32 bo_count;
	struct video_hw_fence *spare;
	struct dma_fence *done;
	u8 *msgs;
	u8 *cmd_buf;
	struct page *state_page;
	u32 msg_count, msg_cursor, cmd_len, fence_val, context_id;
	u64 file_id;
	/* Interim replies requested (HOST_INT envelopes) and not yet seen, and the envelopes
	 * acknowledged. */
	u32 irq_pending, acked;
	u32 codec;
	bool mbaff;
	/* Its first envelope starts a picture (FIRST_SLICE): no state from before the job is
	 * read. */
	bool picture_start;
	bool held;
	/* Resubmits so far. retry_queued: its HW_PANIC came, and retry_work feeds it next. */
	u8 retries;
	bool retry_queued;
	/* The fence and time of the last CMD_FAILED, and the replay's feed time. */
	u32 failed_fence, failed_status;
	u64 failed_ns, refed_ns;
};

struct poulsback_video {
	struct drm_device *dev;
	struct poulsback_msvdx_hw hw;
	enum video_state state;
	int error;
	struct drm_gpu_scheduler sched;
	bool sched_ready, quiesced;
	struct list_head files;
	spinlock_t irq_lock, fence_lock;
	u64 fence_context, fence_seqno;
	atomic_t fences;
	/* Video file states alive, a closed file's until its last job's release: an unload waits
	 * for them, or keeps V. */
	atomic_t file_states;
	u64 last_file_id, next_file_id;
	u32 hw_fence, last_ctx_id;
	u8 hw_ctx_tag;
	struct mutex val_lock;
	u8 *val_raw, *val_shadow;
	struct poulsback_video_job *active_job;
	/* A picture a CMD_FAILED took off the unit to be resubmitted, its fences unsignalled, until
	 * it is fed again, fails or a HOLD keeps it; the one-credit scheduler runs no other job
	 * meanwhile. */
	struct poulsback_video_job *retry_job;
	struct work_struct retry_work;
	/* The fence of the job the post-reset watch polls for, and the polls left (0 after the
	 * unit's first reply). */
	struct delayed_work watch_work;
	u32 watch_fence, watch_left;
	struct video_resubmits resubmit;
	/* The running job's state page before its first launch (video_state_snapshot). */
	u8 state_snap[VIDEO_STATE_SNAP_BYTES];
	/* For video_replay_every: jobs it could have taken, and those it replayed. */
	u32 replay_seen, replays;
	/* The address space MSVDX's directory names (the last prepared job's), referenced until the
	 * next job replaces it. */
	struct poulsback_vm *pd_vm;
	/* The space it named before, until the prepared directory is bound: a HOLD holds both. */
	struct poulsback_vm *pd_vm_old;
	bool needs_reset;
	/* The last job ended in CMD_FAILED (or an MMU fault), its HW_PANIC has not come and none
	 * was fed since. */
	bool last_failed;
	/* The fence of the last picture's CMD_FAILED; 0: none so far. */
	u32 failed_fence;
	/* An MMU fault ended the last job; cleared by the next reload. */
	bool fault_reset;
	/* The fault bits (requesters) that fault raised so far. */
	u32 fault_bits;
	/* Completions still due before an MMU fault may reset again. */
	u32 fault_rearm;
	/* The buffers, space and state page of the job a CMD_FAILED or MMU fault ended, owned until
	 * a reset or suspend has stopped every MSVDX writer; a HOLD keeps them for good. */
	struct drm_gem_object **ret_bos;
	u32 ret_bo_count;
	struct poulsback_vm *ret_vm;
	struct page *ret_state;
	/* Completed resets, reloads and suspends since init (VIDEO_INFO.reset_gen). */
	u32 reset_gen;
	/* The last fed job's; both cleared by a reload (msvdx_validate_switch_needs_reload). */
	bool last_mbaff;
	u32 last_codec;
	u64 busy_start_ns, busy_ns;
	u32 completed_count, failed_count, reset_count, switch_reloads, boot_epoch;
	/* Statuses a job timeout or the post-reset watch serviced before any interrupt did. */
	u32 irq_missed;
	bool first_job_logged;
	/* COMMS_SCRATCH, the firmware's count of MPEG-2 early returns, as of the last reply that
	 * left the unit idle: debugfs reads no comms word itself, as an idle unit has the VEC
	 * clocks off and a reload owns them. */
	u32 fw_scratch;
};

static DEFINE_MUTEX(video_lock);
static struct poulsback_video __rcu *video;

static const char *video_fence_driver(struct dma_fence *fence)
{
	(void)fence;
	return "poulsback-video";
}

static void video_fence_rcu_free(struct rcu_head *rcu)
{
	struct video_hw_fence *vf = container_of(rcu, struct video_hw_fence, base.rcu);
	kfree(vf);
	module_put(THIS_MODULE);
}

static void video_fence_release(struct dma_fence *fence)
{
	struct video_hw_fence *vf = container_of(fence, struct video_hw_fence, base);
	atomic_dec(&vf->owner->fences);
	call_rcu(&fence->rcu, video_fence_rcu_free);
}

static const struct dma_fence_ops video_fence_ops = {
	.get_driver_name = video_fence_driver,
	.get_timeline_name = video_fence_driver,
	.release = video_fence_release,
};

static void video_file_put(struct poulsback_video_file *vf);

static void video_job_release(struct poulsback_video_job *job)
{
	if (!job)
		return;
	if (job->file) {
		struct poulsback_video_file *vf = job->file;

		spin_lock(&vf->charge_lock);
		vf->queued -= job->charge;
		spin_unlock(&vf->charge_lock);
		wake_up(&vf->drain);
		video_file_put(vf);
	}
	while (job->bo_count)
		poulsback_bo_release(job->bos[--job->bo_count], job->vm);
	dma_fence_put(job->done);
	if (job->state_page)
		put_page(job->state_page);
	kfree(job->spare);
	kvfree(job->cmd_buf);
	kvfree(job->msgs);
	kvfree(job->bo_info);
	kvfree(job->bos);
	poulsback_vm_put(job->vm);
	kfree(job);
}

/* The scheduler's finished fence, which userspace's syncobj holds, takes the error first: on 6.1 it
 * does not inherit the hardware fence's error. */
static void video_fail_job_fences(struct poulsback_video_job *job, int err)
{
	struct dma_fence *finished = &job->base.s_fence->finished;
	if (!dma_fence_is_signaled(finished))
		dma_fence_set_error(finished, err);
	if (job->done) {
		dma_fence_set_error(job->done, err);
		dma_fence_signal(job->done);
	}
}

static const char *video_codec_name(u32 codec)
{
	switch (codec) {
	case MSVDX_VALIDATE_CODEC_H264:
		return "h264";
	case MSVDX_VALIDATE_CODEC_VC1:
		return "vc1";
	case MSVDX_VALIDATE_CODEC_MPEG2:
		return "mpeg2";
	case MSVDX_VALIDATE_CODEC_MPEG4:
		return "mpeg4";
	}
	return "unknown";
}

/* The picture a failure's line names: the one the unit has, or else the one that waits for its
 * resubmit. */
static const struct poulsback_video_job *video_named_job(const struct poulsback_video *v)
{
	return v->active_job ? v->active_job : v->retry_job;
}

/* The codec for a line that may come without a job. */
static const char *video_job_codec(const struct poulsback_video_job *job)
{
	return job ? video_codec_name(job->codec) : "none";
}

/* HOLD, for an unknown MSVDX outcome: holds the spaces its directory may name, pins the module, and
 * keeps the active job and a picture awaiting its resubmit, whose fences fail so that callers
 * unblock. The VM layer is not frozen: SGX and every other file's BO creation keep working. */
static void video_wedge_locked(struct poulsback_video *v, int err)
{
	struct poulsback_video_job *job = v->active_job;
	const struct poulsback_video_job *named = video_named_job(v);
	const u32 fence = named ? named->fence_val : 0;
	const char *codec = video_job_codec(named);

	if (v->state == VIDEO_WEDGED)
		return;
	v->state = VIDEO_WEDGED;
	v->error = err;
	v->hw.fw_ready = false;
	__module_get(THIS_MODULE);
	if (v->pd_vm)
		poulsback_vm_hold(v->pd_vm);
	if (v->pd_vm_old)
		poulsback_vm_hold(v->pd_vm_old);
	/* A powered-off island (Oak Trail APM) takes no MMIO, nor does a unit that is gone. */
	if (v->hw.mapped && v->hw.power_on && !v->hw.gone) {
		writel(0, v->hw.regs + MSVDX_HOST_INTERRUPT_ENABLE);
		(void)readl(v->hw.regs + MSVDX_HOST_INTERRUPT_ENABLE);
	}
	if (job) {
		job->held = true;
		v->active_job = NULL;
		video_fail_job_fences(job, -EIO);
	}
	/* A picture awaiting its resubmit ran on the unit too. */
	job = v->retry_job;
	if (job) {
		job->held = true;
		v->retry_job = NULL;
		video_fail_job_fences(job, -EIO);
	}
	drm_err(v->dev,
		"MSVDX entered HOLD (%d); hardware and video buffers retained until reboot "
		"(fence=0x%08x codec=%s)\n",
		err, fence, codec);
}

static void video_wedge(struct poulsback_video *v, int err)
{
	unsigned long flags;
	spin_lock_irqsave(&v->irq_lock, flags);
	video_wedge_locked(v, err);
	spin_unlock_irqrestore(&v->irq_lock, flags);
}

/* After a CMD_FAILED the slices already queued, a pending back-end slice or a DMA channel may still
 * write: the job's buffers, space and state page move to V, owned until the next reset or
 * suspend. */
static void video_retain_job_locked(struct poulsback_video *v, struct poulsback_video_job *job)
{
	if (v->ret_bos || v->ret_vm || v->ret_state) {
		/* Only a reset releases the last one, and none ran: unknown. */
		job->held = true;
		video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
		return;
	}
	v->ret_bos = job->bos;
	v->ret_bo_count = job->bo_count;
	v->ret_vm = job->vm;
	v->ret_state = job->state_page;
	job->bos = NULL;
	job->bo_count = 0;
	job->vm = NULL;
	job->state_page = NULL;
}

/* Only after a reset or suspend stopped every writer; a HOLD keeps them. */
static void video_release_retained(struct poulsback_video *v)
{
	struct drm_gem_object **bos;
	struct poulsback_vm *vm;
	struct page *state;
	unsigned long flags;
	u32 n;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_WEDGED) {
		spin_unlock_irqrestore(&v->irq_lock, flags);
		return;
	}
	/* VIDEO_INFO shows the release and the cleared CAP_RETAINED together. */
	v->reset_gen++;
	bos = v->ret_bos;
	n = v->ret_bo_count;
	vm = v->ret_vm;
	state = v->ret_state;
	v->ret_bos = NULL;
	v->ret_bo_count = 0;
	v->ret_vm = NULL;
	v->ret_state = NULL;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	while (n)
		poulsback_bo_release(bos[--n], vm);
	kvfree(bos);
	if (state)
		put_page(state);
	if (vm)
		poulsback_vm_put(vm);
}

static bool video_state_ok_locked(struct poulsback_video *v, u32 irq_ref, bool reset_follows);
static void video_service_locked(struct drm_device *dev, struct poulsback_video *v);

/* The gates of poulsback_msvdx_hw.h: irq_lock is held while the unit is not in HOLD (a reload's
 * mask) or while it is READY (job preparation). */
static bool video_live_enter(void *ctx, unsigned long *flags)
{
	struct poulsback_video *v = ctx;

	spin_lock_irqsave(&v->irq_lock, *flags);
	if (v->state != VIDEO_WEDGED)
		return true;
	spin_unlock_irqrestore(&v->irq_lock, *flags);
	return false;
}

static bool video_prep_enter(void *ctx, unsigned long *flags)
{
	struct poulsback_video *v = ctx;

	spin_lock_irqsave(&v->irq_lock, *flags);
	if (v->state == VIDEO_READY)
		return true;
	spin_unlock_irqrestore(&v->irq_lock, *flags);
	return false;
}

static void video_gate_exit(void *ctx, unsigned long flags)
{
	struct poulsback_video *v = ctx;

	spin_unlock_irqrestore(&v->irq_lock, flags);
}

/* A reload's final admission, with the unit's interrupt source masked: closes the display
 * controller's MSVDX route, drains its handler, services what the unit raised meanwhile and
 * compares S3. A HOLD wins over the reset. A HW_PANIC the firmware writes after this sample is not
 * seen; hw_stop_writers' checked stop carries that case. */
static int video_reload_admit(void *ctx)
{
	struct poulsback_video *v = ctx;
	struct drm_psb_private *dev_priv = to_drm_psb_private(v->dev);
	unsigned long flags;
	int ret = 0;

	psb_msvdx_irq(dev_priv, false);
	if (dev_priv->irq_enabled)
		synchronize_irq(to_pci_dev(v->dev->dev)->irq);
	spin_lock_irqsave(&v->irq_lock, flags);
	video_service_locked(v->dev, v);
	/* Only a powered unit with firmware running holds the programmed state (a resume reload
	 * starts from power-off). */
	if (v->state != VIDEO_WEDGED && v->hw.power_on && v->hw.fw_ready)
		(void)video_state_ok_locked(v, readl(v->hw.regs + MSVDX_INTERRUPT_STATUS), true);
	if (v->state == VIDEO_WEDGED)
		ret = POULSBACK_ERRSITE(-EIO);
	spin_unlock_irqrestore(&v->irq_lock, flags);
	return ret;
}

/* Services what is pending once the MSVDX route is open. The host interrupt enable was set with the
 * route masked: an event raised in between can keep the unit's output asserted without latching
 * INT_IDENTITY_R, and then no later event latches. */
static void video_route_service(struct poulsback_video *v)
{
	unsigned long flags;
	u32 stat;

	spin_lock_irqsave(&v->irq_lock, flags);
	/* Diagnostic only: an event the route's opening absorbed. */
	if (poulsback_debug_on(POULSBACK_DEBUG_DMESG) && v->hw.mapped && v->hw.power_on &&
	    v->state != VIDEO_WEDGED) {
		stat = readl(v->hw.regs + MSVDX_INTERRUPT_STATUS);
		if (stat & MSVDX_IRQ_ENABLE_MASK)
			dev_info_ratelimited(v->dev->dev,
					     "MSVDX route open: pending status 0x%08x serviced\n",
					     stat);
	}
	video_service_locked(v->dev, v);
	spin_unlock_irqrestore(&v->irq_lock, flags);
}

static void video_open_route(struct poulsback_video *v)
{
	psb_msvdx_irq(to_drm_psb_private(v->dev), true);
	video_route_service(v);
}

/* From gma_irq_publish, after a system resume opened the route. */
void poulsback_video_route_opened(struct drm_device *dev)
{
	struct poulsback_video *v;

	rcu_read_lock();
	v = rcu_dereference(video);
	if (v && v->dev == dev)
		video_route_service(v);
	rcu_read_unlock();
}

/* With the scheduler serialized or stopped. A unit in HOLD is not touched. */
static int video_reload_hw(struct poulsback_video *v, u32 *count, bool vdc_owned)
{
	unsigned long flags;
	int ret;

	if (READ_ONCE(v->state) == VIDEO_WEDGED)
		return POULSBACK_ERRSITE(-EIO);
	ret = poulsback_msvdx_hw_reload_admitted(
		v->dev, &v->hw, vdc_owned,
		&(const struct msvdx_live_gate){video_live_enter, video_gate_exit, v},
		video_reload_admit);
	if (ret) {
		/* Refused before the reset (HOLD won, the route stays closed), or failed after
		 * touching the unit. */
		video_wedge(v, ret);
		return ret;
	}
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_WEDGED) {
		v->hw.fw_ready = false;
		if (v->hw.mapped) {
			writel(0, v->hw.regs + MSVDX_HOST_INTERRUPT_ENABLE);
			(void)readl(v->hw.regs + MSVDX_HOST_INTERRUPT_ENABLE);
		}
		spin_unlock_irqrestore(&v->irq_lock, flags);
		return POULSBACK_ERRSITE(-EIO);
	}
	if (count)
		(*count)++;
	/* The reset also serves one the admission's service asked for: that panic or failure came
	 * from the firmware this replaced. */
	v->needs_reset = false;
	v->last_file_id = 0;
	v->last_ctx_id = 0;
	v->hw_ctx_tag = 0;
	v->last_failed = false;
	v->fault_reset = false;
	v->fault_bits = 0;
	v->last_mbaff = false;
	v->last_codec = 0;
	v->boot_epoch++;
	v->first_job_logged = false;
	v->fw_scratch = 0;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	video_open_route(v);
	video_release_retained(v);
	return READ_ONCE(v->state) == VIDEO_WEDGED ? POULSBACK_ERRSITE(-EIO) : 0;
}

/* The route is closed and its handler drained first: a HOLD the IRQ entered meanwhile, whose
 * cleared fw_ready would skip suspend's S3 check, refuses before any writer stop, reset or
 * power-off. */
static int video_suspend_locked(struct poulsback_video *v)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(v->dev);
	unsigned long flags;
	bool held;

	psb_msvdx_irq(dev_priv, false);
	if (dev_priv->irq_enabled)
		synchronize_irq(to_pci_dev(v->dev->dev)->irq);
	spin_lock_irqsave(&v->irq_lock, flags);
	held = v->state == VIDEO_WEDGED;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	if (held)
		return POULSBACK_ERRSITE(-EBUSY);
	return poulsback_msvdx_hw_suspend(v->dev, &v->hw);
}

/* Envelopes between interim replies, and the most a job keeps queued ahead of
 * the last acknowledged one: with the pad of a wrap they fit the to-MTX ring. */
#define VIDEO_FEED_BURST 8U
#define VIDEO_FEED_WINDOW 16U

/* Feeds JOB's next envelopes, at most a window past the last acknowledged one. Every
 * VIDEO_FEED_BURST-th envelope that is not the last requests a reply, which feeds the next ones.
 * With two bursts queued the firmware normally sees another RENDER of the context and so does not
 * save it between two slices of a picture (fw/context.s ctx_save), which costs time. */
static int video_feed_locked(struct poulsback_video *v, struct poulsback_video_job *job)
{
	while (job->msg_cursor < job->msg_count &&
	       job->msg_cursor < job->acked + VIDEO_FEED_WINDOW) {
		const u8 *src = job->msgs + (size_t)job->msg_cursor * MSVDX_RENDER_BYTES;
		int ret = poulsback_msvdx_hw_send_msg(&v->hw, src, MSVDX_RENDER_BYTES);

		if (ret == -EAGAIN)
			return POULSBACK_ERRSITE(-EIO);
		if (ret)
			return ret;
		job->irq_pending +=
			msvdx_render_interim(job->msg_cursor, job->msg_count, VIDEO_FEED_BURST);
		job->msg_cursor++;
	}
	return 0;
}

/* Drops the space the directory named before this job, once nothing can use it; a HOLD keeps it. */
static void video_put_old_pd(struct poulsback_video *v)
{
	struct poulsback_vm *old;
	unsigned long flags;
	bool wedged;

	spin_lock_irqsave(&v->irq_lock, flags);
	old = v->pd_vm_old;
	wedged = v->state == VIDEO_WEDGED;
	if (!wedged)
		v->pd_vm_old = NULL;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	if (old && !wedged)
		poulsback_vm_put(old);
}

/* A resubmitted picture's end: its cost, from its last CMD_FAILED to now and to the replay's feed,
 * into the counters and one line. */
static void video_resubmit_end_locked(struct poulsback_video *v,
				      const struct poulsback_video_job *job, bool ok)
{
	u64 now = ktime_get_ns();
	u32 us = (u32)min_t(u64, div_u64(now - job->failed_ns, NSEC_PER_USEC), U32_MAX);
	u32 reset_us =
		job->refed_ns ? (u32)div_u64(job->refed_ns - job->failed_ns, NSEC_PER_USEC) : 0;

	if (ok)
		v->resubmit.ok++;
	else
		v->resubmit.failed++;
	v->resubmit.us_sum += us;
	if (us > v->resubmit.us_max)
		v->resubmit.us_max = us;
	dev_info_ratelimited(
		v->dev->dev,
		"MSVDX resubmit: picture fence=0x%08x replayed as fence=0x%08x %s in %u us "
		"(reset and feed %u us, %u msgs, resubmit %u, attempt %u, codec=%s)\n",
		job->failed_fence, job->fence_val, ok ? "completed" : "failed", us, reset_us,
		job->msg_count, v->resubmit.count, job->retries + 1U, video_codec_name(job->codec));
}

/* Ends JOB, off the unit. With FENCE_ERR its buffers are retained until the reset. */
static void video_end_job_locked(struct poulsback_video *v, struct poulsback_video_job *job,
				 int fence_err)
{
	if (fence_err) {
		v->failed_count++;
		if (job->retries)
			video_resubmit_end_locked(v, job, false);
		v->needs_reset = true;
		video_retain_job_locked(v, job);
		video_fail_job_fences(job, fence_err);
		return;
	}
	v->completed_count++;
	if (job->retries)
		video_resubmit_end_locked(v, job, true);
	else
		v->resubmit.run = v->resubmit.vc1_run = 0;
	if (v->fault_rearm)
		v->fault_rearm--;
	if (job->done)
		dma_fence_signal(job->done);
}

static struct poulsback_video_job *video_detach_active_locked(struct poulsback_video *v)
{
	struct poulsback_video_job *job = v->active_job;
	u64 now = ktime_get_ns();

	if (job && now > v->busy_start_ns)
		v->busy_ns += now - v->busy_start_ns;
	v->active_job = NULL;
	return job;
}

static void video_complete_active_locked(struct poulsback_video *v, int fence_err)
{
	struct poulsback_video_job *job = video_detach_active_locked(v);

	if (job)
		video_end_job_locked(v, job, fence_err);
}

/* A replay must start from the state the picture started from: MPEG-4 restores its front end from
 * the page at every picture, and the failed attempt saved over it. One job runs at a time, and
 * retry_job holds the scheduler, so the buffer is this job's. The MSVDX writes the page by DMA:
 * flushed around each copy. */
static void video_state_snapshot(struct poulsback_video *v, struct poulsback_video_job *job,
				 bool retry)
{
	u8 *page;

	if (!job->state_page || job->codec == MSVDX_VALIDATE_CODEC_MPEG2)
		return;
	page = page_address(job->state_page);
	if (!retry) {
		clflush_cache_range(page, VIDEO_STATE_SNAP_BYTES);
		memcpy(v->state_snap, page, VIDEO_STATE_SNAP_BYTES);
	} else {
		memcpy(page, v->state_snap, VIDEO_STATE_SNAP_BYTES);
		clflush_cache_range(page, VIDEO_STATE_SNAP_BYTES);
	}
}

/* Feeds JOB from its first envelope; RETRY: the resubmit of v->retry_job, whose fence exists,
 * unsignalled. Nonzero when it failed before the job had a fence. A resubmitted picture is then
 * already kept by a HOLD, since prepare and reload fail only into HOLD. */
static int video_launch_job(struct poulsback_video *v, struct poulsback_video_job *job, bool retry)
{
	struct dma_fence *done;
	unsigned long flags;
	u32 pd, fence_val;
	bool need_reset, need_switch, wipe_rendec, new_codec;
	int ret;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state != VIDEO_READY) {
		spin_unlock_irqrestore(&v->irq_lock, flags);
		return POULSBACK_ERRSITE(-EIO);
	}
	need_reset = v->needs_reset;
	v->needs_reset = false;
	need_switch = !need_reset &&
		      msvdx_validate_switch_needs_reload(v->last_mbaff, v->last_codec, job->codec);
	/* File IDs are never 0, and a reload sets last_file_id to 0: the first
	 * job after a load, reload or resume and every change of file wipe. */
	wipe_rendec = v->last_file_id != job->file_id;
	spin_unlock_irqrestore(&v->irq_lock, flags);

	if (need_reset || need_switch) {
		bool powered = false;

		if (v->hw.platform->power_islands && !gma_display_get(v->dev)) {
			powered = gma_power_begin(v->dev, false);
			if (!powered)
				gma_display_put(v->dev);
		}
		ret = video_reload_hw(v, need_reset ? &v->reset_count : &v->switch_reloads,
				      powered);
		if (powered) {
			gma_power_end(v->dev);
			gma_display_put(v->dev);
		}
		if (ret)
			return POULSBACK_ERRSITE(-EIO);
		wipe_rendec = true;
	}

	/* Under irq_lock and only while READY: from here on a HOLD holds this job's space and,
	 * until the prepared directory is bound, the one it named before. */
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state != VIDEO_READY) {
		spin_unlock_irqrestore(&v->irq_lock, flags);
		return POULSBACK_ERRSITE(-EIO);
	}
	if (v->pd_vm != job->vm) {
		v->pd_vm_old = v->pd_vm;
		v->pd_vm = poulsback_vm_get(job->vm);
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
	/* Prepared in the unbound directory set, bound below: a unit that enters HOLD meanwhile
	 * keeps its bound directory. */
	video_state_snapshot(v, job, retry);
	if (poulsback_msvdx_hw_prepare_job(
		    &v->hw, job->vm, job->bo_info, job->bo_count, job->cmd_buf, job->cmd_len,
		    job->state_page, wipe_rendec,
		    &(const struct msvdx_live_gate){video_prep_enter, video_gate_exit, v}))
		return POULSBACK_ERRSITE(-EIO);

	if (!retry) {
		job->spare->owner = v;
		done = &job->spare->base;
		job->spare = NULL;
		__module_get(THIS_MODULE);
		atomic_inc(&v->fences);
		dma_fence_init(done, &video_fence_ops, &v->fence_lock, v->fence_context,
			       ++v->fence_seqno);
		WRITE_ONCE(job->done, done);
	}

	pd = poulsback_msvdx_hw_prepared_pd(&v->hw);
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state != VIDEO_READY || v->active_job) {
		/* The prepared directory names this job's BOs: the HOLD keeps them through pd_vm,
		 * and the job is held too, unless the HOLD already took it from retry_job. */
		video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
		if (!job->held) {
			job->held = true;
			video_fail_job_fences(job, -EIO);
		}
		spin_unlock_irqrestore(&v->irq_lock, flags);
		return 0;
	}
	if (retry) {
		v->retry_job = NULL;
		job->retry_queued = false;
	}
	v->last_failed = false;
	v->last_mbaff = job->mbaff;
	/* A new tag makes the firmware load what CONDITIONAL_SKIP skips within one
	 * context: on a change of file, of context or of codec (VA reuses a freed
	 * context slot's ID for the next context, whatever its codec). */
	new_codec = v->last_codec != job->codec;
	v->last_codec = job->codec;
	if (new_codec || v->last_file_id != job->file_id || v->last_ctx_id != job->context_id ||
	    !v->hw_ctx_tag) {
		if (++v->hw_ctx_tag == 0U)
			v->hw_ctx_tag = 1U;
		v->last_file_id = job->file_id;
		v->last_ctx_id = job->context_id;
	}
	fence_val = ++v->hw_fence;
	if (!fence_val)
		fence_val = ++v->hw_fence;
	if (retry)
		job->refed_ns = ktime_get_ns();
	job->fence_val = fence_val;
	job->msg_cursor = 0;
	job->irq_pending = 0;
	job->acked = 0;
	v->active_job = job;
	v->busy_start_ns = ktime_get_ns();
	msvdx_proto_stamp_renders(job->msgs, job->msg_count, pd, v->hw_ctx_tag, fence_val,
				  VIDEO_FEED_BURST);
	ret = poulsback_msvdx_hw_bind_prepared(&v->hw);
	if (!ret)
		ret = video_feed_locked(v, job);
	if (ret) {
		video_wedge_locked(v, ret);
	} else if (need_reset) {
		v->watch_fence = fence_val;
		v->watch_left = VIDEO_WATCH_POLLS;
		schedule_delayed_work(&v->watch_work, msecs_to_jiffies(VIDEO_WATCH_MS));
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
	/* The bind's INVALDC dropped the old space's translations. */
	video_put_old_pd(v);
	return 0;
}

static struct dma_fence *video_run_job(struct drm_sched_job *sched_job)
{
	struct poulsback_video_job *job = container_of(sched_job, struct poulsback_video_job, base);
	struct poulsback_video *v;
	int ret;

	/* Serialized by the scheduler; never takes video_lock
	 * so the park under video_lock (video_sched_park) cannot deadlock. */
	v = rcu_dereference_protected(video, true);
	if (!v || READ_ONCE(v->state) != VIDEO_READY)
		return ERR_PTR(POULSBACK_ERRSITE(-EIO));
	if (sched_job->s_fence->finished.error)
		return ERR_PTR(POULSBACK_REFUSE(-ECANCELED));
	ret = video_launch_job(v, job, false);
	if (ret)
		return ERR_PTR(ret);
	return dma_fence_get(job->done);
}

/* Runs the reset the HW_PANIC left pending, then feeds the whole picture again. Never under
 * video_lock, which the quiesce holds while it flushes this. */
static void video_retry_work(struct work_struct *work)
{
	struct poulsback_video *v = container_of(work, struct poulsback_video, retry_work);
	struct poulsback_video_job *job;
	unsigned long flags;
	bool pause;

	spin_lock_irqsave(&v->irq_lock, flags);
	job = v->retry_job;
	pause = job && job->retries > 1;
	spin_unlock_irqrestore(&v->irq_lock, flags);
	if (pause) {
		usleep_range(VIDEO_RETRY_DELAY_US,
			     VIDEO_RETRY_DELAY_US + VIDEO_RETRY_DELAY_US / 4U);
		/* Only a HOLD takes the picture meanwhile. */
		spin_lock_irqsave(&v->irq_lock, flags);
		job = v->retry_job;
		spin_unlock_irqrestore(&v->irq_lock, flags);
	}
	if (job)
		(void)video_launch_job(v, job, true);
}

/* The post-reset watch, until the unit's first reply (docs/internals/video/va-driver.md,
 * "Completion, recovery and HOLD"). After a bit-26 reset the first job's command fetch can fault
 * with no MSVDX interrupt reaching the display controller, and the faulted unit's reads hold the
 * shared memory bus: SGX can time out too before the 2 s job timeout. So an enabled event that is
 * pending is serviced as the handler would. */
static void video_watch_work(struct work_struct *work)
{
	struct poulsback_video *v =
		container_of(to_delayed_work(work), struct poulsback_video, watch_work);
	unsigned long flags;
	bool again = false;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_READY && v->active_job && v->watch_left &&
	    v->active_job->fence_val == v->watch_fence && v->hw.mapped && v->hw.power_on) {
		u32 stat = readl(v->hw.regs + MSVDX_INTERRUPT_STATUS);

		v->watch_left--;
		if (stat & MSVDX_IRQ_ENABLE_MASK) {
			video_service_locked(v->dev, v);
			v->irq_missed++;
			if (stat & MSVDX_IRQ_MMU_FAULT)
				dev_warn_ratelimited(
					v->dev->dev,
					"MSVDX status 0x%08x after a reset: fault "
					"serviced by the post-reset watch (%u missed)\n",
					stat, v->irq_missed);
		}
		again = v->state == VIDEO_READY && v->active_job &&
			v->active_job->fence_val == v->watch_fence && v->watch_left;
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
	if (again)
		schedule_delayed_work(&v->watch_work, msecs_to_jiffies(VIDEO_WATCH_MS));
}

static void video_free_job(struct drm_sched_job *sched_job)
{
	struct poulsback_video_job *job = container_of(sched_job, struct poulsback_video_job, base);
	drm_sched_job_cleanup(sched_job);
	if (job->held)
		return;
	video_job_release(job);
}

static void video_read_rings(const struct poulsback_msvdx_hw *hw, u32 r[4])
{
	r[0] = readl(hw->regs + MSVDX_COMMS_TO_MTX_RD);
	r[1] = readl(hw->regs + MSVDX_COMMS_TO_MTX_WRT);
	r[2] = readl(hw->regs + MSVDX_COMMS_TO_HOST_RD);
	r[3] = readl(hw->regs + MSVDX_COMMS_TO_HOST_WRT);
}

/* The three to-host ring words from the read pointer RD on: an unread reply's header, fence or
 * panic word and status. */
static void video_read_host_words(const struct poulsback_msvdx_hw *hw, u32 rd, u32 h[3])
{
	u32 i;

	for (i = 0; i < 3U; i++)
		h[i] = readl(hw->regs + MSVDX_TO_HOST_RING + ((rd + i) % MSVDX_TO_HOST_WORDS) * 4U);
}

/* The unit at a failed picture, after the state check, which has switched every clock on: the
 * clocks, the MMU's status, the memory requests in flight and the MTX's enable word. A word not
 * read stays all ones: nothing is read behind the first all ones, and the MTX's word only with
 * every clock on. */
static void video_read_unit_words(const struct poulsback_msvdx_hw *hw, u32 words[4])
{
	static const u16 regs[4] = {MSVDX_MAN_CLK_ENABLE, MSVDX_MMU_STATUS, MSVDX_MMU_MEM_REQ,
				    MSVDX_MTX_ENABLE};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		words[i] = U32_MAX;
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		if (regs[i] == MSVDX_MTX_ENABLE && words[0] != MSVDX_CLK_ALL)
			return;
		words[i] = readl(hw->regs + regs[i]);
		if (words[i] == U32_MAX)
			return;
	}
}

/* On a chip with power islands the display controller's registers answer only with the display and
 * video decoder islands powered. */
static bool video_vdc_readable(const struct poulsback_video *v)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(v->dev);
	u32 display, decoder;

	if (!dev_priv->vdc_reg || !v->hw.mapped || !v->hw.power_on)
		return false;
	if (!v->hw.platform->power_islands)
		return true;
	if (!dev_priv->ospm_base || !dev_priv->apm_base)
		return false;
	display = inl(dev_priv->ospm_base + PSB_PM_SSS);
	decoder = inl(dev_priv->apm_base + PSB_APM_STS);
	return display != U32_MAX && !(display & PSB_PWRGT_DISPLAY_MASK) && decoder != U32_MAX &&
	       !(decoder & PSB_PWRGT_VID_DEC_MASK);
}

static bool video_read_vdc_clocks(const struct poulsback_video *v, u32 *cg, u32 *lp)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(v->dev);

	if (!v->hw.platform->vdc_clock_gate || !video_vdc_readable(v))
		return false;
	if (cg)
		*cg = PSB_RVDC32(PSB_MSVDX_CLOCKGATING);
	if (lp)
		*lp = PSB_RVDC32(MRST_PERF_MODE);
	return true;
}

/* The display controller's words tell whether the MSVDX route was open and latched, the to-host
 * words which reply waits unread. */
static void video_log_timeout_state(const struct poulsback_video *v, u32 host_rd)
{
	static const u16 regs[] = {
		MSVDX_HOST_INTERRUPT_ENABLE, MSVDX_CONTROL,
		MSVDX_MMU_CONTROL0,	     MSVDX_MMU_BANK_INDEX,
		MSVDX_MMU_DIR_LIST_BASE0,    MSVDX_MMU_DIR_LIST_BASE1,
		MSVDX_MMU_DIR_LIST_BASE2,    MSVDX_MMU_DIR_LIST_BASE3,
		MSVDX_RENDEC_BASE_ADDR0,     MSVDX_RENDEC_BASE_ADDR1,
	};
	struct drm_psb_private *dev_priv = to_drm_psb_private(v->dev);
	u32 val[ARRAY_SIZE(regs)], vdc[3] = {U32_MAX, U32_MAX, U32_MAX}, h[3], i;

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		val[i] = readl(v->hw.regs + regs[i]);
	if (video_vdc_readable(v)) {
		vdc[0] = PSB_RVDC32(PSB_INT_ENABLE_R);
		vdc[1] = PSB_RVDC32(PSB_INT_IDENTITY_R);
		vdc[2] = PSB_RVDC32(PSB_INT_MASK_R);
	}
	video_read_host_words(&v->hw, host_rd, h);
	drm_err(v->dev,
		"MSVDX job timeout state: hie=0x%08x ctl=0x%08x ctrl0=0x%08x bank=0x%08x "
		"dir=%08x/%08x/%08x/%08x rendec=%08x/%08x vdc ier=0x%08x iir=0x%08x "
		"imr=0x%08x h=%08x/%08x/%08x\n",
		val[0], val[1], val[2], val[3], val[4], val[5], val[6], val[7], val[8], val[9],
		vdc[0], vdc[1], vdc[2], h[0], h[1], h[2]);
}

static void video_dump_timeout_locked(struct poulsback_video *v)
{
	const struct poulsback_video_job *named = video_named_job(v);
	u32 r[4], pc0, pc1, pc2, sr;
	u32 cg = U32_MAX, lp = U32_MAX;

	if (!v->hw.mapped || !v->hw.power_on)
		return;

	video_read_rings(&v->hw, r);
	pc0 = poulsback_msvdx_hw_read_pc(&v->hw);
	udelay(20);
	pc1 = poulsback_msvdx_hw_read_pc(&v->hw);
	udelay(20);
	pc2 = poulsback_msvdx_hw_read_pc(&v->hw);
	sr = readl(v->hw.regs + MSVDX_VEC_SHIFTREG_CONTROL);
	(void)video_read_vdc_clocks(v, &cg, &lp);
	drm_err(v->dev,
		"MSVDX job timeout: irq=0x%08x mmu=0x%08x clk=0x%08x fw_stat=0x%08x "
		"cnt=%u mtx=%u/%u host=%u/%u en=0x%08x st=0x%08x fault=0x%08x "
		"pc=0x%08x/0x%08x/0x%08x mreq=0x%08x dmac=0x%08x rnd=0x%08x "
		"scr=0x%08x sr=0x%08x cg=0x%08x lp=0x%08x fence=0x%08x codec=%s\n",
		readl(v->hw.regs + MSVDX_INTERRUPT_STATUS), readl(v->hw.regs + MSVDX_MMU_STATUS),
		readl(v->hw.regs + MSVDX_MAN_CLK_ENABLE), readl(v->hw.regs + MSVDX_COMMS_FW_STATUS),
		readl(v->hw.regs + MSVDX_COMMS_MSG_COUNTER), r[0], r[1], r[2], r[3],
		readl(v->hw.regs + MSVDX_MTX_ENABLE), readl(v->hw.regs + MSVDX_MTX_STATUS),
		readl(v->hw.regs + MSVDX_MTX_FAULT0), pc0, pc1, pc2,
		readl(v->hw.regs + MSVDX_MMU_MEM_REQ), readl(v->hw.regs + MSVDX_DMAC_COUNT_CH0),
		readl(v->hw.regs + MSVDX_RENDEC_STATUS), readl(v->hw.regs + MSVDX_COMMS_SCRATCH),
		sr, cg, lp, named ? named->fence_val : 0, video_job_codec(named));
	video_log_timeout_state(v, r[2]);
}

/* Every timeout but one after the teardown requeues its job, so that free_job runs, which keeps a
 * held job's resources. */
static enum drm_gpu_sched_stat video_timedout_job(struct drm_sched_job *sched_job)
{
	struct poulsback_video_job *job = container_of(sched_job, struct poulsback_video_job, base);
	struct poulsback_video *v;
	unsigned long flags;
	bool dumped = false;

	rcu_read_lock();
	v = rcu_dereference(video);
	if (!v) {
		rcu_read_unlock();
		return DRM_GPU_SCHED_STAT_RESET;
	}
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_WEDGED) {
		spin_unlock_irqrestore(&v->irq_lock, flags);
		rcu_read_unlock();
		return poulsback_sched_requeue(sched_job);
	}
	/* An event no interrupt delivered (video_watch_work). For the job the unit runs, the active
	 * one or a CMD_FAILED's picture whose HW_PANIC has not come, the status is serviced as the
	 * handler would. A stale timeout services nothing: another job, or a reload, owns the
	 * unit. */
	if ((v->active_job == job || (v->retry_job == job && !job->retry_queued)) && v->hw.mapped &&
	    v->hw.power_on) {
		u32 stat = readl(v->hw.regs + MSVDX_INTERRUPT_STATUS);

		if (stat & MSVDX_IRQ_ENABLE_MASK) {
			video_dump_timeout_locked(v);
			dumped = true;
			video_service_locked(v->dev, v);
			dev_warn(v->dev->dev,
				 "MSVDX job timeout: status 0x%08x pending without an interrupt; "
				 "serviced (%u missed)\n",
				 stat, ++v->irq_missed);
			if (v->state == VIDEO_WEDGED) {
				spin_unlock_irqrestore(&v->irq_lock, flags);
				rcu_read_unlock();
				return poulsback_sched_requeue(sched_job);
			}
		}
	}
	/* A CMD_FAILED to be resubmitted whose HW_PANIC never came fails its picture. After the HW_PANIC
	 * (retry_queued) the resubmit owns it, and its timeout is stale like a completed job's. */
	if (v->retry_job == job && !job->retry_queued) {
		v->retry_job = NULL;
		video_end_job_locked(v, job, -EIO);
	}
	/* A stale timeout: the job completed, or another job runs. */
	if (v->active_job != job || (job->done && dma_fence_is_signaled(job->done))) {
		spin_unlock_irqrestore(&v->irq_lock, flags);
		rcu_read_unlock();
		return poulsback_sched_requeue(sched_job);
	}
	if (!dumped)
		video_dump_timeout_locked(v);
	video_wedge_locked(v, POULSBACK_ERRSITE(-ETIMEDOUT));
	spin_unlock_irqrestore(&v->irq_lock, flags);
	rcu_read_unlock();
	return poulsback_sched_requeue(sched_job);
}

static const struct drm_sched_backend_ops video_sched_ops = {
	.run_job = video_run_job,
	.timedout_job = video_timedout_job,
	.free_job = video_free_job,
};

/* Logs the fault state, then pauses the MMU and clears only the fault bits
 * (EMGD and Intel's GPL psb_msvdx.c write the same two words). True
 * when the bound directory maps the faulting page as its source does
 * (poulsback_msvdx_hw_peek). */
static bool video_log_mmu_fault_locked(struct drm_device *dev, struct poulsback_video *v, u32 stat)
{
	struct poulsback_video_job *job = v->active_job;
	const struct poulsback_video_job *named = video_named_job(v);
	u32 mmu_stat = readl(v->hw.regs + MSVDX_MMU_STATUS);
	u32 ctrl0 = readl(v->hw.regs + MSVDX_MMU_CONTROL0);
	u32 bank = readl(v->hw.regs + MSVDX_MMU_BANK_INDEX);
	u32 d0 = readl(v->hw.regs + MSVDX_MMU_DIR_LIST_BASE0);
	u32 d1 = readl(v->hw.regs + MSVDX_MMU_DIR_LIST_BASE1);
	u32 d2 = readl(v->hw.regs + MSVDX_MMU_DIR_LIST_BASE2);
	u32 d3 = readl(v->hw.regs + MSVDX_MMU_DIR_LIST_BASE3);
	u32 pde = 0, pte = 0, r[4], h[3];
	u32 cur = job ? job->msg_cursor : 0, cnt = job ? job->msg_count : 0;
	bool mapped;

	/* The rings lie in VEC local RAM, whose clocks an idle unit has off. */
	writel(MSVDX_CLK_ALL, v->hw.regs + MSVDX_MAN_CLK_ENABLE);
	mapped = poulsback_msvdx_hw_peek(&v->hw, job ? job->vm : NULL, mmu_stat & 0xFFFFF000U, &pde,
					 &pte);
	video_read_rings(&v->hw, r);
	video_read_host_words(&v->hw, r[2], h);
	writel(MSVDX_MMU_CTRL0_PAUSE, v->hw.regs + MSVDX_MMU_CONTROL0);
	wmb();
	writel(MSVDX_IRQ_MMU_FAULT, v->hw.regs + MSVDX_INTERRUPT_CLEAR);
	(void)readl(v->hw.regs + MSVDX_INTERRUPT_CLEAR);
	drm_err(dev,
		"MSVDX MMU fault: irq=0x%08x mmu=0x%08x ctrl0=0x%08x bank=0x%08x "
		"dir=%08x/%08x/%08x/%08x pd=0x%08x pde=0x%08x pte=0x%08x "
		"msg=%u/%u mtx=%u/%u host=%u/%u h=%08x/%08x/%08x fence=0x%08x codec=%s\n",
		stat, mmu_stat, ctrl0, bank, d0, d1, d2, d3, v->hw.msvdx_pd_phys, pde, pte, cur,
		cnt, r[0], r[1], r[2], r[3], h[0], h[1], h[2], named ? named->fence_val : 0,
		video_job_codec(named));
	return mapped;
}

/* The vendor behaviour (EMGD, Intel's GPL psb_msvdx.c: pause, clear the fault bits, reset before
 * the next job): an MMU fault on a page the bound directory maps as the job's space does (the
 * post-reset first-fetch faults seen named the mapped command page), the first since
 * VIDEO_FAULT_REARM_JOBS completions, fails the job with -EIO, keeps its buffers until the reset
 * and resets before the next job; the MMU stays paused until then, so the unit reaches no memory.
 * Before that reset, a fault bit of a requester the event has not raised yet belongs to the same
 * event. Any other fault is HOLD, as is a retain that fails. */
static bool video_fault_resets_locked(struct drm_device *dev, struct poulsback_video *v, u32 stat,
				      bool mapped)
{
	u32 bits = stat & MSVDX_IRQ_MMU_FAULT;

	if (!v->active_job) {
		if (!v->fault_reset || (bits & v->fault_bits))
			return false;
		v->fault_bits |= bits;
		drm_err_ratelimited(
			dev, "MSVDX MMU fault bits 0x%03x after the job's fault; reset pending\n",
			bits);
		return true;
	}
	if (!mapped || v->fault_rearm)
		return false;
	v->fault_reset = true;
	v->fault_bits = bits;
	v->fault_rearm = VIDEO_FAULT_REARM_JOBS;
	v->last_failed = true;
	video_complete_active_locked(v, -EIO);
	if (v->state == VIDEO_WEDGED)
		return false;
	drm_err_ratelimited(dev, "MSVDX MMU fault ended the job; reset before the next job\n");
	return true;
}

/* Safety rule S3 at the end of every job and before every reset of a running unit: a difference
 * from the programmed MMU/RENDEC state is unknown state, so the unit enters HOLD. irq_ref is
 * INTERRUPT_STATUS read before the compare. RESET_FOLLOWS: a RENDEC register left unread goes on to
 * that reset, whose read drain decides (hw_s3_after_drain). */
static bool video_state_ok_locked(struct poulsback_video *v, u32 irq_ref, bool reset_follows)
{
	struct msvdx_s3_diff d;

	switch (poulsback_msvdx_hw_check_state(&v->hw, &d, irq_ref, reset_follows)) {
	case MSVDX_S3_MATCH:
		return true;
	case MSVDX_S3_UNREAD:
		dev_warn(v->dev->dev,
			 "MSVDX S3: reg 0x%04x read 0 with bit 24 raised, re-reads %u; the reset "
			 "re-reads it after its read drain\n",
			 d.reg, d.rereads);
		return true;
	case MSVDX_S3_RECOVERED:
		dev_warn(v->dev->dev,
			 "MSVDX S3 re-read: reg 0x%04x read 0x%08x with bit 24 raised, programmed "
			 "value back after %u re-reads (%u since bind)\n",
			 d.reg, d.got, d.rereads, v->hw.s3.recovered);
		return true;
	case MSVDX_S3_HOLD:
		break;
	}
	BUILD_BUG_ON(MSVDX_S3_WINDOW_EVENTS != 4);
	if (d.window)
		drm_err(v->dev,
			"MSVDX S3 re-read ALERT: %u recoverable reads within %llu s, at "
			"%llu/%llu/%llu/%llu ms\n",
			MSVDX_S3_WINDOW_EVENTS, div_u64(MSVDX_S3_WINDOW_NS, NSEC_PER_SEC),
			div_u64(d.window_ns[0], NSEC_PER_MSEC),
			div_u64(d.window_ns[1], NSEC_PER_MSEC),
			div_u64(d.window_ns[2], NSEC_PER_MSEC),
			div_u64(d.window_ns[3], NSEC_PER_MSEC));
	drm_err(v->dev,
		"MSVDX state check: reg 0x%04x = 0x%08x, programmed 0x%08x%s, re-reads %u%s\n",
		d.reg, d.got, d.want, d.got == U32_MAX ? " (unit unreadable)" : "", d.rereads,
		d.window ? ", re-read window tripped" : "");
	video_log_mmu_fault_locked(v->dev, v, readl(v->hw.regs + MSVDX_INTERRUPT_STATUS));
	video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
	return false;
}

/* A HW_PANIC's byte 4 is no fence: our firmware sends why the job failed (msvdx_panic_reason). A
 * panic the unit recovers from (HOLD false) is rate-limited, as a stream that fails every picture
 * repeats it. */
static void video_log_panic(struct drm_device *dev, const struct poulsback_video *v,
			    const struct msvdx_reply *r, const char *tail, bool hold)
{
	static DEFINE_RATELIMIT_STATE(recovered, DEFAULT_RATELIMIT_INTERVAL,
				      DEFAULT_RATELIMIT_BURST);
	u32 info = msvdx_panic_info(r->fence_value);

	if (!hold && !__ratelimit(&recovered))
		return;

	if (msvdx_panic_reason(r->fence_value) == MSVDX_PANIC_REASON_TIMEOUT)
		drm_err(dev,
			"MSVDX firmware panic reason=%u info=0x%06x status=0x%08x"
			" (wait reg=0x%03x site=%u slice_state=0x%02x prev_pending=%u)%s\n",
			msvdx_panic_reason(r->fence_value), info, r->status_flags,
			msvdx_panic_wait_reg(info), msvdx_panic_wait_site(info),
			msvdx_panic_slice_state(info), msvdx_panic_prev_pending(info), tail);
	else
		drm_err(dev, "MSVDX firmware panic reason=%u info=0x%06x status=0x%08x%s\n",
			msvdx_panic_reason(r->fence_value), info, r->status_flags, tail);
}

/* What the engine waits on after a watchdog compare match, read only, while the firmware is parked
 * and before the reset. */
static void video_log_wdt_locked(struct poulsback_video *v)
{
	void __iomem *r = v->hw.regs;
	const u32 fw_stat = readl(r + MSVDX_COMMS_FW_STATUS), scr = readl(r + MSVDX_COMMS_SCRATCH);
	u32 dmac[MSVDX_DMAC_CHANNELS], i;

	for (i = 0; i < MSVDX_DMAC_CHANNELS; i++)
		dmac[i] = readl(r + MSVDX_DMAC_COUNT_CH0 + i * MSVDX_DMAC_CHANNEL_SPAN);
	dev_warn_ratelimited(v->dev->dev,
			     "MSVDX watchdog: ctl=0x%08x clk=0x%08x mmu=0x%08x mreq=0x%08x "
			     "dmac=%08x/%08x/%08x/%08x dirq0=0x%08x rnd=0x%08x sr=0x%08x "
			     "fe=%u be=%u/0x%05x fw_stat=0x%08x scr=0x%08x\n",
			     readl(r + MSVDX_CONTROL), readl(r + MSVDX_MAN_CLK_ENABLE),
			     readl(r + MSVDX_MMU_STATUS), readl(r + MSVDX_MMU_MEM_REQ), dmac[0],
			     dmac[1], dmac[2], dmac[3], readl(r + MSVDX_DMAC_IRQ_STAT_CH0),
			     readl(r + MSVDX_RENDEC_STATUS), readl(r + MSVDX_VEC_SHIFTREG_CONTROL),
			     readl(r + MSVDX_FE_WDTIMER), readl(r + MSVDX_BE_WDTIMER),
			     readl(r + MSVDX_BE_WDT_CONTROL), fw_stat, scr);
}

/* The failures that a resubmit may cure. INTERRUPT_STATUS bit 26 MTX_COMMAND_TIMEOUT alone, from
 * our firmware (whose HW_PANIC then names CTRL_E_DECODE), with S3 clean (checked before this) ends
 * a picture without a decode error of its own: load-gated (compositing on, not off), and the vendor
 * firmware stops on it too; most likely an internal bus timeout under memory contention with SGX
 * (docs/hardware/video-firmware.md, slice engine). The replay must be idempotent: MPEG-2 jobs write
 * no state page and predict only from surfaces or fields they do not write; a job of another codec
 * must start its picture, so that it reads no state from before the job but the page
 * video_state_snapshot puts back. Not covered: a VC-1 picture that names its own target, or one
 * surface twice, as its references reads what the failed attempt wrote. */
static bool video_retry_eligible_locked(struct poulsback_video *v,
					const struct poulsback_video_job *job, u32 status)
{
	/* Sound VC-1 pictures fail when the 3D engine works beside the decoder. A damaged one can end
	 * with the same words, so these words get no second resubmit. */
	const bool vc1 = job->codec == MSVDX_VALIDATE_CODEC_VC1 && !job->retries && status &&
			 !(status & ~MSVDX_IRQ_VC1_PASSING);

	if ((status != MSVDX_IRQ_MTX_COMMAND_TIMEOUT && !vc1) || job->retries >= VIDEO_RETRY_MAX ||
	    (job->codec != MSVDX_VALIDATE_CODEC_MPEG2 && !job->picture_start))
		return false;
	/* The storm guard counts jobs: a picture's later resubmits pass it. Damaged VC-1 pictures
	 * must not take the bit-26 resubmit from the pictures after them. */
	if (!job->retries &&
	    (vc1 ? v->resubmit.vc1_run : v->resubmit.run) >= VIDEO_RETRY_STORM_RUN) {
		v->resubmit.storms++;
		return false;
	}
	return true;
}

/* JOB (the active one, completed) is replayed instead of ended. A replay counts as a resubmit, but
 * not toward the storm guard. */
static bool video_replay_due_locked(struct poulsback_video *v, struct poulsback_video_job *job)
{
	unsigned int every = READ_ONCE(video_replay_every);

	if (!every || job->retries ||
	    (job->codec != MSVDX_VALIDATE_CODEC_MPEG2 && !job->picture_start) ||
	    ++v->replay_seen % every)
		return false;
	job = video_detach_active_locked(v);
	job->failed_ns = ktime_get_ns();
	job->failed_fence = job->fence_val;
	job->retries++;
	job->retry_queued = true;
	v->resubmit.count++;
	v->replays++;
	v->retry_job = job;
	v->needs_reset = true;
	dev_info_ratelimited(v->dev->dev,
			     "MSVDX replay (video_replay_every): picture fence=0x%08x codec=%s\n",
			     job->fence_val, video_codec_name(job->codec));
	schedule_work(&v->retry_work);
	return true;
}

/* The HW_PANIC behind the picture in retry_job, if any: true when it is the decode stop that its
 * CMD_FAILED told, the picture then due for its resubmit; otherwise the picture fails here. */
static bool video_retry_confirmed_locked(struct poulsback_video *v, const struct msvdx_reply *r)
{
	struct poulsback_video_job *job = v->retry_job;

	if (!job)
		return false;
	if (msvdx_panic_reason(r->fence_value) == MSVDX_PANIC_REASON_DECODE &&
	    r->status_flags == job->failed_status) {
		job->retries++;
		job->retry_queued = true;
		v->resubmit.count++;
		if (job->retries > 1)
			v->resubmit.again++;
		else if (job->failed_status == MSVDX_IRQ_MTX_COMMAND_TIMEOUT)
			v->resubmit.run++;
		else
			v->resubmit.vc1_run++;
		return true;
	}
	v->retry_job = NULL;
	video_end_job_locked(v, job, -EIO);
	return false;
}

/* Says once how many more messages of a picture failed after it had already failed, with the bits
 * of all their statuses, and starts the next count. */
static void video_log_more_failed(struct poulsback_video *v, u32 *more, u32 *status)
{
	if (*more)
		dev_warn_ratelimited(v->dev->dev,
				     "MSVDX CMD_FAILED fence=0x%08x irq=0x%08x, "
				     "%u more of this picture\n",
				     v->failed_fence, *status, *more);
	*more = 0;
	*status = 0;
}

/* The interrupt service, under irq_lock: from the handler, a reload's admission with the route
 * closed, the route's opening, the post-reset watch and a job timeout. A powered-off island (Oak
 * Trail APM) takes no MMIO and raises nothing. */
static void video_service_locked(struct drm_device *dev, struct poulsback_video *v)
{
	u32 stat;

	if (!v->hw.mapped || !v->hw.power_on || v->state == VIDEO_WEDGED)
		return;
	stat = readl(v->hw.regs + MSVDX_INTERRUPT_STATUS);
	if (stat & MSVDX_IRQ_MTX) {
		writel(MSVDX_IRQ_MTX, v->hw.regs + MSVDX_INTERRUPT_CLEAR);
		(void)readl(v->hw.regs + MSVDX_INTERRUPT_CLEAR);
		/* A fault that rose before the clear kept the unit's output asserted: no later
		 * edge would latch it. One that rises after the clear is a new edge. */
		stat |= readl(v->hw.regs + MSVDX_INTERRUPT_STATUS) & MSVDX_IRQ_MMU_FAULT;
	}
	if (stat & MSVDX_IRQ_MMU_FAULT) {
		if (!video_fault_resets_locked(dev, v, stat,
					       video_log_mmu_fault_locked(dev, v, stat))) {
			video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
			return;
		}
	}
	if (stat & MSVDX_IRQ_MTX) {
		struct msvdx_reply r;
		u32 more = 0, more_status = 0;
		int popped;

		while ((popped = poulsback_msvdx_hw_pop_reply(dev, &v->hw, &r)) > 0) {
			/* A reply: the unit answers; the post-reset watch ends. */
			v->watch_left = 0;
			if (r.kind != MSVDX_REPLY_FAILED)
				video_log_more_failed(v, &more, &more_status);
			switch (r.kind) {
			case MSVDX_REPLY_COMPLETED:
				if (v->active_job && r.fence_value == v->active_job->fence_val) {
					/* Replies come in order, the job's last envelope's after
					 * the interim ones. */
					bool interim = v->active_job->irq_pending > 0U;

					if (interim) {
						v->active_job->irq_pending--;
						v->active_job->acked += VIDEO_FEED_BURST;
					}
					if (interim ||
					    v->active_job->msg_cursor < v->active_job->msg_count) {
						int f = video_feed_locked(v, v->active_job);
						if (f) {
							video_wedge_locked(v, f);
							return;
						}
					} else {
						if (!video_state_ok_locked(v, stat, false))
							return;
						if (!v->first_job_logged &&
						    poulsback_debug_on(POULSBACK_DEBUG_DMESG)) {
							v->first_job_logged = true;
							drm_info(dev,
								 "MSVDX first completion: epoch=%u "
								 "submit_fence=0x%08x "
								 "reply_fence=0x%08x msgs=%u\n",
								 v->boot_epoch,
								 v->active_job->fence_val,
								 r.fence_value,
								 v->active_job->msg_count);
						}
						if (!(POULSBACK_SELFCHECK &&
						      video_replay_due_locked(v, v->active_job)))
							video_complete_active_locked(v, 0);
					}
				}
				break;
			case MSVDX_REPLY_FAILED: {
				struct poulsback_video_job *job = v->active_job;

				if (job && r.fence_value == job->fence_val) {
					u32 rings[4], unit[4];

					if (!video_state_ok_locked(v, stat, false))
						return;

					video_read_rings(&v->hw, rings);
					video_read_unit_words(&v->hw, unit);
					dev_warn_ratelimited(
						dev->dev,
						"MSVDX CMD_FAILED fence=0x%08x irq=0x%08x "
						"msg=%u/%u mtx=%u/%u host=%u/%u clk=0x%08x "
						"mmu=0x%08x mreq=0x%08x en=0x%08x\n",
						r.fence_value, r.status_flags, job->msg_cursor,
						job->msg_count, rings[0], rings[1], rings[2],
						rings[3], unit[0], unit[1], unit[2], unit[3]);
					if (r.status_flags & MSVDX_IRQ_WDT_CM0)
						video_log_wdt_locked(v);
					v->last_failed = true;
					v->failed_fence = r.fence_value;
					/* Off the unit before the HW_PANIC behind it pops:
					 * panic_action takes an active job for HOLD. */
					if (video_retry_eligible_locked(v, job, r.status_flags)) {
						v->retry_job = video_detach_active_locked(v);
						v->retry_job->failed_ns = ktime_get_ns();
						v->retry_job->failed_fence = job->fence_val;
						v->retry_job->failed_status = r.status_flags;
						break;
					}
					video_complete_active_locked(v, -EIO);
					if (v->state == VIDEO_WEDGED)
						return;
					break;
				}
				/* The messages behind the one that ended their picture. */
				if (!job && r.fence_value && r.fence_value == v->failed_fence) {
					more++;
					more_status |= r.status_flags;
					break;
				}
				video_log_more_failed(v, &more, &more_status);
				dev_warn_ratelimited(dev->dev,
						     "MSVDX CMD_FAILED fence=0x%08x irq=0x%08x\n",
						     r.fence_value, r.status_flags);
				if (job) {
					video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
					return;
				}
				break;
			}
			case MSVDX_REPLY_PANIC:
				/* Behind the CMD_FAILED that ended the job, with none fed since,
				 * the firmware is parked: a reset before the next job. Any other
				 * panic, and an expired DMA wait of ours, may leave DMA running:
				 * HOLD, of the video spaces alone. */
				if (poulsback_msvdx_hw_panic_action(
					    r.fence_value, v->active_job, v->last_failed,
					    v->fault_reset) == MSVDX_PANIC_HOLD) {
					video_log_panic(dev, v, &r, "", true);
					video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
					return;
				}
				v->last_failed = false;
				v->needs_reset = true;
				if (video_retry_confirmed_locked(v, &r)) {
					char tail[72];

					snprintf(
						tail, sizeof(tail),
						" after CMD_FAILED; reset and resubmit the picture (codec=%s)",
						video_codec_name(v->retry_job->codec));
					video_log_panic(dev, v, &r, tail, false);
					schedule_work(&v->retry_work);
					break;
				}
				if (v->state == VIDEO_WEDGED)
					return;
				video_log_panic(dev, v, &r,
						" after CMD_FAILED; reset before the next job",
						false);
				break;
			case MSVDX_REPLY_UNSUPPORTED:
				drm_err(dev, "MSVDX reply id=0x%02x fence=0x%08x status=0x%08x\n",
					r.message_id, r.fence_value, r.status_flags);
				video_wedge_locked(v, POULSBACK_ERRSITE(-EIO));
				return;
			}
		}
		video_log_more_failed(v, &more, &more_status);
		if (popped < 0) {
			video_wedge_locked(v, popped);
			return;
		}
		if (!v->active_job) {
			v->fw_scratch = readl(v->hw.regs + MSVDX_COMMS_SCRATCH);
			poulsback_msvdx_hw_set_idle_clocks(&v->hw);
		}
	}
}

void poulsback_video_irq(struct drm_device *dev)
{
	struct poulsback_video *v;
	unsigned long flags;

	rcu_read_lock();
	v = rcu_dereference(video);
	if (!v || v->dev != dev) {
		rcu_read_unlock();
		return;
	}
	spin_lock_irqsave(&v->irq_lock, flags);
	video_service_locked(dev, v);
	spin_unlock_irqrestore(&v->irq_lock, flags);
	rcu_read_unlock();
}

static void video_free_device(struct poulsback_video *v)
{
	/* A held space stays referenced: its release would keep it anyway. */
	if (v->pd_vm && v->state != VIDEO_WEDGED)
		poulsback_vm_put(v->pd_vm);
	kvfree(v->val_shadow);
	kvfree(v->val_raw);
	mutex_destroy(&v->val_lock);
	kfree(v);
}

/* Under video_lock. POWERED: the caller owns the display gate and an active runtime-PM
 * reference. */
static void video_note_vdc_clock_gate(struct poulsback_video *v, bool powered)
{
	u32 value = U32_MAX;

	if (powered && v->hw.fw_ready)
		(void)video_read_vdc_clocks(v, &value, NULL);
	if (value == U32_MAX)
		drm_info(v->dev, "MSVDX Oak Trail VDC clock gating unavailable\n");
	else
		drm_info(v->dev, "MSVDX Oak Trail VDC clock gating 0x%08x\n", value);
}

static struct poulsback_video *video_ensure_init(struct drm_device *dev, bool note_vdc,
						 bool vdc_powered)
{
	struct poulsback_video *v;
	int ret;

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (!v) {
		v = kzalloc(sizeof(*v), GFP_KERNEL);
		if (!v) {
			mutex_unlock(&video_lock);
			return ERR_PTR(POULSBACK_ERRSITE(-ENOMEM));
		}
		v->dev = dev;
		INIT_LIST_HEAD(&v->files);
		INIT_WORK(&v->retry_work, video_retry_work);
		INIT_DELAYED_WORK(&v->watch_work, video_watch_work);
		spin_lock_init(&v->irq_lock);
		spin_lock_init(&v->fence_lock);
		mutex_init(&v->val_lock);
		v->fence_context = dma_fence_context_alloc(1);
		v->val_raw = kvmalloc(MSVDX_VALIDATE_MAX_CMD_BYTES, GFP_KERNEL);
		v->val_shadow = kvmalloc(MSVDX_SHADOW_CMD_BYTES, GFP_KERNEL);
		ret = (!v->val_raw || !v->val_shadow) ? POULSBACK_ERRSITE(-ENOMEM)
						      : poulsback_msvdx_hw_map(dev, &v->hw);
		if (ret) {
			video_free_device(v);
			mutex_unlock(&video_lock);
			return ERR_PTR(ret);
		}
		v->state = VIDEO_PRESENT;
		rcu_assign_pointer(video, v);
	}
	if (v->dev != dev) {
		mutex_unlock(&video_lock);
		return ERR_PTR(POULSBACK_REFUSE(-ENODEV));
	}
	if (v->state == VIDEO_PRESENT) {
		if (!v->sched_ready) {
			ret = poulsback_sched_init(&v->sched, &video_sched_ops, 1,
						   VIDEO_JOB_TIMEOUT, "poulsback-video", dev->dev);
			if (ret) {
				mutex_unlock(&video_lock);
				return ERR_PTR(POULSBACK_ERRSITE(ret));
			}
			v->sched_ready = true;
		}
		ret = poulsback_msvdx_hw_reload_fw(dev, &v->hw, vdc_powered);
		if (!ret) {
			unsigned long flags;

			drm_info(
				dev,
				"MSVDX poulsback firmware (built in) verified & booted (bank=%u B)\n",
				v->hw.ram_bank_bytes);
			if (note_vdc)
				video_note_vdc_clock_gate(v, vdc_powered);
			spin_lock_irqsave(&v->irq_lock, flags);
			v->boot_epoch++;
			v->first_job_logged = false;
			WRITE_ONCE(v->state, VIDEO_READY);
			spin_unlock_irqrestore(&v->irq_lock, flags);
			video_open_route(v);
		} else {
			/* The unit was touched: HOLD, no retry. */
			video_wedge(v, ret);
		}
	}
	mutex_unlock(&video_lock);
	return v;
}

static int video_ioctl_enter(struct drm_device *dev, int *idx, struct poulsback_video **v_out,
			     bool info)
{
	struct poulsback_video *v;
	const struct poulsback_msvdx_platform *platform = to_drm_psb_private(dev)->ops->msvdx;
	bool note_vdc, pin_vdc, powered = false;

	if (!platform)
		return POULSBACK_REFUSE(-ENODEV);
	if (!drm_dev_enter(dev, idx))
		return POULSBACK_ERRSITE(-ENODEV);
	/* Pins power that is already on, before video_lock, for the first load behind the clock gate
	 * and INFO's sample. */
	note_vdc = info && platform->power_islands && poulsback_debug_on(POULSBACK_DEBUG_DMESG);
	pin_vdc = note_vdc;
	if (!pin_vdc && platform->vdc_clock_gate) {
		rcu_read_lock();
		v = rcu_dereference(video);
		pin_vdc = !v || READ_ONCE(v->state) == VIDEO_PRESENT;
		rcu_read_unlock();
	}
	if (pin_vdc && !gma_display_get(dev)) {
		powered = gma_power_begin(dev, false);
		if (!powered)
			gma_display_put(dev);
	}
	v = video_ensure_init(dev, note_vdc, powered);
	if (powered) {
		gma_power_end(dev);
		gma_display_put(dev);
	}
	if (IS_ERR(v)) {
		drm_dev_exit(*idx);
		return PTR_ERR(v);
	}
	*v_out = v;
	return 0;
}

int poulsback_video_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_video_info *args = data;
	struct poulsback_video *v;
	unsigned long flags;
	u32 caps = POULSBACK_VIDEO_CAP_PRESENT;
	int idx, ret;
	(void)file;

	if (args->abi != POULSBACK_VIDEO_ABI ||
	    memchr_inv((const u8 *)args + sizeof(args->abi), 0, sizeof(*args) - sizeof(args->abi)))
		return POULSBACK_REFUSE(-EINVAL);
	ret = video_ioctl_enter(dev, &idx, &v, true);
	if (ret)
		return ret;
	if (v->hw.platform->stride_mask & POULSBACK_VIDEO_STRIDE_1280)
		caps |= POULSBACK_VIDEO_CAP_STRIDE_1280;
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_READY && v->hw.fw_ready)
		caps |= POULSBACK_VIDEO_CAP_FW_READY | POULSBACK_VIDEO_CAP_CODECS | VIDEO_FW_CODECS;
	else if (v->state == VIDEO_WEDGED)
		caps |= POULSBACK_VIDEO_CAP_WEDGED;
	caps |= POULSBACK_VIDEO_CAP_RESET_GEN | POULSBACK_VIDEO_CAP_SUBMIT_LIMITS;
	if (v->ret_bos || v->ret_vm || v->ret_state)
		caps |= POULSBACK_VIDEO_CAP_RETAINED;
	*args = (struct poulsback_video_info){
		POULSBACK_VIDEO_ABI,
		0,
		caps,
		v->hw.chip_id,
		v->hw.core_id,
		v->hw.core_rev,
		v->hw.platform->stride_mask,
		v->failed_count,
		v->busy_ns,
		v->reset_gen,
		POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE,
		POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE,
		{0},
	};
	spin_unlock_irqrestore(&v->irq_lock, flags);
	drm_dev_exit(idx);
	return 0;
}

static struct poulsback_video_file *video_file_get(struct poulsback_video *v, struct drm_file *file)
{
	struct poulsback_video_file *vf;
	struct drm_gpu_scheduler *sched = &v->sched;
	int ret;

	if (!poulsback_file_vm(file))
		return ERR_PTR(POULSBACK_ERRSITE(-ENODEV));
	mutex_lock(&video_lock);
	vf = poulsback_file_video(file);
	if (vf) {
		mutex_unlock(&video_lock);
		return vf;
	}
	if (!v->sched_ready || v->state == VIDEO_WEDGED) {
		mutex_unlock(&video_lock);
		return ERR_PTR(POULSBACK_ERRSITE(-EIO));
	}
	vf = kzalloc(sizeof(*vf), GFP_KERNEL);
	if (!vf) {
		mutex_unlock(&video_lock);
		return ERR_PTR(POULSBACK_ERRSITE(-ENOMEM));
	}
	kref_init(&vf->ref);
	spin_lock_init(&vf->charge_lock);
	init_waitqueue_head(&vf->drain);
	mutex_init(&vf->push_lock);
	INIT_LIST_HEAD(&vf->link);
	ret = drm_sched_entity_init(&vf->entity, DRM_SCHED_PRIORITY_NORMAL, &sched, 1, NULL);
	if (ret) {
		mutex_destroy(&vf->push_lock);
		kfree(vf);
		mutex_unlock(&video_lock);
		return ERR_PTR(POULSBACK_ERRSITE(ret));
	}
	vf->file_id = ++v->next_file_id;
	vf->owner = v;
	__module_get(THIS_MODULE);
	atomic_inc(&v->file_states);
	list_add_tail(&vf->link, &v->files);
	poulsback_file_set_video(file, vf);
	mutex_unlock(&video_lock);
	return vf;
}

/* Each job holds its own page reference. */
static void video_file_free_state(struct poulsback_video_file *vf)
{
	u32 i;
	for (i = 0; i < ARRAY_SIZE(vf->state); i++)
		if (vf->state[i])
			put_page(vf->state[i]);
}

static int video_job_state(struct poulsback_video_file *vf, struct poulsback_video_job *job)
{
	struct page **slot = &vf->state[job->context_id];
	int ret = 0;

	mutex_lock(&vf->push_lock);
	if (!*slot) {
		*slot = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
		if (*slot)
			clflush_cache_range(page_address(*slot), PAGE_SIZE);
	}
	if (*slot) {
		get_page(*slot);
		job->state_page = *slot;
	} else {
		ret = POULSBACK_ERRSITE(-ENOMEM);
	}
	mutex_unlock(&vf->push_lock);
	return ret;
}

/* psb_exit's rcu_barrier() waits for this callback before the module text goes. */
static void video_file_free_rcu(struct rcu_head *rcu)
{
	struct poulsback_video_file *vf = container_of(rcu, struct poulsback_video_file, rcu);

	kfree(vf);
	module_put(THIS_MODULE);
}

static void video_file_free(struct kref *ref)
{
	struct poulsback_video_file *vf = container_of(ref, struct poulsback_video_file, ref);
	struct poulsback_video *v = vf->owner;

	call_rcu(&vf->rcu, video_file_free_rcu);
	atomic_dec(&v->file_states);
}

static void video_file_put(struct poulsback_video_file *vf)
{
	kref_put(&vf->ref, video_file_free);
}

void poulsback_video_file_close(struct drm_file *file)
{
	struct poulsback_video_file *vf;

	mutex_lock(&video_lock);
	vf = poulsback_file_video(file);
	if (!vf) {
		mutex_unlock(&video_lock);
		return;
	}
	poulsback_file_set_video(file, NULL);
	list_del_init(&vf->link);
	mutex_unlock(&video_lock);

	drm_sched_entity_destroy(&vf->entity);
	video_file_free_state(vf);
	mutex_destroy(&vf->push_lock);
	video_file_put(vf);
}

static u32 video_job_charge(const struct poulsback_video_job *job)
{
	return sizeof(*job) + sizeof(*job->spare) + job->cmd_len +
	       job->msg_count * MSVDX_RENDER_BYTES +
	       job->bo_count * (sizeof(*job->bos) + sizeof(*job->bo_info));
}

static bool video_file_try_charge(struct poulsback_video_file *vf, struct poulsback_video_job *job)
{
	bool room;

	spin_lock(&vf->charge_lock);
	room = !vf->queued || job->charge <= VIDEO_FILE_QUEUE_BYTES - vf->queued;
	if (room)
		vf->queued += job->charge;
	spin_unlock(&vf->charge_lock);
	if (room) {
		kref_get(&vf->ref);
		job->file = vf;
	}
	return room;
}

/* 0 once charged, -ERESTARTSYS on a signal, -EIO when MSVDX entered HOLD. */
static int video_file_charge(struct poulsback_video *v, struct poulsback_video_file *vf,
			     struct poulsback_video_job *job)
{
	job->charge = video_job_charge(job);
	for (;;) {
		long ret = wait_event_interruptible_timeout(
			vf->drain,
			video_file_try_charge(vf, job) || READ_ONCE(v->state) == VIDEO_WEDGED,
			msecs_to_jiffies(VIDEO_CHARGE_POLL_MS));
		if (ret < 0)
			return ret;
		if (job->file)
			return 0;
		if (ret)
			return POULSBACK_ERRSITE(-EIO);
	}
}

static int video_attach_deps(struct poulsback_video_job *job, struct drm_file *file, u32 in_syncobj,
			     struct ww_acquire_ctx *acquire)
{
	struct dma_fence *dep;
	u32 i;
	int ret;

	if (in_syncobj) {
		ret = drm_syncobj_find_fence(file, in_syncobj, 0, 0, &dep);
		if (!ret)
			ret = drm_sched_job_add_dependency(&job->base, dep);
		if (ret)
			return ret;
	}
	ret = drm_gem_lock_reservations(job->bos, job->bo_count, acquire);
	if (ret)
		return ret;
	for (i = 0; i < job->bo_count; i++) {
		ret = dma_resv_reserve_fences(job->bos[i]->resv, 1);
		if (!ret)
			ret = poulsback_sched_job_add_resv(&job->base, job->bos[i]->resv,
							   job->bo_info[i].write);
		if (ret) {
			drm_gem_unlock_reservations(job->bos, job->bo_count, acquire);
			return ret;
		}
	}
	return 0;
}

static void video_publish_job(struct poulsback_video_file *vf, struct poulsback_video_job *job,
			      struct ww_acquire_ctx *acquire, struct drm_syncobj *out)
{
	struct dma_fence *finished;
	u32 n = job->bo_count;

	mutex_lock(&vf->push_lock);
	drm_sched_job_arm(&job->base);
	finished = dma_fence_get(&job->base.s_fence->finished);
	while (n--) {
		enum dma_resv_usage u =
			job->bo_info[n].write ? DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;
		dma_resv_add_fence(job->bos[n]->resv, finished, u);
	}
	drm_gem_unlock_reservations(job->bos, job->bo_count, acquire);
	drm_sched_entity_push_job(&job->base);
	mutex_unlock(&vf->push_lock);
	if (out)
		drm_syncobj_replace_fence(out, finished);
	dma_fence_put(finished);
}

static int video_push_job(struct poulsback_video_file *vf, struct poulsback_video_job *job,
			  struct drm_file *file, u32 in_syncobj, u32 out_syncobj)
{
	struct ww_acquire_ctx acquire;
	struct drm_syncobj *out = out_syncobj ? drm_syncobj_find(file, out_syncobj) : NULL;
	int ret;

	if (out_syncobj && !out)
		return POULSBACK_REFUSE(-ENOENT);
	ret = poulsback_sched_job_init(&job->base, &vf->entity, file);
	if (!ret) {
		ret = video_attach_deps(job, file, in_syncobj, &acquire);
		if (ret)
			drm_sched_job_cleanup(&job->base);
		else
			video_publish_job(vf, job, &acquire, out);
	}
	if (out)
		drm_syncobj_put(out);
	return ret;
}

static bool video_bo_seen(struct drm_gem_object *const *bos, u32 n, struct drm_gem_object *obj)
{
	while (n--)
		if (bos[n] == obj)
			return true;
	return false;
}

/* MSVDX's private directory copies each listed BO's whole 4 MiB PDE windows, so a BO must lie where
 * every window holds BOs of its file alone: the general class, and the range of images and depth
 * buffers on a core without a 2D core. With one, the file's scratch page shares the first window
 * of the images. */
static bool video_span_ok(struct drm_device *dev, u64 va, u64 size)
{
	const struct poulsback_gpu *gpu = poulsback_sgx_gpu(dev);

	if (va > U32_MAX || size > U32_MAX - va)
		return false;
	if (poulsback_vm_span_ok(POULSBACK_VM_GENERAL, va, size))
		return true;
	return !gpu->twod && va >= gpu->layout->images.start &&
	       va + size <= gpu->layout->images.end;
}

static int video_resolve_bos(struct drm_device *dev, struct poulsback_video_job *job,
			     struct drm_file *file, const struct poulsback_video_submit *args,
			     struct drm_gem_object **cmd_obj, u64 *cmd_va, u64 *cmd_size)
{
	struct poulsback_video_bo *ubos = kvmalloc_array(args->bo_count, sizeof(*ubos), GFP_KERNEL);
	u32 i;
	int ret = 0;

	if (!ubos)
		return POULSBACK_ERRSITE(-ENOMEM);
	if (copy_from_user(ubos, u64_to_user_ptr(args->bos), args->bo_count * sizeof(*ubos))) {
		ret = POULSBACK_REFUSE(-EFAULT);
		goto out;
	}
	for (i = 0; i < args->bo_count; i++) {
		struct drm_gem_object *obj;
		u64 va = 0, sz = 0;
		if (ubos[i].flags & ~POULSBACK_VIDEO_BO_WRITE) {
			ret = POULSBACK_REFUSE(-EINVAL);
			goto out;
		}
		ret = poulsback_bo_resolve(file, ubos[i].handle, &obj, &va, &sz);
		if (ret)
			goto out;
		if (!video_span_ok(dev, va, sz)) {
			poulsback_bo_release(obj, job->vm);
			ret = POULSBACK_REFUSE(-EINVAL);
			goto out;
		}
		job->bos[i] = obj;
		job->bo_info[i].gpu_va = (u32)va;
		job->bo_info[i].size = (u32)sz;
		job->bo_info[i].write = (ubos[i].flags & POULSBACK_VIDEO_BO_WRITE) != 0U;
		job->bo_count = i + 1U;
		if (video_bo_seen(job->bos, i, obj)) {
			ret = POULSBACK_REFUSE(-EINVAL);
			goto out;
		}
		if (ubos[i].handle == args->cmd_bo_handle) {
			*cmd_obj = obj;
			*cmd_va = va;
			*cmd_size = sz;
		}
	}
out:
	kvfree(ubos);
	return ret;
}

static bool video_submit_args_valid(const struct poulsback_video_submit *a)
{
	if (a->abi != POULSBACK_VIDEO_ABI || a->flags || !a->cmd_bo_handle || !a->bos ||
	    a->context_id > 0xFFU)
		return false;
	if (!a->msg_count || a->msg_count > POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE)
		return false;
	/* msg_count is bounded above, so the products cannot wrap. */
	BUILD_BUG_ON(POULSBACK_VIDEO_SUBMIT_MAX_BYTES !=
		     POULSBACK_VIDEO_SUBMIT_MAX_MSGS * MSVDX_RENDER_BYTES);
	if (a->msg_bytes != a->msg_count * MSVDX_RENDER_BYTES)
		return false;
	if ((a->msg_offset & 3U) || !a->bo_count || a->bo_count > POULSBACK_VIDEO_SUBMIT_MAX_BOS)
		return false;
	return poulsback_reserved_clear(a->reserved, ARRAY_SIZE(a->reserved));
}

static int video_validate_and_repack(struct poulsback_video *v, struct poulsback_video_job *job,
				     struct drm_gem_object *cmd_obj, u64 cmd_va, u64 cmd_size,
				     const struct poulsback_video_submit *args)
{
	struct msvdx_validate_in vin;
	struct msvdx_validate_out vout;
	int ret;

	/* One layout in three headers: the RENDEC pages, the shadow command pages, which hold the
	 * largest command BO the UAPI admits, and the state page, all in the private table of one 4
	 * MiB PDE. */
	BUILD_BUG_ON(POULSBACK_VM_MSVDX_CMD_VA - POULSBACK_VM_MSVDX_RENDEC_VA !=
		     MSVDX_RENDEC_TOTAL_PAGES * 4096U);
	BUILD_BUG_ON(POULSBACK_VM_MSVDX_STATE_VA - POULSBACK_VM_MSVDX_RENDEC_VA !=
		     MSVDX_STATE_PT_INDEX * 4096U);
	BUILD_BUG_ON(MSVDX_STATE_PT_INDEX >= 1024U);
	BUILD_BUG_ON(MSVDX_SHADOW_CMD_BYTES != MSVDX_VALIDATE_MAX_CMD_BYTES ||
		     MSVDX_VALIDATE_MAX_CMD_BYTES != POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE);
	BUILD_BUG_ON(MSVDX_VALIDATE_STRIDE_512 != POULSBACK_VIDEO_STRIDE_512 ||
		     MSVDX_VALIDATE_STRIDE_1024 != POULSBACK_VIDEO_STRIDE_1024 ||
		     MSVDX_VALIDATE_STRIDE_2048 != POULSBACK_VIDEO_STRIDE_2048 ||
		     MSVDX_VALIDATE_STRIDE_4096 != POULSBACK_VIDEO_STRIDE_4096 ||
		     MSVDX_VALIDATE_STRIDE_1280 != POULSBACK_VIDEO_STRIDE_1280);
	if (!cmd_obj || !cmd_size || cmd_size > MSVDX_VALIDATE_MAX_CMD_BYTES ||
	    (u64)args->msg_offset + args->msg_bytes > cmd_size)
		return POULSBACK_REFUSE(-EINVAL);

	mutex_lock(&v->val_lock);
	ret = poulsback_bo_read(cmd_obj, 0, v->val_raw, (size_t)cmd_size);
	if (!ret) {
		vin = (struct msvdx_validate_in){
			.stride_mask = v->hw.platform->stride_mask,
			.cmd_data = v->val_raw,
			.cmd_va = (u32)cmd_va,
			.cmd_size = (u32)cmd_size,
			.msg_offset = args->msg_offset,
			.msg_bytes = args->msg_bytes,
			.msg_count = args->msg_count,
			.bos = job->bo_info,
			.bo_count = job->bo_count,
			.shadow_va = POULSBACK_VM_MSVDX_CMD_VA,
			.shadow_cap = MSVDX_SHADOW_CMD_BYTES,
			.state_va = POULSBACK_VM_MSVDX_STATE_VA,
		};
		vout = (struct msvdx_validate_out){
			.shadow_buf = v->val_shadow,
			.shadow_used = 0,
			.msgs_out = job->msgs,
		};
		if (msvdx_validate_submit(&vin, &vout) != MSVDX_OK || !vout.shadow_used) {
			ret = POULSBACK_REFUSE(-EINVAL);
		} else {
			job->cmd_buf = kvmalloc(vout.shadow_used, GFP_KERNEL);
			if (!job->cmd_buf) {
				ret = POULSBACK_ERRSITE(-ENOMEM);
			} else {
				memcpy(job->cmd_buf, v->val_shadow, vout.shadow_used);
				job->cmd_len = vout.shadow_used;
				job->codec = vout.codec;
				job->mbaff = vout.mbaff;
				job->picture_start =
					get_unaligned_le32(job->msgs + MSVDX_RENDER_OFFSET_FLAGS) &
					MSVDX_RENDER_FLAG_FIRST_SLICE;
			}
		}
	}
	mutex_unlock(&v->val_lock);
	return ret;
}

static struct poulsback_video_job *video_job_alloc(struct drm_file *file, u32 bo_count,
						   u32 msg_bytes)
{
	struct poulsback_vm *vm = poulsback_file_vm(file);
	struct poulsback_video_job *job;

	if (!vm)
		return NULL;
	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return NULL;
	job->vm = poulsback_vm_get(vm);
	job->spare = kzalloc(sizeof(*job->spare), GFP_KERNEL);
	job->bos = kvcalloc(bo_count, sizeof(*job->bos), GFP_KERNEL);
	job->bo_info = kvcalloc(bo_count, sizeof(*job->bo_info), GFP_KERNEL);
	job->msgs = kvmalloc(msg_bytes, GFP_KERNEL);
	if (!job->spare || !job->bos || !job->bo_info || !job->msgs) {
		video_job_release(job);
		return NULL;
	}
	return job;
}

int poulsback_video_submit_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_video_submit *args = data;
	struct poulsback_video *v;
	struct poulsback_video_file *vf;
	struct poulsback_video_job *job = NULL;
	struct drm_gem_object *cmd_obj = NULL;
	u64 cmd_va = 0, cmd_size = 0;
	int ret, idx;

	if (!video_submit_args_valid(args))
		return POULSBACK_REFUSE(-EINVAL);
	ret = video_ioctl_enter(dev, &idx, &v, false);
	if (ret)
		return ret;
	if (READ_ONCE(v->state) != VIDEO_READY || !v->hw.fw_ready) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto exit;
	}
	vf = video_file_get(v, file);
	if (IS_ERR(vf)) {
		ret = PTR_ERR(vf);
		goto exit;
	}

	job = video_job_alloc(file, args->bo_count, args->msg_bytes);
	if (!job) {
		ret = POULSBACK_ERRSITE(-ENOMEM);
		goto exit;
	}
	job->file_id = vf->file_id;
	job->context_id = args->context_id;
	ret = video_resolve_bos(dev, job, file, args, &cmd_obj, &cmd_va, &cmd_size);
	if (!ret)
		ret = video_job_state(vf, job);
	if (!ret)
		ret = video_validate_and_repack(v, job, cmd_obj, cmd_va, cmd_size, args);
	if (ret)
		goto free;
	job->msg_count = args->msg_count;
	ret = video_file_charge(v, vf, job);
	if (ret)
		goto free;

	ret = video_push_job(vf, job, file, args->in_syncobj, args->out_syncobj);
	if (!ret)
		job = NULL;
free:
	video_job_release(job);
exit:
	drm_dev_exit(idx);
	return ret;
}

int poulsback_video_vm_unmapped(struct poulsback_vm *vm)
{
	struct poulsback_video *v;
	unsigned long flags;
	int ret = 0;

	rcu_read_lock();
	v = rcu_dereference(video);
	if (!v) {
		rcu_read_unlock();
		return 0;
	}
	spin_lock_irqsave(&v->irq_lock, flags);
	if (v->state == VIDEO_READY && v->active_job && v->active_job->vm == vm) {
		ret = poulsback_msvdx_hw_invaldc(&v->hw);
		if (ret)
			video_wedge_locked(v, ret);
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
	rcu_read_unlock();
	return ret;
}

/* The scheduler first, so that nothing arms the timeout again, then the timeout work. Not
 * drm_sched_stop: its walk takes the running job's done callback while a timeout that already runs
 * may take that job off the pending list and wedge; drm_sched_start then never sees the job, and
 * its finished fence never signals. Parked, every job keeps its callback and its place. */
static void video_sched_park(struct poulsback_video *v)
{
	poulsback_sched_park(&v->sched);
	cancel_delayed_work_sync(&v->sched.work_tdr);
	v->quiesced = true;
}

static void video_sched_unpark(struct poulsback_video *v)
{
	v->quiesced = false;
	poulsback_sched_unpark(&v->sched);
}

static int video_quiesce_locked(struct poulsback_video *v)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(VIDEO_QUIESCE_MS);
	if (v->sched_ready && !v->quiesced)
		video_sched_park(v);
	/* retry_work, not the parked scheduler, feeds a picture awaiting its resubmit: after the
	 * flush it is the active job or a HOLD's. */
	for (;;) {
		unsigned long flags;
		bool idle;

		flush_work(&v->retry_work);
		/* One section: retry_work moves the picture from retry_job to
		 * active_job under irq_lock. */
		spin_lock_irqsave(&v->irq_lock, flags);
		idle = !v->active_job && !v->retry_job;
		spin_unlock_irqrestore(&v->irq_lock, flags);
		if (idle) {
			/* No job is left to watch. */
			cancel_delayed_work_sync(&v->watch_work);
			return 0;
		}
		if (!time_before(jiffies, deadline))
			return POULSBACK_ERRSITE(-EBUSY);
		usleep_range(500, 1000);
	}
}

/* For the PCI shutdown's gate. */
bool poulsback_video_held(struct drm_device *dev)
{
	struct poulsback_video *v;
	bool held;

	rcu_read_lock();
	v = rcu_dereference(video);
	held = v && v->dev == dev && READ_ONCE(v->state) == VIDEO_WEDGED;
	rcu_read_unlock();
	return held;
}

/* True when nothing of MSVDX is left. False when the unit, its space or its buffers stay in HOLD:
 * the caller's shared teardown then stops before any platform handback or bus mastering change. */
bool poulsback_video_unload(struct drm_device *dev)
{
	struct poulsback_video *v;
	bool kept;
	int ret;

	rcu_barrier();

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (!v || v->dev != dev) {
		mutex_unlock(&video_lock);
		return true;
	}
	ret = video_quiesce_locked(v);
	if (ret)
		video_wedge(v, ret);
	psb_msvdx_irq(to_drm_psb_private(dev), false);
	if (to_drm_psb_private(dev)->irq_enabled)
		synchronize_irq(to_pci_dev(dev->dev)->irq);
	mutex_unlock(&video_lock);

	/* The parked scheduler frees no job, and no timeout runs that could put one back: the last
	 * finished one goes here. */
	if (!ret && v->sched_ready)
		poulsback_sched_reap(&v->sched);
	rcu_barrier();
	/* A killed client's queued jobs are released by the scheduler's kill work
	 * after its close; their file states go with the last of them. */
	{
		unsigned long deadline = jiffies + msecs_to_jiffies(VIDEO_QUIESCE_MS);

		while (atomic_read(&v->file_states) && time_before(jiffies, deadline))
			usleep_range(500, 1000);
	}

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (!v || v->dev != dev) {
		mutex_unlock(&video_lock);
		return true;
	}
	kept = (v->state == VIDEO_WEDGED) || !list_empty(&v->files) ||
	       (atomic_read(&v->fences) != 0) || (atomic_read(&v->file_states) != 0);
	if (kept) {
		video_wedge(v, POULSBACK_ERRSITE(-EBUSY));
		poulsback_msvdx_hw_unmap(dev, &v->hw, true);
		drm_err(dev, "MSVDX kept at unload (files=%d states=%d fences=%d) until reboot\n",
			!list_empty(&v->files), atomic_read(&v->file_states),
			atomic_read(&v->fences));
		mutex_unlock(&video_lock);
		return false;
	}
	if (v->sched_ready) {
		poulsback_sched_fini(&v->sched, true);
		v->sched_ready = false;
	}
	poulsback_msvdx_hw_unmap(dev, &v->hw, false);
	if (v->hw.mapped) {
		/* The suspend failed: V and the hardware stay in HOLD. */
		video_wedge(v, POULSBACK_ERRSITE(-EIO));
		mutex_unlock(&video_lock);
		return false;
	}
	/* The suspend's reset stopped every writer. */
	video_release_retained(v);
	rcu_assign_pointer(video, NULL);
	mutex_unlock(&video_lock);

	synchronize_rcu();
	rcu_barrier();
	/* No work item outlives V. */
	flush_work(&v->retry_work);
	cancel_delayed_work_sync(&v->watch_work);
	video_free_device(v);
	return true;
}

static int video_sleep_park(struct drm_device *dev, bool quiesce)
{
	struct poulsback_video *v;
	int ret = 0;

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (v && v->dev == dev) {
		if (v->state == VIDEO_WEDGED) {
			ret = POULSBACK_ERRSITE(-EBUSY);
		} else {
			if (quiesce)
				ret = video_quiesce_locked(v);
			if (!ret && (quiesce || v->hw.power_on))
				ret = video_suspend_locked(v);
			if (!ret && !v->hw.power_on)
				video_release_retained(v);
			if (ret) {
				video_wedge(v, ret);
				if (quiesce && v->sched_ready && v->quiesced)
					video_sched_unpark(v);
			}
		}
	}
	mutex_unlock(&video_lock);
	return ret;
}

int poulsback_video_sleep_prepare(struct drm_device *dev)
{
	return video_sleep_park(dev, true);
}

void poulsback_video_sleep_complete(struct drm_device *dev)
{
	struct poulsback_video *v;

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (v && v->dev == dev) {
		if (v->state == VIDEO_READY && !v->hw.fw_ready)
			(void)video_reload_hw(v, NULL, true);
		if (v->sched_ready && v->quiesced)
			video_sched_unpark(v);
	}
	mutex_unlock(&video_lock);
}

int poulsback_video_sleep_suspend(struct drm_device *dev)
{
	return video_sleep_park(dev, false);
}

int poulsback_video_sleep_resume(struct drm_device *dev, int restore_error)
{
	struct poulsback_video *v;
	int ret = 0;

	mutex_lock(&video_lock);
	v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	if (!v || v->dev != dev) {
		mutex_unlock(&video_lock);
		return 0;
	}
	if (restore_error) {
		video_wedge(v, restore_error);
		mutex_unlock(&video_lock);
		return restore_error;
	}
	if (v->state == VIDEO_READY)
		ret = video_reload_hw(v, NULL, true);
	mutex_unlock(&video_lock);
	return ret;
}

static const char *video_state_name(enum video_state st)
{
	switch (st) {
	case VIDEO_PRESENT:
		return "present";
	case VIDEO_READY:
		return "ready";
	case VIDEO_WEDGED:
		return "wedged";
	default:
		return "down";
	}
}

struct video_stats_snap {
	enum video_state state;
	u64 busy_ns;
	u32 completed, failed, resets, switch_reloads, s3_reread_recovered;
	u32 s3_drain_reread_recovered, s3_unreadable_reset, irq_missed, replays;
	u32 fw_scratch;
	struct video_resubmits resubmit;
	bool fw_ready;
};

static struct poulsback_video *video_locked_get(struct drm_device *dev)
{
	struct poulsback_video *v = rcu_dereference_protected(video, lockdep_is_held(&video_lock));
	return (v && (!dev || v->dev == dev)) ? v : NULL;
}

static void video_snapshot_stats(struct poulsback_video *v, struct video_stats_snap *out)
{
	unsigned long flags;
	spin_lock_irqsave(&v->irq_lock, flags);
	*out = (struct video_stats_snap){
		.state = v->state,
		.s3_reread_recovered = v->hw.s3.recovered,
		.busy_ns = v->busy_ns,
		.completed = v->completed_count,
		.failed = v->failed_count,
		.resets = v->reset_count,
		.switch_reloads = v->switch_reloads,
		.fw_ready = v->hw.fw_ready,
	};
	out->resubmit = v->resubmit;
	out->s3_drain_reread_recovered = v->hw.s3_drain_recovered;
	out->s3_unreadable_reset = v->hw.s3_unreadable_resets;
	out->irq_missed = v->irq_missed;
	out->replays = v->replays;
	out->fw_scratch = v->fw_scratch;
	spin_unlock_irqrestore(&v->irq_lock, flags);
}

void poulsback_video_metrics(struct seq_file *m)
{
	struct poulsback_video *v;
	struct video_stats_snap snap;

	mutex_lock(&video_lock);
	v = video_locked_get(NULL);
	if (!v) {
		mutex_unlock(&video_lock);
		seq_puts(m, "video.state down\n");
		return;
	}
	video_snapshot_stats(v, &snap);
	mutex_unlock(&video_lock);

	seq_printf(m,
		   "video.state %s\nvideo.completed %u\nvideo.failed %u\n"
		   "video.resets %u\nvideo.switch_reloads %u\nvideo.s3_reread_recovered %u\n"
		   "video.busy_ns %llu\n",
		   video_state_name(snap.state), snap.completed, snap.failed, snap.resets,
		   snap.switch_reloads, snap.s3_reread_recovered, snap.busy_ns);
	seq_printf(
		m,
		"video.retries %u\nvideo.retry_ok %u\nvideo.retry_failed %u\nvideo.retry_storms %u\n"
		"video.retry_us_max %u\nvideo.retry_us_sum %llu\nvideo.retry_again %u\n",
		snap.resubmit.count, snap.resubmit.ok, snap.resubmit.failed, snap.resubmit.storms,
		snap.resubmit.us_max, snap.resubmit.us_sum, snap.resubmit.again);
	seq_printf(m,
		   "video.s3_drain_reread_recovered %u\nvideo.s3_unreadable_reset %u\n"
		   "video.irq_missed %u\n",
		   snap.s3_drain_reread_recovered, snap.s3_unreadable_reset, snap.irq_missed);
}

static int video_show(struct seq_file *m, void *unused)
{
	struct poulsback_video *v;
	struct video_stats_snap snap;
	const struct video_resubmits *r = &snap.resubmit;
	(void)unused;

	mutex_lock(&video_lock);
	v = video_locked_get(NULL);
	if (!v) {
		mutex_unlock(&video_lock);
		seq_puts(m, "state: uninitialized\n");
		return 0;
	}
	video_snapshot_stats(v, &snap);
	seq_printf(m,
		   "state: %s\nchip: 0x%04x rev 0x%02x\ncore_id: 0x%08x\ncore_rev: 0x%08x\n"
		   "fw_ready: %u\nstride_mask: 0x%x\nrings: to_mtx=%u to_host=%u\n"
		   "completed: %u\nfailed: %u\nresets: %u\nswitch_reloads: %u\n"
		   "s3_reread_recovered: %u\nbusy_ns: %llu\n",
		   video_state_name(snap.state), v->hw.chip_id, v->hw.pci_rev, v->hw.core_id,
		   v->hw.core_rev, (unsigned)snap.fw_ready, v->hw.platform->stride_mask,
		   MSVDX_TO_MTX_WORDS, MSVDX_TO_HOST_WORDS, snap.completed, snap.failed,
		   snap.resets, snap.switch_reloads, snap.s3_reread_recovered, snap.busy_ns);
	seq_printf(m,
		   "retries: %u\nretry_ok: %u\nretry_failed: %u\nretry_storms: %u\n"
		   "retry_us_max: %u\nretry_us_sum: %llu\nretry_again: %u\n",
		   r->count, r->ok, r->failed, r->storms, r->us_max, r->us_sum, r->again);
	if (POULSBACK_SELFCHECK)
		seq_printf(m, "replays: %u\n", snap.replays);
	seq_printf(m, "s3_drain_reread_recovered: %u\ns3_unreadable_reset: %u\nirq_missed: %u\n",
		   snap.s3_drain_reread_recovered, snap.s3_unreadable_reset, snap.irq_missed);
	mutex_unlock(&video_lock);
	if (snap.fw_ready)
		seq_printf(m, "fw_scratch: %u\n", snap.fw_scratch);
	else
		seq_puts(m, "fw_scratch: -\n");
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(video);

void poulsback_video_debugfs_init(struct drm_device *dev)
{
	if (!dev || !dev->primary || !dev->primary->debugfs_root)
		return;
	debugfs_create_file("poulsback_video", 0444, dev->primary->debugfs_root, dev, &video_fops);
}
