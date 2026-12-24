// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* One display owner per pipe: shows typed framebuffers and retires the images they replace
 * (docs/internals/kernel/display.md). map->base, the regmap's plane base, is DSPxBASE on Poulsbo
 * and DSPxSURF on Oak Trail (HW-GMA600-007). */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include "poulsback_errsite.h"
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_vblank.h>
#include "framebuffer.h"
#include "gem.h"
#include "gma_display.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"
#include "poulsback_bo.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_display.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_framebuffer.h"
#include "sgx535_debug.h"
#include "sgx535_source_epoch.h"

/* An atomic driver's legacy plane->fb and crtc stay NULL, so the plane state is read; the caller
 * holds the plane's lock. */
static struct drm_framebuffer *psb_plane_fb(const struct drm_plane *plane)
{
	return plane->state ? plane->state->fb : NULL;
}
static struct drm_crtc *psb_plane_crtc(const struct drm_plane *plane)
{
	return plane->state ? plane->state->crtc : NULL;
}

/* The plane takes pitches that are multiples of 64 bytes. */
static bool psb_mode_fits(const struct drm_display_mode *mode, u32 pitch, u32 cpp)
{
	return mode->hdisplay > 0 && mode->vdisplay > 0 && mode->hdisplay <= 65536 &&
	       mode->vdisplay <= 65536 && !(pitch & 63) && pitch >= (u64)mode->hdisplay * cpp;
}

/* A typed image is exactly the visible mode, at the legacy framebuffer's pitch or the visible row
 * aligned to the 2D core's 128 bytes. */
static bool psb_base_geometry(const struct drm_display_mode *mode, u32 source_stride, u32 width,
			      u32 height, u32 stride)
{
	u64 row = (u64)mode->hdisplay * 4;
	u64 aligned = (row + POULSBACK_2D_STRIDE_ALIGN - 1) & ~(u64)(POULSBACK_2D_STRIDE_ALIGN - 1);
	return mode->hdisplay > 0 && mode->vdisplay > 0 && mode->hdisplay <= 65536 &&
	       mode->vdisplay <= 65536 && !(source_stride & 63) && source_stride >= row &&
	       width == (u32)mode->hdisplay && height == (u32)mode->vdisplay &&
	       (stride == source_stride || stride == aligned);
}

/* The one layout the display source admits. ARGB8888 only where the caller shows it without
 * alpha. */
static bool psb_fb_layout(const struct drm_framebuffer *fb, bool argb)
{
	return fb->format &&
	       (fb->format->format == DRM_FORMAT_XRGB8888 ||
		(argb && fb->format->format == DRM_FORMAT_ARGB8888)) &&
	       fb->format->cpp[0] == 4 && fb->format->num_planes == 1 &&
	       fb->modifier == DRM_FORMAT_MOD_LINEAR && !fb->offsets[0];
}

/* A legacy framebuffer the owner can return to: gma500's console falls back to RGB565 when 32 bpp
 * does not fit stolen memory. */
static bool psb_legacy_layout(const struct drm_framebuffer *fb)
{
	return psb_fb_layout(fb, false) ||
	       (fb->format && fb->format->format == DRM_FORMAT_RGB565 && fb->format->cpp[0] == 2 &&
		fb->format->num_planes == 1 && fb->modifier == DRM_FORMAT_MOD_LINEAR &&
		!fb->offsets[0]);
}

static bool psb_fb_covers(const struct drm_framebuffer *fb, const struct drm_display_mode *mode)
{
	return fb->width >= (u32)mode->hdisplay && fb->height >= (u32)mode->vdisplay &&
	       psb_mode_fits(mode, fb->pitches[0], fb->format->cpp[0]);
}

/* Created and freed under every modeset lock; window.lock serializes it in between. It holds a
 * power reference and a module reference, and a reference and a gma500 pin on the legacy
 * framebuffer it found on the plane. words are the plane's PGETBL_CTL, DSPCNTR, DSPBASE, DSPSTRIDE,
 * DSPSIZE, PIPESRC and PIPECONF, read once; stride and format are the ones now stored.
 *
 * shown is the typed framebuffer on the plane (a reference), NULL for the legacy one. A late owner
 * has no legacy framebuffer, mode or words.
 *
 * held: the hardware state is unknown (a store, a stop, an unmap or an admission that failed). The
 * owner then stays for the boot. */
struct poulsback_display_owner {
	struct poulsback_display_window window;
	struct drm_crtc *crtc;
	struct drm_framebuffer *legacy, *shown;
	struct drm_display_mode mode;
	u32 pipe, stride, format, words[7];
	/* Every PIPECONF value read while the pipe ran, ORed; the pipe's witnessed stops. */
	u32 conf_seen, stops;
	bool held;
	bool rotated;
	/* Created in a mode set on Oak Trail: LINOFF was not read, so the mode set's typed base
	 * writes it 0. */
	bool linoff_unread;
	/* The overlay's show of a scaled primary failed: shown stays lit under a borrowed plane
	 * state until the next store. */
	bool lit_borrowed;
};

static struct poulsback_display_owner *psb_owner(struct drm_crtc *crtc)
{
	int pipe = to_gma_crtc(crtc)->pipe;
	return pipe >= 0 && pipe < 2
		       ? READ_ONCE(to_drm_psb_private(crtc->dev)->poulsback_display_owners[pipe])
		       : NULL;
}

bool poulsback_display_psb_pipe_held(struct drm_crtc *crtc)
{
	const struct poulsback_display_owner *o = psb_owner(crtc);
	return o && READ_ONCE(o->held);
}

bool poulsback_display_psb_source_retained(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	return READ_ONCE(p->poulsback_display_owners[0]) ||
	       READ_ONCE(p->poulsback_display_owners[1]);
}

/* The scanline is read right after the one PIPExFRAMEPIXEL read that gives both counters. All zero
 * for a disabled pipe. The caller keeps the display powered. */
struct psb_pipe_position {
	u32 frame, pixel, scanline, conf;
	bool enabled;
};
static int psb_pipe_position(struct drm_device *dev, u32 pipe, struct psb_pipe_position *at)
{
	u32 conf_reg = pipe ? PIPEBCONF : PIPEACONF;
	u32 high_reg = pipe ? PIPEBFRAMEHIGH : PIPEAFRAMEHIGH;
	u32 low_reg = pipe ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL;
	u32 high, low, scanline, again, tries;
	*at = (struct psb_pipe_position){};
	/* A disabled pipe's other registers may hang the machine (HW-DISP-001). */
	at->conf = REGISTER_READ(dev, conf_reg);
	at->enabled = at->conf & PIPEACONF_ENABLE;
	if (!at->enabled)
		return 0;
	/* High and low are not latched together: take a low between equal highs. */
	for (tries = 0; tries < 4; tries++) {
		high = REGISTER_READ(dev, high_reg) & PIPE_FRAME_HIGH_MASK;
		low = REGISTER_READ(dev, low_reg);
		scanline = REGISTER_READ(dev, conf_reg - 8);
		again = REGISTER_READ(dev, high_reg) & PIPE_FRAME_HIGH_MASK;
		if (high == again) {
			at->frame =
				(high << 8 | (low & PIPE_FRAME_LOW_MASK) >> PIPE_FRAME_LOW_SHIFT) &
				0xffffff;
			at->pixel = low & PIPE_PIXEL_MASK;
			at->scanline = scanline;
			return 0;
		}
	}
	return POULSBACK_ERRSITE(-EIO);
}
static void psb_flips_record(struct drm_device *dev, u32 kind, u32 pipe,
			     const struct psb_pipe_position *at)
{
	struct poulsback_display_flips *flips = &to_drm_psb_private(dev)->poulsback_display_flips;
	struct poulsback_display_flip_record *r;
	unsigned long flags;
	u64 ns;
	if (!sgx535_debug_on(SGX535_DEBUG_DISPLAY))
		return;
	ns = ktime_get_ns();
	spin_lock_irqsave(&dev->event_lock, flags);
	r = &flips->record[flips->count++ % ARRAY_SIZE(flips->record)];
	r->ns = ns;
	r->kind = kind;
	r->pipe = pipe;
	r->scanline = at->scanline;
	r->frame = at->frame;
	r->pixel = at->pixel;
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

/* The legacy framebuffer a typed image may replace: on an active pipe at position 0, with every
 * visible row inside its BO. */
static int psb_owner_legacy(struct drm_crtc *crtc, struct drm_framebuffer *fb)
{
	struct drm_device *dev = crtc->dev;
	struct gma_crtc *gma = to_gma_crtc(crtc);
	u64 end;
	int ret;
	if (!fb || fb->dev != dev || !psb_framebuffer_is_legacy(fb))
		return POULSBACK_ERRSITE(-EXDEV);
	ret = poulsback_framebuffer_legacy_check(fb, NULL);
	if (ret)
		return ret;
	if (gma->pipe < 0 || gma->pipe > 1 || gma->plane != gma->pipe ||
	    to_drm_psb_private(dev)->plane_to_crtc_mapping[gma->pipe] != crtc ||
	    psb_plane_crtc(crtc->primary) != crtc || !crtc->enabled || crtc->x || crtc->y ||
	    !fb->obj[0] || fb->obj[0]->dev != dev || !psb_legacy_layout(fb) ||
	    !psb_fb_covers(fb, &crtc->mode))
		return POULSBACK_ERRSITE(-EOPNOTSUPP);
	end = (u64)(crtc->mode.vdisplay - 1) * fb->pitches[0] +
	      (u64)crtc->mode.hdisplay * fb->format->cpp[0];
	return end <= fb->obj[0]->size ? 0 : POULSBACK_ERRSITE(-ERANGE);
}

/* As gma500's pipe_set_base programs it. */
static u32 psb_legacy_pixformat(const struct drm_framebuffer *fb)
{
	return fb->format->cpp[0] == 2 ? DISPPLANE_16BPP : DISPPLANE_32BPP_NO_ALPHA;
}

/* The chip's regmap must name the plane registers this file writes. Checked before any is
 * touched. */
static int psb_owner_regmap(const struct poulsback_display_owner *o)
{
	const struct psb_offset *map = &to_drm_psb_private(o->window.dev)->regmap[o->pipe];
	bool psb = IS_PSB(o->window.dev);
	if (map->cntr != (o->pipe ? DSPBCNTR : DSPACNTR) ||
	    map->base !=
		    (psb ? (o->pipe ? DSPBBASE : DSPABASE) : (o->pipe ? DSPBSURF : DSPASURF)) ||
	    (!psb && map->linoff != (o->pipe ? DSPBLINOFF : DSPALINOFF)) ||
	    map->stride != (o->pipe ? DSPBSTRIDE : DSPASTRIDE) ||
	    map->size != (o->pipe ? DSPBSIZE : DSPASIZE) ||
	    map->src != (o->pipe ? PIPEBSRC : PIPEASRC) ||
	    map->conf != (o->pipe ? PIPEBCONF : PIPEACONF))
		return POULSBACK_ERRSITE(-EXDEV);
	return 0;
}

/* words[1..6], PIPECONF last (HW-DISP-001). */
static void psb_plane_read(struct drm_device *dev, const struct psb_offset *map, u32 *words)
{
	words[1] = REGISTER_READ(dev, map->cntr);
	words[2] = REGISTER_READ(dev, map->base);
	words[3] = REGISTER_READ(dev, map->stride);
	words[4] = REGISTER_READ(dev, map->size);
	words[5] = REGISTER_READ(dev, map->src);
	words[6] = REGISTER_READ(dev, map->conf);
}

/* Whether words[1..6] show legacy in mode on pipe. Oak Trail's plane takes its size from PIPESRC,
 * so DSPxSIZE is not checked there, and DSPxLINOFF must add nothing to DSPxSURF (HW-GMA600-007). */
static bool psb_words_show(struct drm_device *dev, u32 pipe, const u32 *words, u32 linoff,
			   const struct drm_framebuffer *legacy,
			   const struct drm_display_mode *mode)
{
	u64 aperture = resource_size(to_drm_psb_private(dev)->gtt_mem);
	bool psb = IS_PSB(dev);
	return (words[1] & BIT(31)) && (words[6] & BIT(31)) &&
	       (words[1] & DISPPLANE_SEL_PIPE_MASK) ==
		       (pipe ? DISPPLANE_SEL_PIPE_B : DISPPLANE_SEL_PIPE_A) &&
	       (words[1] & DISPPLANE_PIXFORMAT_MASK) == psb_legacy_pixformat(legacy) &&
	       words[3] == legacy->pitches[0] &&
	       (!psb ||
		words[4] == ((u32)(mode->vdisplay - 1) << 16 | (u32)(mode->hdisplay - 1))) &&
	       words[5] == ((u32)(mode->hdisplay - 1) << 16 | (u32)(mode->vdisplay - 1)) &&
	       (u64)words[2] < aperture &&
	       (u64)(mode->vdisplay - 1) * words[3] +
			       (u64)mode->hdisplay * legacy->format->cpp[0] <=
		       aperture - words[2] &&
	       (psb || !linoff);
}

/* In a mode set (remode) the plane's present words may be another's, so the recorded ones are those
 * gma500's legacy mode set writes. On Oak Trail PGETBL_CTL's enable bit may read 0 after gma500
 * sets it, so only the GTT's base is compared (HW-GMA600-008). */
static int psb_owner_words(struct poulsback_display_owner *o, bool remode)
{
	struct drm_device *dev = o->window.dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	const struct psb_offset *map = &p->regmap[o->pipe];
	const struct drm_display_mode *mode = &o->mode;
	u32 *words = o->words;
	bool psb = IS_PSB(dev);
	int ret, idx;
	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	words[0] = REGISTER_READ(dev, PSB_PGETBL_CTL);
	if (remode) {
		words[1] = DISPLAY_PLANE_ENABLE |
			   (o->pipe ? DISPPLANE_SEL_PIPE_B : DISPPLANE_SEL_PIPE_A) |
			   psb_legacy_pixformat(o->legacy);
		words[2] = to_psb_gem_object(o->legacy->obj[0])->offset;
		words[3] = o->legacy->pitches[0];
		words[4] = (u32)(mode->vdisplay - 1) << 16 | (u32)(mode->hdisplay - 1);
		words[5] = (u32)(mode->hdisplay - 1) << 16 | (u32)(mode->vdisplay - 1);
		words[6] = REGISTER_READ(dev, map->conf);
	} else {
		psb_plane_read(dev, map, words);
	}
	o->conf_seen = words[6];
	if ((psb ? words[0] != (p->pge_ctl | _PSB_PGETBL_ENABLED)
		 : (words[0] & PAGE_MASK) != (p->pge_ctl & PAGE_MASK)) ||
	    (!remode &&
	     !psb_words_show(dev, o->pipe, words, psb ? 0 : REGISTER_READ(dev, map->linoff),
			     o->legacy, mode))) {
		drm_info(
			dev,
			"pipe %u plane refused: PGETBL_CTL 0x%08x (0x%08x) DSPCNTR 0x%08x DSPBASE 0x%08x DSPSTRIDE %u (%u) DSPSIZE 0x%08x PIPESRC 0x%08x PIPECONF 0x%08x mode %dx%d%s\n",
			o->pipe, words[0], p->pge_ctl | _PSB_PGETBL_ENABLED, words[1], words[2],
			words[3], o->legacy->pitches[0], words[4], words[5], words[6],
			mode->hdisplay, mode->vdisplay,
			remode ? " (a mode set: plane words from the framebuffer, not read)" : "");
		ret = POULSBACK_ERRSITE(-ESTALE);
	}
	return poulsback_display_exit(&o->window, idx, ret);
}

/* Whether crtc's running pipe no longer shows its legacy framebuffer as ps has it; Oak Trail's
 * LINOFF then holds the state's pan. False for a stopped pipe, a suspended device, an owner or a
 * typed framebuffer. The CRTC's and its primary plane's locks are held. */
static bool psb_plane_lost(struct drm_crtc *crtc, const struct drm_plane_state *ps,
			   const struct drm_display_mode *mode)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	const struct drm_framebuffer *fb = ps ? ps->fb : NULL;
	int pipe = to_gma_crtc(crtc)->pipe;
	const struct psb_offset *map;
	bool lost = false;
	u32 words[7];
	if (pipe < 0 || pipe > 1 || psb_owner(crtc) || !fb || !psb_framebuffer_is_legacy(fb) ||
	    !psb_legacy_layout(fb) || !gma_power_begin(dev, false))
		return false;
	map = &p->regmap[pipe];
	if (!sgx535_epoch_external_begin(dev)) {
		if (REGISTER_READ(dev, map->conf) & PIPEACONF_ENABLE) {
			u32 pan = (ps->src_y >> 16) * fb->pitches[0] +
				  (ps->src_x >> 16) * fb->format->cpp[0];
			psb_plane_read(dev, map, words);
			lost = !psb_words_show(
				dev, pipe, words,
				IS_PSB(dev) ? 0 : REGISTER_READ(dev, map->linoff) - pan, fb, mode);
			if (lost)
				drm_info(
					dev,
					"pipe %d plane not the driver's: DSPCNTR 0x%08x DSPBASE 0x%08x DSPSTRIDE %u (%u) DSPSIZE 0x%08x PIPESRC 0x%08x mode %dx%d: the next commit is a full mode set\n",
					pipe, words[1], words[2], words[3], fb->pitches[0],
					words[4], words[5], mode->hdisplay, mode->vdisplay);
		}
		WARN_ON(sgx535_epoch_external_end(dev));
	}
	gma_power_end(dev);
	return lost;
}

void poulsback_display_psb_plane_audit(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_crtc *crtc;
	drm_modeset_lock_all(dev);
	drm_for_each_crtc(crtc, dev)
	{
		int pipe = to_gma_crtc(crtc)->pipe;
		struct drm_crtc_commit *commit = crtc->state->commit;
		/* A commit whose registers are not written yet (the previous master's nonblocking
		 * flip or mode set) is not judged. */
		if (commit && !completion_done(&commit->hw_done))
			continue;
		if (pipe >= 0 && pipe < 2 && crtc->state->active && crtc->primary &&
		    psb_plane_lost(crtc, crtc->primary->state, &crtc->state->mode))
			WRITE_ONCE(p->poulsback_display_plane_lost[pipe], true);
	}
	drm_modeset_unlock_all(dev);
}

bool poulsback_display_psb_pipe_running(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	int pipe = to_gma_crtc(crtc)->pipe;
	bool on = false;
	if (pipe < 0 || pipe > 1 || !gma_power_begin(dev, false))
		return false;
	if (!sgx535_epoch_external_begin(dev)) {
		on = !!(REGISTER_READ(dev, to_drm_psb_private(dev)->regmap[pipe].conf) &
			PIPEACONF_ENABLE);
		WARN_ON(sgx535_epoch_external_end(dev));
	}
	gma_power_end(dev);
	return on;
}

/* The first typed show on a pipe, in a blocking commit with every modeset lock held. legacy NULL
 * makes a late owner, for which no plane word is read. A refusal leaves nothing. */
static int psb_owner_create(struct drm_crtc *crtc, struct drm_framebuffer *legacy, bool remode,
			    struct poulsback_display_owner **out)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct sgx535_epoch_snapshot epoch;
	struct poulsback_display_owner *o;
	int ret;
	sgx535_epoch_snapshot(&epoch);
	if (!epoch.bound || epoch.loss)
		return POULSBACK_ERRSITE(-ESTALE);
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;
	ret = gma_display_get(dev);
	if (ret)
		goto free;
	/* Power first, so no window exists unpowered. -EBUSY, not -EAGAIN: drmIoctl repeats EAGAIN
	 * at once, so a client would spin. */
	if (!gma_power_begin(dev, false)) {
		ret = -EBUSY;
		goto put;
	}
	ret = poulsback_display_window_init(&o->window, dev, epoch.epoch);
	if (ret)
		goto end_power;
	o->crtc = crtc;
	o->pipe = to_gma_crtc(crtc)->pipe;
	o->legacy = legacy;
	ret = psb_owner_regmap(o);
	if (!ret && legacy) {
		o->mode = crtc->mode;
		o->stride = legacy->pitches[0];
		ret = psb_owner_words(o, remode);
		o->format = o->words[1] & DISPPLANE_PIXFORMAT_MASK;
		o->linoff_unread = remode && !IS_PSB(dev);
	}
	if (!ret && !try_module_get(THIS_MODULE))
		ret = POULSBACK_ERRSITE(-ENODEV);
	if (!ret && legacy) {
		ret = psb_gem_display_pin(to_psb_gem_object(legacy->obj[0]));
		if (ret)
			module_put(THIS_MODULE);
	}
	if (ret)
		goto window;
	if (legacy)
		drm_framebuffer_get(legacy);
	WRITE_ONCE(p->poulsback_display_owners[o->pipe], o);
	*out = o;
	return 0;
window:
	poulsback_display_window_fini(&o->window);
end_power:
	gma_power_end(dev);
put:
	gma_display_put(dev);
free:
	kfree(o);
	return ret;
}

/* What a flip gives back after its vblank: a typed framebuffer's reference (old), or a legacy one's
 * gma500 pin and reference (unpin). A commit that flips both pipes arms two releases: the holder
 * owns the state, and the last to run cleans it up, so one pipe's vblank does not end the other's
 * flip. */
struct psb_flip_release {
	struct work_struct work;
	struct drm_device *dev;
	struct drm_framebuffer *old, *unpin;
	struct drm_atomic_state *state;
	struct psb_flip_release *holder;
	refcount_t users;
};
static void psb_flip_release_work(struct work_struct *work)
{
	struct psb_flip_release *r = container_of(work, struct psb_flip_release, work);
	struct psb_flip_release *h = r->holder ? r->holder : r;
	struct drm_device *dev = r->dev;
	if (r->old)
		drm_framebuffer_put(r->old);
	if (r->unpin) {
		psb_gem_unpin(to_psb_gem_object(r->unpin->obj[0]));
		drm_framebuffer_put(r->unpin);
	}
	if (r != h)
		kfree(r);
	if (refcount_dec_and_test(&h->users)) {
		if (h->state) {
			drm_atomic_helper_cleanup_planes(h->state->dev, h->state);
			drm_atomic_helper_commit_cleanup_done(h->state);
			drm_atomic_state_put(h->state);
		}
		kfree(h);
	}
	gma_display_put(dev);
}
/* Under dev->event_lock: queues the release once DRM's vblank count reached its target; true while
 * the flip is pending. */
static bool psb_flip_settle_locked(struct poulsback_display_flips *flips, u32 pipe,
				   struct drm_crtc *crtc)
{
	struct work_struct *release = flips->pending[pipe].release;
	if (!release)
		return false;
	if ((s64)(drm_crtc_vblank_count(crtc) - flips->pending[pipe].target) < 0)
		return true;
	flips->pending[pipe].release = NULL;
	queue_work(to_drm_psb_private(crtc->dev)->poulsback_display_wq, release);
	drm_crtc_vblank_put(crtc);
	return false;
}
static bool psb_flip_pending(struct drm_crtc *crtc, u32 pipe)
{
	struct drm_device *dev = crtc->dev;
	bool pending;
	spin_lock_irq(&dev->event_lock);
	pending = psb_flip_settle_locked(&to_drm_psb_private(dev)->poulsback_display_flips, pipe,
					 crtc);
	spin_unlock_irq(&dev->event_lock);
	return pending;
}
/* One vblank reference for the release and one for the event: an off pipe refuses them before the
 * store. *refs counts those taken. */
static int psb_flip_refs(struct drm_crtc *crtc, u32 *refs)
{
	int ret = drm_crtc_vblank_get(crtc);
	*refs = !ret;
	if (!ret) {
		ret = drm_crtc_vblank_get(crtc);
		*refs += !ret;
	}
	return ret;
}
/* target is the vblank count that proves the store latched. The tail may run past it before the arm
 * (another pipe's mode set, an overlay load's wait): the event then goes out at once and the
 * release is queued. Takes over release and both vblank references. */
static void psb_flip_arm(struct drm_crtc *crtc, u32 pipe, struct drm_pending_vblank_event *event,
			 struct psb_flip_release *release, u64 target)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct poulsback_display_flips *flips = &p->poulsback_display_flips;
	bool passed;
	release->dev = dev;
	INIT_WORK(&release->work, psb_flip_release_work);
	spin_lock_irq(&dev->event_lock);
	passed = (s64)(drm_crtc_accurate_vblank_count(crtc) - target) >= 0;
	if (event && !passed) {
		/* The arm samples the count again (sequence = count + 1): a vblank between the two
		 * samples would send the event a frame after the release. The target is then
		 * reached, so the event leaves DRM's list and goes now. */
		drm_crtc_arm_vblank_event(crtc, event);
		if (event->sequence != target) {
			list_del(&event->base.link);
			passed = true;
		}
	}
	if (event && passed) {
		drm_crtc_send_vblank_event(crtc, event);
		drm_crtc_vblank_put(crtc);
	}
	/* The commit's display user is still held; this one covers the release work. */
	p->poulsback_display_users++;
	flips->pending[pipe].target = target;
	flips->pending[pipe].release = &release->work;
	if (passed)
		psb_flip_settle_locked(flips, pipe, crtc);
	spin_unlock_irq(&dev->event_lock);
}

/* Oak Trail's plane A turned 180 degrees (HW-GMA600-009): DSPCNTR bit 15 with DSPLINOFF at the last
 * visible pixel and DSPSURF at the image, in the order of the vendor's Oak Trail plane path: offset
 * and surface, control, offset and surface again (the surface write arms the vblank latch).
 * Entered, under the owner's window lock. */
#define PSB_PLANE_ROTATE_180 BIT(15)
static u32 psb_turn_writes(struct poulsback_display_owner *o, bool on, u32 stride, u32 base,
			   u32 cntr, u32 *linoff)
{
	struct drm_psb_private *p = to_drm_psb_private(o->window.dev);
	const struct psb_offset *map = &p->regmap[o->pipe];
	const struct drm_display_mode *mode = &o->crtc->state->mode;
	*linoff = on ? (u32)(mode->vdisplay - 1) * stride + (u32)(mode->hdisplay - 1) * 4 : 0;
	cntr = on ? cntr | PSB_PLANE_ROTATE_180 : cntr & ~PSB_PLANE_ROTATE_180;
	iowrite32(*linoff, p->vdc_reg + map->linoff);
	iowrite32(base, p->vdc_reg + map->base);
	iowrite32(cntr, p->vdc_reg + map->cntr);
	iowrite32(*linoff, p->vdc_reg + map->linoff);
	iowrite32(base, p->vdc_reg + map->base);
	return cntr;
}
static int psb_rotate_store(struct poulsback_display_owner *o, bool on, u32 stride, u32 base)
{
	struct drm_psb_private *p = to_drm_psb_private(o->window.dev);
	const struct psb_offset *map = &p->regmap[o->pipe];
	u32 linoff;
	u32 cntr = psb_turn_writes(o, on, stride, base, ioread32(p->vdc_reg + map->cntr), &linoff);
	if (ioread32(p->vdc_reg + map->linoff) != linoff ||
	    ioread32(p->vdc_reg + map->cntr) != cntr || ioread32(p->vdc_reg + map->base) != base)
		return POULSBACK_ERRSITE(-EIO);
	o->rotated = on;
	return 0;
}

/* A pipe found off: nothing written. */
#define PSB_STORE_PIPE_OFF 1

/* On a pipe that is off only PIPECONF is read (HW-DISP-001) and the display is left again:
 * PSB_STORE_PIPE_OFF. */
static int psb_owner_store_enter(struct poulsback_display_owner *o, int *idx)
{
	struct drm_psb_private *p = to_drm_psb_private(o->window.dev);
	int ret = poulsback_display_enter(&o->window, idx);
	if (ret)
		return ret;
	if (!(ioread32(p->vdc_reg + p->regmap[o->pipe].conf) & PIPEACONF_ENABLE))
		return poulsback_display_exit(&o->window, *idx, PSB_STORE_PIPE_OFF);
	return 0;
}

/* The frame count read after the last write dates the store for the replaced image's retirement. */
static int psb_owner_store_exit(struct poulsback_display_owner *o, int idx, int ret, u32 *frame)
{
	struct psb_pipe_position at;
	if (!ret)
		ret = psb_pipe_position(o->window.dev, o->pipe, &at);
	if (!ret && !at.enabled)
		ret = POULSBACK_ERRSITE(-ESTALE);
	if (!ret) {
		o->conf_seen |= at.conf;
		psb_flips_record(o->window.dev, POULSBACK_DISPLAY_FLIP_STORE, o->pipe, &at);
		*frame = at.frame;
	}
	return poulsback_display_exit(&o->window, idx, ret);
}

/* Shows next, or the legacy framebuffer when NULL, under the owner's window lock. DSPSTRIDE and
 * DSPCNTR come before the base, as in gma500's gma_pipe_set_base: its write latches at the next
 * vblank (HW-DISP-005), and theirs with it (inferred from i915's gen3 planes). light turns on a
 * primary plane that is off on the running pipe. A readback that misses is an error, and the caller
 * holds the owner. */
static int psb_owner_store(struct poulsback_display_owner *o, struct drm_framebuffer *next,
			   bool rotate, bool light, u32 *frame)
{
	struct drm_device *dev = o->window.dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	const struct psb_offset *map = &p->regmap[o->pipe];
	struct poulsback_display_image *m = poulsback_framebuffer_image(next);
	u32 base, stride = next ? next->pitches[0] : o->words[3];
	u32 format = next ? DISPPLANE_32BPP_NO_ALPHA : o->words[1] & DISPPLANE_PIXFORMAT_MASK;
	u32 old_stride = o->stride, old_format = o->format;
	/* light: DSPSTRIDE, DSPCNTR and (Oak Trail) LINOFF before the store. */
	u32 saved[3] = {};
	bool restride = stride != o->stride;
	int ret, idx;
	if (m && !m->window)
		return POULSBACK_ERRSITE(-ESTALE);
	base = m ? poulsback_display_offset(m) : o->words[2];
	ret = psb_owner_store_enter(o, &idx);
	if (ret)
		return ret;
	/* CPU writes through WC mappings go out before the plane fetches them. */
	wmb();
	if (light) {
		saved[0] = ioread32(p->vdc_reg + map->stride);
		saved[1] = ioread32(p->vdc_reg + map->cntr);
		if (!IS_PSB(dev))
			saved[2] = ioread32(p->vdc_reg + map->linoff);
	}
	if (restride) {
		iowrite32(stride, p->vdc_reg + map->stride);
		if (ioread32(p->vdc_reg + map->stride) != stride)
			ret = POULSBACK_ERRSITE(-EIO);
		o->stride = stride;
	}
	if (!ret && (format != o->format || light)) {
		u32 cntr = (ioread32(p->vdc_reg + map->cntr) & ~DISPPLANE_PIXFORMAT_MASK) | format |
			   (light ? DISPLAY_PLANE_ENABLE : 0);
		iowrite32(cntr, p->vdc_reg + map->cntr);
		if (ioread32(p->vdc_reg + map->cntr) != cntr)
			ret = POULSBACK_ERRSITE(-EIO);
		o->format = format;
	}
	/* Oak Trail's plane fetches at DSPSURF + LINOFF (HW-GMA600-007), and a light pipe's LINOFF
	 * may still hold the last legacy pan. */
	if (!ret && light && !IS_PSB(dev)) {
		iowrite32(0, p->vdc_reg + map->linoff);
		if (ioread32(p->vdc_reg + map->linoff))
			ret = POULSBACK_ERRSITE(-EIO);
	}
	/* The old words go back, so that nothing pending latches against the shown base at its next
	 * base write (gma500's DPMS rewrites it). */
	if (ret && light) {
		iowrite32(saved[0], p->vdc_reg + map->stride);
		iowrite32(saved[1], p->vdc_reg + map->cntr);
		if (!IS_PSB(dev))
			iowrite32(saved[2], p->vdc_reg + map->linoff);
	} else if (ret) {
		if (restride)
			iowrite32(old_stride, p->vdc_reg + map->stride);
		if (o->format != old_format)
			iowrite32((ioread32(p->vdc_reg + map->cntr) & ~DISPPLANE_PIXFORMAT_MASK) |
					  old_format,
				  p->vdc_reg + map->cntr);
	}
	if (ret) {
		o->stride = old_stride;
		o->format = old_format;
	}
	/* The legacy framebuffer is never shown turned, and a new stride moves the offset. */
	rotate = rotate && m;
	if (!ret && (rotate != o->rotated || (rotate && restride)))
		ret = psb_rotate_store(o, rotate, stride, base);
	if (!ret) {
		iowrite32(base, p->vdc_reg + map->base);
		if (ioread32(p->vdc_reg + map->base) != base)
			ret = POULSBACK_ERRSITE(-EIO);
	}
	return psb_owner_store_exit(o, idx, ret, frame);
}

/* The primary plane off on its running pipe: the base write arms DSPCNTR's change for the next
 * vblank (HW-DISP-006). */
static int psb_owner_store_dark(struct poulsback_display_owner *o, u32 *frame)
{
	struct drm_psb_private *p = to_drm_psb_private(o->window.dev);
	const struct psb_offset *map = &p->regmap[o->pipe];
	u32 cntr, base;
	int ret, idx;
	ret = psb_owner_store_enter(o, &idx);
	if (ret)
		return ret;
	cntr = ioread32(p->vdc_reg + map->cntr) & ~DISPLAY_PLANE_ENABLE;
	base = ioread32(p->vdc_reg + map->base);
	iowrite32(cntr, p->vdc_reg + map->cntr);
	iowrite32(base, p->vdc_reg + map->base);
	if (ioread32(p->vdc_reg + map->cntr) != cntr || ioread32(p->vdc_reg + map->base) != base)
		ret = POULSBACK_ERRSITE(-EIO);
	return psb_owner_store_exit(o, idx, ret, frame);
}

/* -EAGAIN until the frame count is two past stored: the store latches at the next vblank, and that
 * frame is the last one read from the old buffer (HW-DISP-004, -005). */
static int psb_owner_frames_after(struct poulsback_display_owner *o, u32 stored)
{
	struct drm_device *dev = o->window.dev;
	struct psb_pipe_position at = {};
	int ret, idx;
	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	ret = psb_pipe_position(dev, o->pipe, &at);
	ret = poulsback_display_exit(&o->window, idx, ret);
	if (!ret && (!at.enabled || ((at.frame - stored) & 0xffffff) < 2))
		ret = -EAGAIN;
	return ret;
}

/* Under the window lock: 0 once m is no longer fetched. */
static int psb_owner_fetch_done(struct poulsback_display_owner *o,
				const struct poulsback_display_image *m)
{
	if (o->held)
		return -EIO;
	if (poulsback_framebuffer_image(o->shown) == m)
		return POULSBACK_ERRSITE(-ESTALE);
	if (m->replaced && m->stops == o->stops)
		return psb_owner_frames_after(o, m->frame);
	return 0;
}

/* Unmaps one image no longer fetched when a show finds the window full, but never the one ps names:
 * a nonblocking flip may not have stored it yet. -ENOSPC when there is none; a failed unmap holds
 * the owner. */
static int psb_owner_reclaim(struct poulsback_display_owner *o, const struct drm_plane_state *ps)
{
	const struct poulsback_display_image *keep = poulsback_framebuffer_image(ps->fb);
	unsigned int i;
	int ret;
	for (i = 0; i < POULSBACK_DISPLAY_IMAGES; i++) {
		struct poulsback_display_image *m = o->window.images[i];
		if (!m || m == keep || psb_owner_fetch_done(o, m))
			continue;
		ret = poulsback_display_unmap(m);
		if (ret)
			o->held = true;
		return ret;
	}
	return -ENOSPC;
}

/* window is NULL when a show reclaimed the slot. The owner outlives this: its finish flushes the
 * display queue. */
int poulsback_display_psb_retire(struct poulsback_display_image *m)
{
	struct poulsback_display_window *w = smp_load_acquire(&m->window);
	struct poulsback_display_owner *o;
	int ret = 0;
	if (!w)
		return 0;
	o = container_of(w, struct poulsback_display_owner, window);
	mutex_lock(&o->window.lock);
	if (m->window == w) {
		ret = psb_owner_fetch_done(o, m);
		if (!ret)
			ret = poulsback_display_unmap(m);
	}
	mutex_unlock(&o->window.lock);
	return ret;
}

/* The window lock is held across the stop, so no retirement reads the frame counter of a pipe that
 * is stopping (HW-DISP-001). */
void poulsback_display_psb_pipe_stopping(struct drm_crtc *crtc)
{
	struct poulsback_display_owner *o = psb_owner(crtc);
	if (o)
		mutex_lock(&o->window.lock);
}

/* Whether the pipe has stopped, from PIPECONF alone. A pipe whose state bit (30) was ever seen set
 * (Oak Trail) must now read it clear; where it never was (Poulsbo), the witness is gma500's own
 * waits plus one frame of the scanned timing. A failed witness holds the owner. Under the window
 * lock. */
static int psb_owner_witness(struct poulsback_display_owner *o,
			     const struct drm_display_mode *scanned)
{
	struct drm_device *dev = o->window.dev;
	u32 conf, busy = PIPEACONF_ENABLE;
	int ret, idx;
	if (o->held)
		return POULSBACK_ERRSITE(-EIO);
	if (o->conf_seen & PIPEACONF_PIPE_STATE)
		busy |= PIPEACONF_PIPE_STATE;
	else if (scanned->clock > 0)
		msleep(DIV_ROUND_UP((u32)scanned->htotal * (u32)scanned->vtotal,
				    (u32)scanned->clock));
	ret = poulsback_display_enter(&o->window, &idx);
	if (ret) {
		o->held = true;
		return ret;
	}
	conf = REGISTER_READ(dev, o->pipe ? PIPEBCONF : PIPEACONF);
	if (conf & busy) {
		o->held = true;
		ret = POULSBACK_ERRSITE(-EIO);
		drm_err(dev, "pipe %u not stopped: PIPECONF 0x%08x (%d)\n", o->pipe, conf, ret);
	} else {
		o->stops++;
	}
	return poulsback_display_exit(&o->window, idx, ret);
}

/* Only a stop that replaced images wait for needs a witness. */
int poulsback_display_psb_pipe_stopped(struct drm_crtc *crtc,
				       const struct drm_display_mode *scanned)
{
	struct poulsback_display_owner *o = psb_owner(crtc);
	bool pending = false;
	unsigned int i;
	int ret = 0;
	if (!o)
		return 0;
	for (i = 0; i < POULSBACK_DISPLAY_IMAGES; i++) {
		const struct poulsback_display_image *m = o->window.images[i];
		pending |= m && m->replaced && m->stops == o->stops;
	}
	if (pending && !o->held)
		ret = psb_owner_witness(o, scanned);
	mutex_unlock(&o->window.lock);
	return ret;
}

/* Writes only, before the plane is armed, so a lit plane never reads past the image or with the old
 * mode's offset; the commit's dated store follows once the pipe runs. cntr is DSPCNTR as gma500
 * just wrote it. */
int poulsback_display_psb_mode_base(struct drm_crtc *crtc, struct drm_framebuffer *fb, u32 cntr)
{
	struct poulsback_display_owner *o = psb_owner(crtc);
	struct poulsback_display_image *m = poulsback_framebuffer_image(fb);
	struct drm_psb_private *p = to_drm_psb_private(crtc->dev);
	bool turn = !!(crtc->primary->state->rotation & DRM_MODE_ROTATE_180);
	const struct psb_offset *map;
	int ret, idx;
	if (!o || !m || !m->window)
		return POULSBACK_ERRSITE(-ESTALE);
	map = &p->regmap[o->pipe];
	mutex_lock(&o->window.lock);
	ret = o->held ? -EIO : poulsback_display_enter(&o->window, &idx);
	if (!ret) {
		u32 stride = fb->pitches[0], base = poulsback_display_offset(m), linoff;
		wmb();
		iowrite32(stride, p->vdc_reg + map->stride);
		/* On Oak Trail LINOFF is also written where it was never read: under a late owner,
		 * and under one created in a mode set. */
		if (turn || o->rotated || ((!o->legacy || o->linoff_unread) && !IS_PSB(crtc->dev)))
			(void)psb_turn_writes(o, turn, stride, base, cntr, &linoff);
		else
			iowrite32(base, p->vdc_reg + map->base);
		o->linoff_unread = false;
		o->rotated = turn;
		o->stride = stride;
		o->format = cntr & DISPPLANE_PIXFORMAT_MASK;
		p->poulsback_display_unturn[o->pipe] = false;
		ret = poulsback_display_exit(&o->window, idx, 0);
	}
	mutex_unlock(&o->window.lock);
	/* A late owner keeps no console pinned: the legacy framebuffer the pipe showed before is no
	 * longer fetched once this mode set stopped the pipe. */
	if (!ret && !o->legacy)
		gma_crtc_scanout_release(gma_crtc_scanout_swap(crtc, NULL));
	return ret;
}

/* The need is the pipe's, not the owner's: a legacy change finishes the owner first. Every modeset
 * lock held. */
bool poulsback_display_psb_unturn(struct drm_crtc *crtc)
{
	struct drm_psb_private *p = to_drm_psb_private(crtc->dev);
	struct poulsback_display_owner *o = psb_owner(crtc);
	u32 pipe = to_gma_crtc(crtc)->pipe;
	if (pipe > 1 || !p->poulsback_display_unturn[pipe])
		return false;
	p->poulsback_display_unturn[pipe] = false;
	if (o) {
		mutex_lock(&o->window.lock);
		o->rotated = false;
		mutex_unlock(&o->window.lock);
	}
	return true;
}

bool poulsback_display_psb_stopped_back(struct drm_crtc *crtc, struct drm_framebuffer *old,
					struct drm_framebuffer *fb)
{
	const struct poulsback_display_owner *o = psb_owner(crtc);
	return o && o->legacy && fb == o->legacy && poulsback_framebuffer_is_object(old);
}

/* The plane shows a legacy framebuffer, or nothing on a disabled CRTC: no typed image is
 * fetched. */
static bool psb_owner_untyped(const struct poulsback_display_owner *o)
{
	struct drm_framebuffer *fb = psb_plane_fb(o->crtc->primary);
	if (fb)
		return !poulsback_framebuffer_is_object(fb);
	return o->crtc->state && !o->crtc->state->enable;
}

/* Frees an idle owner; -EBUSY while it is not idle, -EIO when held. No register or GTT word is
 * written. undo: its first show's commit failed before the swap, so nothing was shown whatever the
 * plane state says. Every modeset lock held. */
static int psb_owner_finish(struct poulsback_display_owner *o, bool undo)
{
	struct drm_device *dev = o->window.dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	bool idle;
	if (o->held)
		return POULSBACK_ERRSITE(-EIO);
	if (psb_flip_pending(o->crtc, o->pipe)) {
		drm_dbg_kms(dev, "pipe %u finish: a flip pending\n", o->pipe);
		return -EBUSY;
	}
	/* A late pipe's last image retires as its framebuffer goes, so the queue may still hold
	 * it. */
	if (!o->legacy)
		flush_workqueue(p->poulsback_display_wq);
	mutex_lock(&o->window.lock);
	idle = !o->shown && (undo || psb_owner_untyped(o)) &&
	       !memchr_inv(o->window.images, 0, sizeof(o->window.images));
	if (!idle)
		drm_dbg_kms(dev, "pipe %u finish: busy (shown %d untyped %d images %d)\n", o->pipe,
			    !!o->shown, psb_owner_untyped(o),
			    !!memchr_inv(o->window.images, 0, sizeof(o->window.images)));
	mutex_unlock(&o->window.lock);
	if (!idle)
		return -EBUSY; /* a routine wait: no errsite */
	/* The last retirement may still be returning from the owner's lock. */
	flush_workqueue(p->poulsback_display_wq);
	WRITE_ONCE(p->poulsback_display_owners[o->pipe], NULL);
	poulsback_display_window_fini(&o->window);
	if (o->legacy) {
		psb_gem_display_unpin(to_psb_gem_object(o->legacy->obj[0]));
		drm_framebuffer_put(o->legacy);
	}
	gma_power_end(dev);
	kfree(o);
	gma_display_put(dev);
	module_put(THIS_MODULE);
	return 0;
}

/* Its first show's commit failed before the swap: every image in the window was mapped by that
 * commit's prepare_fb and none was fetched. */
static void psb_owner_undo(struct poulsback_display_owner *o)
{
	unsigned int i;
	mutex_lock(&o->window.lock);
	for (i = 0; i < POULSBACK_DISPLAY_IMAGES; i++)
		if (o->window.images[i] && poulsback_display_unmap(o->window.images[i]))
			o->held = true;
	mutex_unlock(&o->window.lock);
	if (psb_owner_finish(o, true))
		drm_err(o->window.dev, "pipe %u owner kept after a failed commit\n", o->pipe);
}

void poulsback_display_psb_drain(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct poulsback_display_flips *flips = &p->poulsback_display_flips;
	u32 pipe, waits;
	for (pipe = 0; pipe < 2; pipe++) {
		struct drm_crtc *crtc = p->pipe_to_crtc_mapping[pipe];
		struct work_struct *release;
		bool on;
		if (!crtc)
			continue;
		drm_modeset_lock(&crtc->mutex, NULL);
		on = crtc->state && crtc->state->active;
		drm_modeset_unlock(&crtc->mutex);
		/* A pipe a refused shutdown left on settles at its next vblanks. */
		for (waits = 0; on && waits < 3 && psb_flip_pending(crtc, pipe); waits++)
			drm_crtc_wait_one_vblank(crtc);
		/* An off pipe scans out nothing: its release runs now. */
		spin_lock_irq(&dev->event_lock);
		release = flips->pending[pipe].release;
		flips->pending[pipe].release = NULL;
		spin_unlock_irq(&dev->event_lock);
		if (release) {
			queue_work(p->poulsback_display_wq, release);
			drm_crtc_vblank_put(crtc);
		}
	}
	flush_workqueue(p->poulsback_display_wq);
}

/* A nonstolen legacy object is fetched through its GTT binding, except a cursor image that was
 * copied into stolen cursor memory. Every modeset lock held. */
static bool psb_plane_scans_binding(const struct drm_plane *plane, bool copied)
{
	struct drm_framebuffer *fb = plane ? psb_plane_fb(plane) : NULL;
	return fb && !copied && !poulsback_framebuffer_is_object(fb) && fb->obj[0] &&
	       !to_psb_gem_object(fb->obj[0])->stolen;
}

int poulsback_display_psb_sleep_park(struct drm_device *dev, struct poulsback_display_park *counts)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	bool copied = p->ops->cursor_needs_phys;
	struct drm_modeset_acquire_ctx ctx;
	struct poulsback_display_owner *o;
	int ret = 0, locked;
	u32 pipe;
	*counts = (struct poulsback_display_park){0};
	/* The closed gate stops the vblank interrupt from settling flips. */
	for (pipe = 0; pipe < 2; pipe++)
		if (p->pipe_to_crtc_mapping[pipe])
			psb_flip_pending(p->pipe_to_crtc_mapping[pipe], pipe);
	flush_workqueue(p->poulsback_display_wq);
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, locked);
	for (pipe = 0; pipe < 2 && !ret; pipe++) {
		struct drm_crtc *crtc = p->pipe_to_crtc_mapping[pipe];
		if (crtc && (psb_plane_scans_binding(crtc->primary, false) ||
			     psb_plane_scans_binding(crtc->cursor, copied)))
			ret = POULSBACK_ERRSITE(-EBUSY);
		o = READ_ONCE(p->poulsback_display_owners[pipe]);
		if (ret || !o)
			continue;
		mutex_lock(&o->window.lock);
		if (o->held)
			ret = POULSBACK_ERRSITE(-EIO);
		else if (o->shown || !psb_owner_untyped(o))
			ret = POULSBACK_ERRSITE(-EBUSY);
		mutex_unlock(&o->window.lock);
		counts->owners++;
	}
	spin_lock_irq(&dev->event_lock);
	counts->users = p->poulsback_display_users;
	counts->bindings = p->poulsback_display_bindings;
	spin_unlock_irq(&dev->event_lock);
	if (!ret && counts->users != counts->owners + counts->bindings)
		ret = -EAGAIN;
	DRM_MODESET_LOCK_ALL_END(dev, ctx, locked);
	return locked ?: ret;
}

/* RMFB comes just before X's close, so a framebuffer may still be retiring: the finish waits up to
 * 250 ms per pipe. */
#define PSB_FINISH_POLL_MS 5
#define PSB_FINISH_POLLS 50
void poulsback_display_psb_finish(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_modeset_acquire_ctx ctx;
	struct poulsback_display_owner *o;
	u32 pipe, polls;
	int ret, locked;
	for (pipe = 0; pipe < 2; pipe++) {
		polls = 0;
		for (;;) {
			ret = 0;
			DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, locked);
			o = READ_ONCE(p->poulsback_display_owners[pipe]);
			if (o)
				ret = psb_owner_finish(o, false);
			DRM_MODESET_LOCK_ALL_END(dev, ctx, locked);
			ret = locked ?: ret;
			if (ret != -EBUSY || ++polls == PSB_FINISH_POLLS)
				break;
			msleep(PSB_FINISH_POLL_MS);
		}
		if (o)
			drm_info(dev, "pipe %u display %s (%d)\n", pipe, ret ? "kept" : "finished",
				 ret);
	}
}

/* Only Oak Trail's pipe A turns 180 degrees (HW-GMA600-009): the vendor's Poulsbo and Tunnel Creek
 * code (HW-TNC-004) never sets the bit, so its meaning there is not known. */
int poulsback_display_psb_plane_init(struct drm_plane *primary, int pipe)
{
	/* The overlay is 1 and the cursor 2: the core wants a zpos on every plane or on none. */
	int ret = drm_plane_create_zpos_immutable_property(primary, 0);
	if (ret || IS_PSB(primary->dev) || IS_TNC(primary->dev) || pipe)
		return ret;
	return drm_plane_create_rotation_property(primary, DRM_MODE_ROTATE_0,
						  DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_180);
}

bool poulsback_display_psb_borrowed(const struct drm_plane_state *ps)
{
	const struct drm_framebuffer *fb = ps ? ps->fb : NULL;
	return poulsback_framebuffer_is_object(fb) && IS_PSB(fb->dev) &&
	       fb->format->format == DRM_FORMAT_XRGB8888 &&
	       (ps->src_w != ps->crtc_w << 16 || ps->src_h != ps->crtc_h << 16);
}

/* None while the overlay shows it. */
static struct drm_framebuffer *psb_plane_shows(const struct drm_plane_state *ps)
{
	return poulsback_display_psb_borrowed(ps) ? NULL : ps->fb;
}

int poulsback_display_psb_plane_check(const struct drm_plane_state *ps)
{
	if (poulsback_display_psb_borrowed(ps))
		return 0;
	/* A typed framebuffer over a BO that is not SCANOUT is the overlay's. */
	if (poulsback_framebuffer_is_object(ps->fb) && !poulsback_framebuffer_scanout(ps->fb))
		return POULSBACK_REFUSE(-EINVAL);
	/* Only the typed store programs the turn; gma500's legacy base change does not. */
	if (!(ps->rotation & DRM_MODE_ROTATE_180))
		return 0;
	return poulsback_framebuffer_is_object(ps->fb) ? 0 : POULSBACK_REFUSE(-EINVAL);
}

/* --- Atomic commits ------------------------------------------------------- */

/* OVERLAY: a flip between two images the overlay shows; nothing is stored here. */
enum psb_commit_kind { PSB_COMMIT_NONE, PSB_COMMIT_FLIP, PSB_COMMIT_SWITCH, PSB_COMMIT_OVERLAY };
/* One pipe's share of a commit, prepared before the state swap and run by the tail. */
struct psb_commit_pipe {
	enum psb_commit_kind kind;
	struct drm_crtc *crtc;
	struct poulsback_display_owner *owner;
	struct drm_framebuffer *next, *pinned;
	struct psb_flip_release *release;
	struct drm_pending_vblank_event *event;
	/* The vblank count that proves the store latched. */
	u64 target;
	/* Set until the swap: a refusal before it undoes this new owner. */
	struct poulsback_display_owner *created;
	u32 refs;
	/* same: a page flip to the framebuffer already shown, no store. remode: the commit sets a
	 * mode on this running pipe. light, dark: the store turns the primary plane on, or off for
	 * the overlay's image. */
	bool armed, rotate, powered, stopped, same, remode, light, dark;
};
struct poulsback_display_psb_commit {
	struct psb_commit_pipe pipe[2];
	/* The overlay shows its image, so the dark stores may go. */
	bool overlay_done;
};

int poulsback_display_psb_atomic_lock(struct drm_atomic_state *state)
{
	struct drm_plane_state *new_ps;
	struct drm_plane *plane;
	bool typed = poulsback_display_psb_source_retained(state->dev);
	int i;
	/* Such a state holds the cursor plane and its CRTC only. */
	if (state->legacy_cursor_update)
		return 0;
	for_each_new_plane_in_state(state, plane, new_ps, i) typed |=
		poulsback_framebuffer_is_object(new_ps->fb) ||
		poulsback_framebuffer_is_object(psb_plane_fb(plane));
	return typed ? drm_modeset_lock_all_ctx(state->dev, state->acquire_ctx) : 0;
}

/* DRM's atomic_remove_fb (X's death, RMFB) takes the plane off first and turns the CRTC off when
 * that fails with -EINVAL, which is why a late owner returns it without an errsite. */
int poulsback_display_psb_legacy_back(struct drm_crtc *crtc, const struct drm_crtc_state *cs,
				      struct drm_plane_state *ps, struct drm_framebuffer *old)
{
	struct poulsback_display_owner *o = psb_owner(crtc);
	const struct drm_display_mode *mode;
	int ret;
	if (!o || ps->fb || !poulsback_framebuffer_is_object(old))
		return 0;
	if (!o->legacy)
		return -EINVAL;
	/* The pipe's mode, a typed one's too: the console's own mode comes back with fbdev's
	 * restore. */
	mode = cs && cs->enable ? &cs->mode : &o->mode;
	ret = drm_atomic_set_crtc_for_plane(ps, crtc);
	if (ret)
		return ret;
	drm_atomic_set_fb_for_plane(ps, o->legacy);
	ps->rotation = DRM_MODE_ROTATE_0;
	ps->crtc_x = ps->crtc_y = 0;
	ps->crtc_w = mode->hdisplay;
	ps->crtc_h = mode->vdisplay;
	ps->src_x = ps->src_y = 0;
	ps->src_w = (u32)mode->hdisplay << 16;
	ps->src_h = (u32)mode->vdisplay << 16;
	return 0;
}

/* A 16 bpp console's pitch narrower than the 32-bit row is no typed pitch: there, and on a late
 * pipe, only the aligned row is. */
static int psb_check_typed(const struct drm_display_mode *mode,
			   const struct drm_framebuffer *legacy, const struct drm_plane_state *ps)
{
	const struct drm_framebuffer *fb = ps->fb;
	u64 row = (u64)mode->hdisplay * 4;
	u32 source = legacy ? legacy->pitches[0] : 0;
	if (source < row)
		source = (u32)((row + POULSBACK_2D_STRIDE_ALIGN - 1) &
			       ~(u64)(POULSBACK_2D_STRIDE_ALIGN - 1));
	if (ps->src_x || ps->src_y || ps->crtc_x || ps->crtc_y)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	if (!psb_base_geometry(mode, source, fb->width, fb->height, fb->pitches[0]) ||
	    !psb_fb_layout(fb, true))
		return POULSBACK_REFUSE(-EINVAL);
	return 0;
}

/* A first typed show with no console on the plane: a disabled CRTC that the commit starts, or,
 * without a mode set, a running pipe whose primary plane is off. */
static int psb_check_late(struct drm_atomic_state *state, struct drm_crtc *crtc,
			  const struct drm_plane_state *old_ps, const struct drm_plane_state *ps)
{
	const struct drm_crtc_state *old_cs = drm_atomic_get_old_crtc_state(state, crtc);
	const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct gma_crtc *gma = to_gma_crtc(crtc);
	if (!cs->active)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	if ((old_cs->enable && (!old_cs->active || drm_atomic_crtc_needs_modeset(cs))) ||
	    old_ps->fb || gma->plane != gma->pipe ||
	    to_drm_psb_private(crtc->dev)->plane_to_crtc_mapping[gma->pipe] != crtc)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	return psb_check_typed(&cs->mode, NULL, ps);
}

/* A change of the primary plane with a typed framebuffer on either side; the admitted transitions
 * are in docs/internals/kernel/display.md "Atomic uAPI". remode leaves out a stop or start of the
 * pipe alone. */
static int psb_check_switch(struct drm_atomic_state *state, struct drm_crtc *crtc,
			    const struct drm_plane_state *old_ps, const struct drm_plane_state *ps)
{
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct poulsback_display_owner *o = psb_owner(crtc);
	bool remode;
	int ret;
	/* The core gives every plane with a CRTC that CRTC's state. */
	if (!cs)
		return POULSBACK_ERRSITE(-EOPNOTSUPP);
	if (!cs->enable && !ps->crtc && !ps->fb)
		return o ? 0 : POULSBACK_ERRSITE(-EOPNOTSUPP);
	if (ps->crtc != crtc || !cs->enable)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	remode = cs->mode_changed || cs->connectors_changed;
	/* A scaled primary replaces a typed image on a pipe that keeps running in its mode. Not on
	 * a panel-fitted mode: the overlay's window does not follow the fitter. */
	if (poulsback_display_psb_borrowed(ps))
		return o && cs->active && !drm_atomic_crtc_needs_modeset(cs) &&
				       poulsback_framebuffer_is_object(old_ps->fb) &&
				       cs->adjusted_mode.hdisplay == cs->mode.hdisplay &&
				       cs->adjusted_mode.vdisplay == cs->mode.vdisplay
			       ? 0
			       : POULSBACK_REFUSE(-EOPNOTSUPP);
	if (poulsback_framebuffer_is_object(ps->fb)) {
		/* The store would come before the stop, in the old mode, with the new image's size
		 * and stride. */
		if (remode && !cs->active && ps->fb != old_ps->fb)
			return POULSBACK_REFUSE(-EINVAL);
		/* A running pipe with its primary plane off has no console under it to replace. */
		if (!old_ps->fb && drm_atomic_get_old_crtc_state(state, crtc)->enable)
			return o ? POULSBACK_REFUSE(-EOPNOTSUPP)
				 : psb_check_late(state, crtc, old_ps, ps);
		if (o) {
			/* An owner replaces its console only, the framebuffer its return brings
			 * back. Over a legacy framebuffer a late owner's show is a mode set
			 * (psb_intel_atomic_check). */
			if (old_ps->fb && !poulsback_framebuffer_is_object(old_ps->fb) &&
			    old_ps->fb != o->legacy && o->legacy)
				return POULSBACK_REFUSE(-EOPNOTSUPP);
			if (remode && o->legacy && !psb_fb_covers(o->legacy, &cs->mode))
				return POULSBACK_REFUSE(-EINVAL);
			return psb_check_typed(&cs->mode, o->legacy, ps);
		}
		/* On a running pipe a first show in a mode set takes the console as its owner's, so
		 * the console must cover the new mode. */
		if (drm_atomic_crtc_needs_modeset(cs) &&
		    (!cs->active || !drm_atomic_get_old_crtc_state(state, crtc)->active))
			return psb_check_late(state, crtc, old_ps, ps);
		ret = psb_owner_legacy(crtc, old_ps->fb);
		if (!ret && remode && !psb_fb_covers(old_ps->fb, &cs->mode))
			ret = POULSBACK_REFUSE(-EINVAL);
		return ret ?: psb_check_typed(remode ? &cs->mode : &crtc->mode, old_ps->fb, ps);
	}
	/* A driver fault, not the client's input: a typed framebuffer on the plane has an owner. */
	if (!o)
		return POULSBACK_ERRSITE(-EOPNOTSUPP);
	/* psb_intel_atomic_check makes a legacy framebuffer over a late owner's typed one a mode
	 * set: the image retires at its stop, before gma500's legacy base. */
	if (!o->legacy)
		return drm_atomic_crtc_needs_modeset(cs)
			       ? poulsback_framebuffer_legacy_check(ps->fb, NULL)
			       : POULSBACK_REFUSE(-EOPNOTSUPP);
	/* From the states alone: o->shown changes only in the tail, so checking it here would
	 * refuse the legacy back while a nonblocking flip is not yet stored. The commit checks it
	 * after the dependency wait. */
	if (!poulsback_framebuffer_is_object(old_ps->fb) || ps->fb != o->legacy || ps->src_x ||
	    ps->src_y)
		return POULSBACK_REFUSE(-EOPNOTSUPP);
	/* The typed image leaves before this mode set's stop, and gma500's legacy base then shows
	 * the console. */
	if (remode && (!cs->active || !psb_fb_covers(o->legacy, &cs->mode)))
		return POULSBACK_REFUSE(cs->active ? -EINVAL : -EOPNOTSUPP);
	return 0;
}

int poulsback_display_psb_atomic_check(struct drm_atomic_state *state)
{
	struct drm_plane_state *old_ps, *new_ps;
	struct drm_plane *plane;
	int i, ret = 0;
	for_each_oldnew_plane_in_state(state, plane, old_ps, new_ps, i)
	{
		struct drm_crtc *crtc = new_ps->crtc ?: old_ps->crtc;
		if (ret)
			break;
		if (!crtc || plane != crtc->primary || to_gma_crtc(crtc)->pipe > 1)
			continue;
		if (poulsback_framebuffer_is_object(old_ps->fb) ||
		    poulsback_framebuffer_is_object(new_ps->fb))
			ret = psb_check_switch(state, crtc, old_ps, new_ps);
	}
	return ret;
}

bool poulsback_display_psb_commit_async(struct drm_atomic_state *state)
{
	struct drm_plane_state *old_ps, *new_ps;
	struct drm_crtc_state *cs;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	bool async = true;
	int i;
	for_each_new_crtc_in_state(state, crtc, cs, i) async &= !drm_atomic_crtc_needs_modeset(cs);
	for_each_oldnew_plane_in_state(state, plane, old_ps, new_ps, i)
	{
		struct drm_crtc *c = new_ps->crtc ?: old_ps->crtc;
		bool typed = poulsback_framebuffer_is_object(new_ps->fb);
		const struct poulsback_display_owner *o;
		if (!c || plane != c->primary || new_ps->fb == old_ps->fb)
			continue;
		o = psb_owner(c);
		/* A flip between two images the overlay shows is the overlay's. */
		if (poulsback_display_psb_borrowed(new_ps) ||
		    poulsback_display_psb_borrowed(old_ps)) {
			async &= poulsback_display_psb_borrowed(new_ps) &&
				 poulsback_display_psb_borrowed(old_ps);
			continue;
		}
		if (!new_ps->fb || !old_ps->fb ||
		    typed != poulsback_framebuffer_is_object(old_ps->fb) ||
		    (typed && (!o || !o->shown)))
			async = false;
	}
	return async;
}

/* setup_commit's own event has neither a file nor a fence. */
bool poulsback_display_psb_event_real(const struct drm_crtc_state *cs)
{
	return cs->event && (cs->event->base.file_priv || cs->event->base.fence);
}

/* psb_commit_pipe_release returns the pin and the power reference. */
static int psb_commit_pin(struct psb_commit_pipe *e, struct drm_framebuffer *fb)
{
	int ret;
	if (!gma_power_begin(e->crtc->dev, true))
		return -EIO;
	e->powered = true;
	ret = psb_gem_pin(to_psb_gem_object(fb->obj[0]));
	if (ret)
		return ret;
	e->pinned = fb;
	return 0;
}

/* A page flip, and a blocking commit with a client's event, take a release and the vblank
 * references that complete them at the latching vblank. */
static int psb_commit_switch(struct drm_atomic_state *state, struct drm_crtc *crtc,
			     struct psb_commit_pipe *e, bool nonblock)
{
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane_state *old_ps = drm_atomic_get_old_plane_state(state, crtc->primary);
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
	struct poulsback_display_owner *o = psb_owner(crtc);
	u32 pipe = to_gma_crtc(crtc)->pipe;
	int ret;
	e->crtc = crtc;
	e->rotate = !!(ps->rotation & DRM_MODE_ROTATE_180);
	/* Before an owner is created: a refusal here leaves nothing to undo. */
	if (psb_flip_pending(crtc, pipe))
		return -EBUSY;
	if (!o) {
		ret = psb_owner_create(crtc, old_ps->fb, drm_atomic_crtc_needs_modeset(cs), &o);
		if (ret)
			return ret;
		e->created = o;
	}
	if (o->held)
		return -EBUSY;
	if (poulsback_display_psb_borrowed(ps) && poulsback_display_psb_borrowed(old_ps)) {
		e->kind = PSB_COMMIT_OVERLAY;
		return 0;
	}
	/* After the dependency wait the old state's store is done, so a legacy back must come from
	 * the framebuffer shown. */
	if (!poulsback_framebuffer_is_object(ps->fb) && psb_plane_shows(old_ps) != o->shown &&
	    !(o->lit_borrowed && poulsback_display_psb_borrowed(old_ps)))
		return POULSBACK_ERRSITE(-EBUSY);
	if (nonblock && ps->fb == o->shown && e->rotate != o->rotated)
		return POULSBACK_REFUSE(-EINVAL);
	e->stopped = !drm_atomic_get_old_crtc_state(state, crtc)->active && !cs->active;
	/* Nothing to do. A pipe that stays off has no vblank to complete a page flip at (DRM
	 * refuses an event on an inactive CRTC). */
	if (ps->fb == o->shown && e->rotate == o->rotated && (!nonblock || e->stopped) &&
	    !poulsback_display_psb_borrowed(old_ps))
		return 0;
	e->same = nonblock && ps->fb == o->shown;
	/* A store needs a running pipe. */
	if (e->stopped && poulsback_framebuffer_is_object(ps->fb))
		return POULSBACK_REFUSE(-EINVAL);
	/* Any other change completes at the tail's end, as with the legacy helpers: the pipe's
	 * vblanks stop and restart in it. */
	if (!drm_atomic_crtc_needs_modeset(cs) && !e->stopped &&
	    (nonblock || poulsback_display_psb_event_real(cs))) {
		e->release = kzalloc(sizeof(*e->release), GFP_KERNEL);
		if (!e->release)
			return -ENOMEM;
		ret = psb_flip_refs(crtc, &e->refs);
		if (ret)
			return ret;
	}
	/* A typed front enables a CRTC that a disable left off. gma500's typed base takes no pin,
	 * so the console's scanout pin, which the next disable returns, is taken here. */
	if (cs->enable && !drm_atomic_get_old_crtc_state(state, crtc)->enable && o->legacy) {
		ret = psb_commit_pin(e, o->legacy);
		if (ret)
			return ret;
	}
	e->owner = o;
	e->dark = poulsback_display_psb_borrowed(ps);
	e->next = poulsback_framebuffer_is_object(ps->fb) && !e->dark ? ps->fb : NULL;
	e->light = !psb_plane_shows(old_ps) && drm_atomic_get_old_crtc_state(state, crtc)->active;
	e->remode = cs->active && (cs->mode_changed || cs->connectors_changed);
	e->kind = PSB_COMMIT_SWITCH;
	return 0;
}

/* gma500's own flip of its legacy framebuffers. The pin is taken before the swap, so the tail's
 * store cannot fail on it, and the replaced buffer stays pinned until the vblank that proves the
 * store latched. */
static int psb_commit_flip(struct drm_crtc *crtc, struct drm_framebuffer *old,
			   struct drm_framebuffer *fb, struct psb_commit_pipe *e)
{
	const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
	const struct poulsback_display_owner *o = psb_owner(crtc);
	int ret;
	if (!funcs->mode_set_base || !old || !fb)
		return -EINVAL;
	/* A held owner's pipe is in an unknown state. */
	if (o && o->held)
		return POULSBACK_ERRSITE(-EBUSY);
	/* Unreachable while fb_create makes every poulsback BO's framebuffer a typed one, so
	 * atomic_check does not test it. */
	ret = poulsback_framebuffer_legacy_check(fb, old);
	if (ret)
		return ret;
	/* The last flip's event may be sent with its release not queued yet. */
	if (psb_flip_pending(crtc, to_gma_crtc(crtc)->pipe))
		return -EBUSY;
	e->crtc = crtc;
	e->release = kzalloc(sizeof(*e->release), GFP_KERNEL);
	if (!e->release)
		return -ENOMEM;
	if (!gma_power_begin(crtc->dev, true))
		return -EIO;
	e->powered = true;
	ret = psb_gem_pin(to_psb_gem_object(fb->obj[0]));
	if (ret)
		return ret;
	e->pinned = fb;
	ret = psb_flip_refs(crtc, &e->refs);
	if (ret)
		return ret;
	e->kind = PSB_COMMIT_FLIP;
	return 0;
}

/* The change fbdev's and lastclose's own restore makes, which keeps the owner. */
static bool psb_legacy_request_unchanged(const struct poulsback_display_owner *o,
					 const struct drm_crtc_state *cs,
					 const struct drm_plane_state *ps)
{
	return cs->enable && ps->fb == o->legacy && drm_mode_equal(&cs->mode, &o->mode) &&
	       !ps->src_x && !ps->src_y;
}
/* A blocking legacy commit on a pipe with an owner: a change of what the owner recorded finishes it
 * first, or is refused with nothing changed. */
static int psb_commit_legacy(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	struct poulsback_display_owner *o = psb_owner(crtc);
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
	int ret;
	if (!o || !cs || !ps)
		return 0;
	/* A held owner's pipe is in an unknown state: not even fbdev's restore reaches it. */
	if (o->held)
		return POULSBACK_ERRSITE(-EBUSY);
	if (psb_legacy_request_unchanged(o, cs, ps))
		return 0;
	WARN_ON(!drm_modeset_is_locked(&crtc->mutex) ||
		!drm_modeset_is_locked(&crtc->primary->mutex));
	/* A late owner's images were replaced at a witnessed stop and are not fetched, so the
	 * change passes even when the owner cannot finish yet. */
	if (!o->legacy) {
		if (!psb_owner_finish(o, false))
			drm_info(crtc->dev,
				 "pipe %d late display finished before a legacy change\n",
				 to_gma_crtc(crtc)->pipe);
		return 0;
	}
	ret = psb_owner_finish(o, false);
	if (!ret)
		drm_info(crtc->dev, "pipe %d display finished before a legacy change\n",
			 to_gma_crtc(crtc)->pipe);
	return ret;
}

/* gma500's base write after the swap pins the framebuffer again, which cannot fail on a bound
 * object, so a pin that fails refuses the commit here. This pin is returned after the tail. */
static int psb_commit_legacy_pin(struct drm_atomic_state *state, struct drm_crtc *crtc,
				 struct psb_commit_pipe *e)
{
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane_state *old_ps = drm_atomic_get_old_plane_state(state, crtc->primary);
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
	int ret;
	if (!cs || !old_ps || !ps || !ps->fb || !cs->active)
		return 0;
	if (!drm_atomic_crtc_needs_modeset(cs) && ps->fb == old_ps->fb &&
	    ps->src_x == old_ps->src_x && ps->src_y == old_ps->src_y)
		return 0;
	ret = poulsback_framebuffer_legacy_check(ps->fb, NULL);
	if (ret)
		return ret;
	e->crtc = crtc;
	return psb_commit_pin(e, ps->fb);
}

/* Whatever never reached its store, and a legacy commit's preparation pin after its tail. */
static void psb_commit_pipe_release(struct psb_commit_pipe *e)
{
	if (e->pinned)
		psb_gem_unpin(to_psb_gem_object(e->pinned->obj[0]));
	if (e->powered)
		gma_power_end(e->crtc->dev);
	if (e->event) {
		spin_lock_irq(&e->crtc->dev->event_lock);
		drm_crtc_send_vblank_event(e->crtc, e->event);
		spin_unlock_irq(&e->crtc->dev->event_lock);
	}
	for (; e->refs; e->refs--)
		drm_crtc_vblank_put(e->crtc);
	kfree(e->release);
	if (e->created)
		psb_owner_undo(e->created);
	memset(e, 0, sizeof(*e));
}

int poulsback_display_psb_commit_prepare(struct drm_atomic_state *state, bool nonblock,
					 struct poulsback_display_psb_commit **out)
{
	struct drm_plane_state *old_ps, *new_ps;
	struct poulsback_display_psb_commit *c;
	struct drm_plane *plane;
	int i, ret = 0;
	*out = NULL;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	for_each_oldnew_plane_in_state(state, plane, old_ps, new_ps, i)
	{
		struct drm_crtc *crtc = new_ps->crtc ?: old_ps->crtc;
		u32 pipe;
		if (ret)
			break;
		if (!crtc || plane != crtc->primary)
			continue;
		pipe = to_gma_crtc(crtc)->pipe;
		if (pipe > 1)
			continue;
		if (poulsback_framebuffer_is_object(old_ps->fb) ||
		    poulsback_framebuffer_is_object(new_ps->fb))
			ret = psb_commit_switch(state, crtc, &c->pipe[pipe], nonblock);
		else if (nonblock)
			ret = psb_commit_flip(crtc, old_ps->fb, new_ps->fb, &c->pipe[pipe]);
		else {
			ret = psb_commit_legacy(state, crtc);
			if (!ret)
				ret = psb_commit_legacy_pin(state, crtc, &c->pipe[pipe]);
		}
	}
	if (ret) {
		poulsback_display_psb_commit_free(c);
		return ret;
	}
	*out = c;
	return 0;
}

/* drm_gem_plane_helper_prepare_fb's rule (a client's IN_FENCE_FD replaces the BO's WRITE fences;
 * KERNEL ones always join) with one fence for the framebuffer's one BO. The helper's
 * dma_fence_chain carries no link's error, and a dma_fence_array carries a child's only once its
 * signalling is enabled. An IN fence that is itself an array is nested only beside a KERNEL fence,
 * which no path adds to a poulsback BO. */
int poulsback_display_psb_prepare_writers(struct drm_plane_state *ps)
{
	struct dma_fence *fence = dma_fence_get(ps->fence), *next, **two;
	struct dma_fence_array *array;
	int ret;
	if (!ps->fb)
		goto out;
	ret = dma_resv_get_singleton(ps->fb->obj[0]->resv,
				     fence ? DMA_RESV_USAGE_KERNEL : DMA_RESV_USAGE_WRITE, &next);
	if (ret) {
		dma_fence_put(fence);
		return ret;
	}
	if (next && fence) {
		two = kmalloc_array(2, sizeof(*two), GFP_KERNEL);
		array = NULL;
		if (two) {
			two[0] = fence;
			two[1] = next;
			array = dma_fence_array_create(2, two, dma_fence_context_alloc(1), 1,
						       false);
		}
		if (!array) {
			kfree(two);
			dma_fence_put(next);
			dma_fence_put(fence);
			return -ENOMEM;
		}
		fence = &array->base;
	} else if (next) {
		fence = next;
	}
	if (fence && dma_fence_is_array(fence))
		dma_fence_enable_sw_signaling(fence);
out:
	dma_fence_put(ps->fence);
	ps->fence = fence;
	return 0;
}

int poulsback_display_psb_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	struct poulsback_display_image *m = poulsback_framebuffer_image(ps->fb);
	struct poulsback_display_owner *o;
	int ret = 0;
	if (!m)
		return 0;
	/* The image the plane shows is mapped, and the overlay maps a borrowed one in its own
	 * window; the writers are still waited for. */
	if (ps->fb == psb_plane_shows(plane->state) || poulsback_display_psb_borrowed(ps))
		return poulsback_display_psb_prepare_writers(ps);
	o = ps->crtc ? psb_owner(ps->crtc) : NULL;
	if (!o)
		return POULSBACK_ERRSITE(-EOPNOTSUPP);
	mutex_lock(&o->window.lock);
	if (o->held)
		ret = -EBUSY;
	else if (!m->window) {
		ret = poulsback_display_map(&o->window, ps->fb->obj[0], m);
		while (ret == -ENOSPC) {
			ret = psb_owner_reclaim(o, plane->state);
			if (!ret)
				ret = poulsback_display_map(&o->window, ps->fb->obj[0], m);
		}
	} else if (m->window != &o->window)
		ret = POULSBACK_ERRSITE(-EXDEV);
	mutex_unlock(&o->window.lock);
	return ret ?: poulsback_display_psb_prepare_writers(ps);
}

/* A nonblocking commit only looks at the writers already done; its commit work waits for the others
 * and shows the buffer whatever their outcome. A writer lost with the GPU (-EIO) leaves the pages
 * pinned and readable, so the display shows what is there; a refused cursor would fail every commit
 * that carries it. */
int poulsback_display_psb_commit_writers(struct drm_atomic_state *state, bool wait)
{
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	int i, ret, status;
	for_each_new_plane_in_state(state, plane, ps, i)
	{
		if (!ps->fence || !poulsback_framebuffer_is_object(ps->fb))
			continue;
		if (wait) {
			ret = dma_fence_wait(ps->fence, true);
			if (ret)
				return ret;
		}
		status = dma_fence_get_status(ps->fence);
		if (status < 0 && status != -EIO && plane->type != DRM_PLANE_TYPE_CURSOR)
			return POULSBACK_ERRSITE(status);
	}
	return 0;
}

/* A store on a pipe that is off, with no plane register written. Without witness the image waits
 * for the stop that follows. The owner takes back its console's stride and format, which the next
 * pipe-on, a full mode set, writes. Under the window lock. */
static int psb_commit_store_off(struct poulsback_display_owner *o, bool witness,
				struct drm_framebuffer **old)
{
	struct poulsback_display_image *m = poulsback_framebuffer_image(o->shown);
	int ret;
	if (m) {
		m->replaced = true;
		m->stops = o->stops;
	}
	ret = witness ? psb_owner_witness(o, &o->crtc->hwmode) : 0;
	if (!ret) {
		o->stride = o->words[3];
		o->format = o->words[1] & DISPPLANE_PIXFORMAT_MASK;
		to_gma_crtc(o->crtc)->programmed = false;
		if (o->rotated)
			to_drm_psb_private(o->window.dev)->poulsback_display_unturn[o->pipe] = true;
		*old = o->shown;
		o->shown = NULL;
	}
	return ret;
}

/* Run by the tail. *old gets the replaced framebuffer's reference; its image stays mapped and
 * retires after that reference goes. A failed store holds the owner. */
static int psb_commit_store(struct psb_commit_pipe *e, struct drm_framebuffer **old)
{
	struct poulsback_display_owner *o = e->owner;
	struct poulsback_display_image *m;
	u32 frame = 0;
	int ret;
	mutex_lock(&o->window.lock);
	if (o->held) {
		mutex_unlock(&o->window.lock);
		return POULSBACK_ERRSITE(-EIO);
	}
	o->lit_borrowed = false;
	if (e->stopped || (!e->next && !e->dark && (!o->legacy || e->remode))) {
		/* The legacy base comes with a mode set: this one's, or the next pipe-on's when the
		 * pipe is off. A late owner's return is its stop alone. On a pipe still running the
		 * witness of the stop that follows retires the image. */
		ret = psb_commit_store_off(o, e->stopped, old);
		mutex_unlock(&o->window.lock);
		if (ret)
			drm_err(o->window.dev, "pipe %u display store failed (%d)\n", o->pipe, ret);
		return ret;
	}
	ret = e->dark ? psb_owner_store_dark(o, &frame)
		      : psb_owner_store(o, e->next, e->rotate, e->light, &frame);
	/* The pipe stayed off in this commit's mode set (an HDMI unit held in its reset). The new
	 * image is the front at the next pipe-on, a full mode set, and the owner is not held. */
	if (ret == PSB_STORE_PIPE_OFF) {
		m = poulsback_framebuffer_image(o->shown);
		if (m) {
			m->replaced = true;
			m->stops = o->stops;
		}
		ret = psb_owner_witness(o, &o->crtc->hwmode);
		if (!ret) {
			to_gma_crtc(o->crtc)->programmed = false;
			m = poulsback_framebuffer_image(e->next);
			if (m)
				m->replaced = false;
			*old = o->shown;
			o->shown = e->next;
			if (o->shown)
				drm_framebuffer_get(o->shown);
		}
		mutex_unlock(&o->window.lock);
		drm_dbg_kms(o->window.dev, "pipe %u off: typed store skipped (%d)\n", o->pipe, ret);
		return ret ?: -ENOLINK;
	}
	if (ret) {
		o->held = true;
		mutex_unlock(&o->window.lock);
		drm_err(o->window.dev, "pipe %u display store failed (%d)\n", o->pipe, ret);
		return ret;
	}
	m = poulsback_framebuffer_image(o->shown);
	if (m) {
		m->replaced = true;
		m->frame = frame;
		m->stops = o->stops;
	}
	m = poulsback_framebuffer_image(e->next);
	if (m)
		m->replaced = false;
	*old = o->shown;
	o->shown = e->next;
	if (o->shown)
		drm_framebuffer_get(o->shown);
	mutex_unlock(&o->window.lock);
	return 0;
}

/* The client's out-fence. -ENOLINK: the pipe was off, and the new framebuffer is the front at the
 * next pipe-on. -EIO: it is not, or the plane's state is unknown; stop flipping the CRTC. DRM
 * requires the event either way. */
static void psb_event_unknown(struct drm_crtc_state *cs, int err)
{
	if (cs->event && cs->event->base.fence)
		dma_fence_set_error(cs->event->base.fence, err == -ENOLINK ? -ENOLINK : -EIO);
}

bool poulsback_display_psb_commit_plane(struct poulsback_display_psb_commit *c,
					struct drm_crtc *crtc, struct drm_crtc_state *crtc_state)
{
	u32 pipe = to_gma_crtc(crtc)->pipe;
	struct psb_commit_pipe *e = c && pipe < 2 ? &c->pipe[pipe] : NULL;
	struct drm_framebuffer *old = NULL;
	enum psb_commit_kind kind;
	int store;
	if (!e || e->kind == PSB_COMMIT_NONE)
		return false;
	/* The plane goes off once the overlay shows the image above it. */
	if (e->dark && !c->overlay_done)
		return true;
	kind = e->kind;
	e->kind = PSB_COMMIT_NONE;
	if (kind == PSB_COMMIT_OVERLAY)
		return true;
	/* gma500's mode set enabled the pipe, whatever the store does, so the prepared pin is now
	 * the scanout pin; the CRTC was off, so the record was empty. */
	if (kind == PSB_COMMIT_SWITCH && e->pinned) {
		gma_crtc_scanout_release(gma_crtc_scanout_swap(crtc, e->pinned));
		e->pinned = NULL;
	}
	if (kind == PSB_COMMIT_FLIP) {
		/* The recorded pin retires, not old_fb's: a CRTC-only commit can leave old_fb
		 * unpinned on the plane. */
		int ret = gma_pipe_set_base_prepared(crtc, crtc->x, crtc->y);
		if (ret) {
			drm_err(crtc->dev, "pipe %u flip store failed (%d)\n", pipe, ret);
			psb_event_unknown(crtc_state, -EIO);
			return true;
		}
		e->release->unpin = gma_crtc_scanout_swap(crtc, e->pinned);
		e->pinned = NULL;
		if (sgx535_debug_on(SGX535_DEBUG_DISPLAY) && gma_power_begin(crtc->dev, false)) {
			struct psb_pipe_position at;
			if (!psb_pipe_position(crtc->dev, pipe, &at) && at.enabled)
				psb_flips_record(crtc->dev, POULSBACK_DISPLAY_FLIP_STORE, pipe,
						 &at);
			gma_power_end(crtc->dev);
		}
	} else if (!e->same && (store = psb_commit_store(e, &old))) {
		/* Held, or the pipe found off: nothing is armed and the tail sends the event
		 * now. */
		if (old)
			drm_framebuffer_put(old);
		psb_event_unknown(crtc_state, store);
		return true;
	} else if (!e->release) {
		/* The tail sends setup_commit's own event. */
		if (old)
			drm_framebuffer_put(old);
		return true;
	} else {
		e->release->old = old;
	}
	/* Armed after hw_done (poulsback_display_psb_commit_arm). */
	e->target = drm_crtc_accurate_vblank_count(crtc) + 1;
	e->event = crtc_state->event;
	crtc_state->event = NULL;
	e->armed = true;
	return true;
}

void poulsback_display_psb_commit_dark(struct poulsback_display_psb_commit *c,
				       struct drm_atomic_state *state, struct drm_crtc *failed)
{
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	int i;
	if (!c)
		return;
	c->overlay_done = true;
	for_each_new_crtc_in_state(state, crtc, crtc_state, i)
	{
		u32 pipe = to_gma_crtc(crtc)->pipe;
		struct psb_commit_pipe *e = pipe < 2 ? &c->pipe[pipe] : NULL;
		if (!e || !e->dark || e->kind == PSB_COMMIT_NONE)
			continue;
		if (crtc != failed) {
			poulsback_display_psb_commit_plane(c, crtc, crtc_state);
			continue;
		}
		/* Nothing stored: the tail sends the event. The console's pin is handed over as in
		 * commit_plane. */
		if (e->kind == PSB_COMMIT_SWITCH && e->pinned) {
			gma_crtc_scanout_release(gma_crtc_scanout_swap(crtc, e->pinned));
			e->pinned = NULL;
		}
		mutex_lock(&e->owner->window.lock);
		e->owner->lit_borrowed = true;
		mutex_unlock(&e->owner->window.lock);
		e->kind = PSB_COMMIT_NONE;
	}
}

void poulsback_display_psb_event_error(struct poulsback_display_psb_commit *c,
				       struct drm_crtc *crtc, struct drm_crtc_state *crtc_state,
				       int error)
{
	u32 pipe = to_gma_crtc(crtc)->pipe;
	struct drm_pending_vblank_event *event = crtc_state->event;
	if (!event && c && pipe < 2 && c->pipe[pipe].armed)
		event = c->pipe[pipe].event;
	if (event && event->base.fence)
		dma_fence_set_error(event->base.fence, error);
}

bool poulsback_display_psb_late(struct drm_crtc *crtc)
{
	const struct poulsback_display_owner *o = psb_owner(crtc);
	return o && !o->legacy;
}

bool poulsback_display_psb_mode_set_return(const struct poulsback_display_psb_commit *c,
					   const struct drm_crtc *crtc)
{
	u32 pipe = to_gma_crtc(crtc)->pipe;
	const struct psb_commit_pipe *e = c && pipe < 2 ? &c->pipe[pipe] : NULL;
	return e && e->kind == PSB_COMMIT_SWITCH && !e->next && !e->stopped && !e->dark &&
	       (!e->owner->legacy || e->remode);
}

bool poulsback_display_psb_commit_arm(struct poulsback_display_psb_commit *c,
				      struct drm_atomic_state *state)
{
	struct psb_flip_release *holder = NULL;
	unsigned int armed = 0;
	u32 pipe;
	/* Every release knows its holder before the first is armed: a vblank may run it at once.
	 * The state swapped, so a new owner stays. */
	for (pipe = 0; c && pipe < 2; pipe++) {
		struct psb_commit_pipe *e = &c->pipe[pipe];
		e->created = NULL;
		if (!e->armed)
			continue;
		armed++;
		if (!holder) {
			holder = e->release;
			holder->state = state;
		} else {
			e->release->holder = holder;
		}
	}
	if (holder)
		refcount_set(&holder->users, armed);
	for (pipe = 0; c && pipe < 2; pipe++) {
		struct psb_commit_pipe *e = &c->pipe[pipe];
		if (!e->armed)
			continue;
		psb_flip_arm(e->crtc, pipe, e->event, e->release, e->target);
		e->event = NULL;
		e->release = NULL;
		e->refs = 0;
		e->armed = false;
	}
	return holder != NULL;
}

void poulsback_display_psb_commit_free(struct poulsback_display_psb_commit *c)
{
	u32 pipe;
	if (!c)
		return;
	for (pipe = 0; pipe < 2; pipe++)
		psb_commit_pipe_release(&c->pipe[pipe]);
	kfree(c);
}

/* --- Debugfs, the vblank hook and DISPLAY_INFO --------------------------- */

/* FNV-1a over the CRTC's stolen cursor memory while CURBASE names it, else 0: an Oak Trail dumb
 * cursor is read in place. */
static u32 psb_display_cursor_hash(struct drm_device *dev, u32 pipe, const u32 cursor[3])
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_crtc *crtc;
	u32 hash = 2166136261u, i;
	drm_for_each_crtc(crtc, dev)
	{
		struct gma_crtc *g = to_gma_crtc(crtc);
		if (g->pipe != pipe)
			continue;
		if (!g->cursor_pobj || !(cursor[0] & CURSOR_MODE_64_ARGB_AX) ||
		    cursor[1] != (p->ops->cursor_needs_phys ? p->stolen_base : 0) +
					 g->cursor_pobj->offset)
			return 0;
		for (i = 0; i < 64 * 64; i++)
			hash = (hash ^ ioread32(p->vram_addr + g->cursor_pobj->offset + 4 * i)) *
			       16777619u;
		return hash;
	}
	return 0;
}

/* Every modeset lock is held: the finish frees an owner under them. */
static bool psb_display_show_pipe(struct seq_file *f, struct drm_device *dev, u32 pipe)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct poulsback_display_owner *o = READ_ONCE(p->poulsback_display_owners[pipe]);
	const struct psb_offset *map = &p->regmap[pipe];
	struct poulsback_display_image *m = NULL;
	struct psb_pipe_position at = {};
	u32 conf, cntr, stride, src, base, size = 0, linoff = 0, stat = 0, i, ok = 0, bad = U32_MAX,
					   read = 0, want = 0;
	u32 cursor[3] = {0}, panel[11] = {0}, palette_hash = 2166136261u, identity = 0;
	bool enabled = false, shown = false;
	unsigned long flags;
	u64 offset = 0;
	int ret;
	if (o)
		mutex_lock(&o->window.lock);
	if (!gma_power_begin(dev, false)) {
		seq_printf(f, "pipe%u power off\n", pipe);
		goto unlock;
	}
	ret = sgx535_epoch_external_begin(dev);
	if (ret) {
		seq_printf(f, "pipe%u error %d\n", pipe, ret);
		goto power;
	}
	mutex_lock(&p->gtt_mutex);
	/* A disabled pipe's other registers must not be read (HW-DISP-001). */
	conf = REGISTER_READ(dev, map->conf);
	enabled = conf & PIPEACONF_ENABLE;
	cntr = enabled ? REGISTER_READ(dev, map->cntr) : 0;
	stride = enabled ? REGISTER_READ(dev, map->stride) : 0;
	src = enabled ? REGISTER_READ(dev, map->src) : 0;
	base = enabled ? REGISTER_READ(dev, map->base) : 0;
	/* On Poulsbo DSPxLINOFF is DSPxBASE. */
	if (enabled && !IS_PSB(dev)) {
		size = REGISTER_READ(dev, map->size);
		linoff = REGISTER_READ(dev, map->linoff);
	}
	/* The underrun bit is sticky, write-one-to-clear and left alone by the interrupt code, so
	 * each read reports an underrun since the last one. A held owner's pipe keeps its status as
	 * the hold found it. */
	if (enabled) {
		spin_lock_irqsave(&p->irqmask_lock, flags);
		stat = REGISTER_READ(dev, map->status);
		if ((stat & PIPE_FIFO_UNDERRUN) && !(o && o->held))
			REGISTER_WRITE(dev, map->status, (stat & 0x7fff0000) | PIPE_FIFO_UNDERRUN);
		spin_unlock_irqrestore(&p->irqmask_lock, flags);
	}
	for (i = 0; enabled && i < 3; i++)
		cursor[i] = REGISTER_READ(dev, (pipe ? CURBCNTR : CURACNTR) + 4 * i);
	for (i = 0; enabled && i < 256; i++) {
		u32 word = REGISTER_READ(dev, map->palette + 4 * i);
		palette_hash = (palette_hash ^ word) * 16777619u;
		identity += word == (i << 16 | i << 8 | i);
	}
	if (enabled && (p->ops->lvds_mask & BIT(pipe))) {
		panel[0] = REGISTER_READ(dev, BLC_PWM_CTL);
		panel[1] = REGISTER_READ(dev, PFIT_CONTROL);
		panel[2] = REGISTER_READ(dev, PP_CONTROL);
		panel[3] = REGISTER_READ(dev, PP_STATUS);
		panel[4] = REGISTER_READ(dev, PFIT_PGM_RATIOS);
		panel[5] = REGISTER_READ(dev, PFIT_AUTO_RATIOS);
		panel[6] = REGISTER_READ(dev, LVDS);
		panel[7] = REGISTER_READ(dev, pipe ? BCLRPAT_B : BCLRPAT_A);
		panel[8] = REGISTER_READ(dev, map->htotal);
		panel[9] = REGISTER_READ(dev, map->hblank);
		panel[10] = REGISTER_READ(dev, map->hsync);
	}
	ret = psb_pipe_position(dev, pipe, &at);
	if (o)
		m = poulsback_framebuffer_image(o->shown);
	if (m && m->window) {
		offset = poulsback_display_offset(m);
		for (i = 0; i < m->count; i++) {
			u32 word = ioread32(p->gtt_map + (offset >> PAGE_SHIFT) + i);
			u32 expected = (u32)page_to_phys(m->pages[i]) | 9;
			if (word == expected)
				ok++;
			else if (bad == U32_MAX) {
				bad = i;
				read = word;
				want = expected;
			}
		}
	}
	mutex_unlock(&p->gtt_mutex);
	WARN_ON(sgx535_epoch_external_end(dev));
	seq_printf(f, "pipe%u PIPECONF 0x%08x\npipe%u DSPCNTR 0x%08x\npipe%u DSPSTRIDE %u\n", pipe,
		   conf, pipe, cntr, pipe, stride);
	seq_printf(f, "pipe%u PIPESRC 0x%08x\npipe%u DSPBASE 0x%08x\n", pipe, src, pipe, base);
	if (!IS_PSB(dev)) {
		seq_printf(f, "pipe%u DSPSIZE 0x%08x DSPLINOFF 0x%08x\n", pipe, size, linoff);
		seq_printf(f, "pipe%u PIPESTAT 0x%08x rotate180 %d\n", pipe, stat,
			   o ? o->rotated : 0);
	} else {
		seq_printf(f, "pipe%u PIPESTAT 0x%08x\n", pipe, stat);
	}
	seq_printf(f, "pipe%u CURCNTR 0x%08x CURBASE 0x%08x CURPOS 0x%08x\n", pipe, cursor[0],
		   cursor[1], cursor[2]);
	shown = true;
	seq_printf(f, "pipe%u palette fnv 0x%08x identity %u\n", pipe, enabled ? palette_hash : 0,
		   identity);
	if (p->ops->lvds_mask & BIT(pipe)) {
		seq_printf(f, "pipe%u BLC_PWM_CTL 0x%08x PFIT_CONTROL 0x%08x\n", pipe, panel[0],
			   panel[1]);
		seq_printf(f, "pipe%u PP_CONTROL 0x%08x PP_STATUS 0x%08x\n", pipe, panel[2],
			   panel[3]);
		seq_printf(f, "pipe%u PFIT_PGM_RATIOS 0x%08x PFIT_AUTO_RATIOS 0x%08x\n", pipe,
			   panel[4], panel[5]);
		seq_printf(f, "pipe%u LVDS 0x%08x BCLRPAT 0x%08x\n", pipe, panel[6], panel[7]);
		seq_printf(f, "pipe%u HTOTAL 0x%08x HBLANK 0x%08x HSYNC 0x%08x\n", pipe, panel[8],
			   panel[9], panel[10]);
	}
	seq_printf(f, "pipe%u frame %u enabled %d error %d\n", pipe, at.frame, at.enabled, ret);
	if (!m || !m->window)
		seq_printf(f, "pipe%u selected none owner %d\n", pipe, !!o);
	else
		seq_printf(f,
			   "pipe%u selected gtt_offset 0x%08llx size %llu pages %u words_ok %u\n",
			   pipe, offset, (u64)m->count << PAGE_SHIFT, m->count, ok);
	if (bad != U32_MAX)
		seq_printf(f, "pipe%u first_bad_word %u read 0x%08x expected 0x%08x\n", pipe, bad,
			   read, want);
power:
	gma_power_end(dev);
unlock:
	if (o)
		mutex_unlock(&o->window.lock);
	/* Its 4096 uncached reads of stolen memory hold only the modeset locks. */
	if (shown)
		seq_printf(f, "pipe%u cursor fnv 0x%08x\n", pipe,
			   enabled ? psb_display_cursor_hash(dev, pipe, cursor) : 0);
	return enabled;
}

/* Poulsbo's 945-class memory arbitration words beside FW_BLC_SELF (psb_intel_reg.h), at EMGD's
 * offsets: EMGD writes the B-Spec watermarks and sets a G_DEBUG bit at mode set and saves all
 * six. */
#define PSB_FW_BLC1 0x020d8
#define PSB_FW_BLC2 0x020dc
#define PSB_MI_ARB_STATE 0x020e4
#define PSB_FW_BLC3 0x020ec
#define PSB_G_DEBUG 0x020fc
/* EMGD's pipe mode set (EMGD 1.8): DSPARB 0x1d9c (plane A 28 cachelines, B 31, the overlay, plane
 * C, the rest: about 68) and G_DEBUG bit 11, which lowers SGX's memory priority against the
 * display's fetches. */
#define PSB_DSPARB_EMGD 0x1d9c
#define PSB_G_DEBUG_DISPLAY_FIRST BIT(11)

/* Sets the display's memory priority with the FIFO split, and again on resume, whose saved words do
 * not include G_DEBUG (HW-OVL-007). A bit found clear is cleared again at unload. */
void poulsback_display_psb_priority(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 g_debug = REG_READ(PSB_G_DEBUG);

	if (!(g_debug & PSB_G_DEBUG_DISPLAY_FIRST))
		p->poulsback_display_priority_set = true;
	REG_WRITE(PSB_G_DEBUG, g_debug | PSB_G_DEBUG_DISPLAY_FIRST);
}

/* Clears the priority bit if this driver set it, on each path that lets the display go, a failed
 * probe too. EMGD leaves it set; a module loaded
 * later in the same boot then starts from the firmware's priority, not this driver's. */
void poulsback_display_psb_priority_fini(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);

	if (!p->poulsback_display_priority_set)
		return;
	REG_WRITE(PSB_G_DEBUG, REG_READ(PSB_G_DEBUG) & ~PSB_G_DEBUG_DISPLAY_FIRST);
	p->poulsback_display_priority_set = false;
}

/* gma500's DSPARB 0x3f3e leaves Poulsbo's overlay one or two cachelines: a busy memory bus then
 * starves a scaled overlay until it stops loading images (HW-OVL-007). Poulsbo takes EMGD's split
 * and priority. */
void poulsback_display_psb_fifo(struct drm_device *dev)
{
	REG_WRITE(DSPARB, PSB_DSPARB_EMGD);
	poulsback_display_psb_priority(dev);
}

/* As they are, with a pipe on. DSPFW1-6 are not Poulsbo's watermarks. */
static void psb_display_show_fifo(struct seq_file *f, struct drm_device *dev)
{
	static const u32 regs[] = {DSPARB,	     DSPFW1,	  DSPFW2,      DSPFW3,
				   DSPFW4,	     DSPFW5,	  DSPFW6,      DSPCHICKENBIT,
				   PSB_FW_BLC1,	     PSB_FW_BLC2, PSB_FW_BLC3, FW_BLC_SELF,
				   PSB_MI_ARB_STATE, PSB_G_DEBUG};
	u32 v[ARRAY_SIZE(regs)], i;
	int ret;
	if (!gma_power_begin(dev, false)) {
		seq_puts(f, "fifo power off\n");
		return;
	}
	ret = sgx535_epoch_external_begin(dev);
	if (!ret) {
		for (i = 0; i < ARRAY_SIZE(regs); i++)
			v[i] = REGISTER_READ(dev, regs[i]);
		WARN_ON(sgx535_epoch_external_end(dev));
	}
	gma_power_end(dev);
	if (ret) {
		seq_printf(f, "fifo error %d\n", ret);
		return;
	}
	seq_printf(f, "fifo DSPARB 0x%08x DSPFW1 0x%08x DSPFW2 0x%08x DSPFW3 0x%08x\n", v[0], v[1],
		   v[2], v[3]);
	seq_printf(f, "fifo DSPFW4 0x%08x DSPFW5 0x%08x DSPFW6 0x%08x DSPCHICKENBIT 0x%08x\n", v[4],
		   v[5], v[6], v[7]);
	seq_printf(f, "fifo FW_BLC1 0x%08x FW_BLC2 0x%08x FW_BLC3 0x%08x\n", v[8], v[9], v[10]);
	seq_printf(f, "fifo FW_BLC_SELF 0x%08x MI_ARB_STATE 0x%08x G_DEBUG 0x%08x\n", v[11], v[12],
		   v[13]);
}

static int psb_display_show(struct seq_file *f, void *unused)
{
	struct drm_device *dev = f->private;
	struct drm_modeset_acquire_ctx ctx;
	u32 pipe, counts[5], users, bindings;
	bool on = false;
	int idx, ret;
	if (!drm_dev_enter(dev, &idx))
		return -ENODEV;
	ret = gma_display_get(dev);
	if (ret)
		goto exit;
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
	for (pipe = 0; pipe < 2; pipe++)
		on |= psb_display_show_pipe(f, dev, pipe);
	if (on)
		psb_display_show_fifo(f, dev);
	else
		seq_puts(f, "fifo pipes off\n");
	DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
	poulsback_framebuffer_counts(counts);
	seq_printf(f, "framebuffers created %u destroyed %u retire_queued %u freed %u held %u\n",
		   counts[0], counts[1], counts[2], counts[3], counts[4]);
	/* Without this reader's own user. */
	spin_lock_irq(&dev->event_lock);
	users = to_drm_psb_private(dev)->poulsback_display_users - 1;
	bindings = to_drm_psb_private(dev)->poulsback_display_bindings;
	spin_unlock_irq(&dev->event_lock);
	seq_printf(f, "display users %u bindings %u owners %u\n", users, bindings,
		   !!READ_ONCE(to_drm_psb_private(dev)->poulsback_display_owners[0]) +
			   !!READ_ONCE(to_drm_psb_private(dev)->poulsback_display_owners[1]));
	gma_display_put(dev);
	ret = 0;
exit:
	drm_dev_exit(idx);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(psb_display);

static int psb_position_show(struct seq_file *f, void *unused)
{
	struct drm_device *dev = f->private;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct psb_pipe_position at;
	u32 pipe, k, timing[6] = {0};
	u64 ns;
	int idx, ret;
	struct drm_modeset_acquire_ctx ctx;
	if (!drm_dev_enter(dev, &idx))
		return -ENODEV;
	/* No CRTC stop may run between a pipe's PIPECONF test and its other reads (HW-DISP-001). */
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
	ret = gma_display_get(dev);
	if (ret)
		goto unlock;
	for (pipe = 0; pipe < 2; pipe++) {
		const struct psb_offset *map = &p->regmap[pipe];
		if (!gma_power_begin(dev, false)) {
			seq_printf(f, "pipe%u power off\n", pipe);
			continue;
		}
		ns = ktime_get_ns();
		ret = psb_pipe_position(dev, pipe, &at);
		if (!ret && at.enabled) {
			const u32 regs[ARRAY_SIZE(timing)] = {map->htotal, map->hblank, map->hsync,
							      map->vtotal, map->vblank, map->vsync};
			for (k = 0; k < ARRAY_SIZE(timing); k++)
				timing[k] = REGISTER_READ(dev, regs[k]);
		}
		gma_power_end(dev);
		if (ret || !at.enabled) {
			seq_printf(f, "pipe%u enabled %d error %d\n", pipe, at.enabled, ret);
			continue;
		}
		seq_printf(f, "pipe%u ns %llu scanline %u frame %u pixel %u\n", pipe, ns,
			   at.scanline, at.frame, at.pixel);
		seq_printf(f, "pipe%u timing 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\n", pipe,
			   timing[0], timing[1], timing[2], timing[3], timing[4], timing[5]);
	}
	gma_display_put(dev);
	ret = 0;
unlock:
	DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
	drm_dev_exit(idx);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(psb_position);

void poulsback_display_psb_vblank(struct drm_device *dev, u32 pipe)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct poulsback_display_flips *flips = &p->poulsback_display_flips;
	struct drm_crtc *crtc = drm_crtc_from_index(dev, pipe);
	struct psb_pipe_position at;
	unsigned long flags;
	if (READ_ONCE(p->poulsback_sleep_prepared))
		return;
	if (sgx535_debug_on(SGX535_DEBUG_DISPLAY) && !psb_pipe_position(dev, pipe, &at) &&
	    at.enabled)
		psb_flips_record(dev, POULSBACK_DISPLAY_FLIP_VBLANK, pipe, &at);
	if (!crtc || pipe >= ARRAY_SIZE(flips->pending))
		return;
	spin_lock_irqsave(&dev->event_lock, flags);
	psb_flip_settle_locked(flips, pipe, crtc);
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

static int psb_flips_show(struct seq_file *f, void *unused)
{
	struct drm_device *dev = f->private;
	struct poulsback_display_flips *copy = kmalloc(sizeof(*copy), GFP_KERNEL);
	const u32 n = ARRAY_SIZE(copy->record);
	u32 i;
	if (!copy)
		return -ENOMEM;
	spin_lock_irq(&dev->event_lock);
	*copy = to_drm_psb_private(dev)->poulsback_display_flips;
	spin_unlock_irq(&dev->event_lock);
	for (i = copy->count > n ? copy->count - n : 0; i != copy->count; i++) {
		const struct poulsback_display_flip_record *r = &copy->record[i % n];
		seq_printf(f, "%u %s pipe%u ns %llu scanline %u frame %u pixel %u\n", i,
			   r->kind == POULSBACK_DISPLAY_FLIP_STORE ? "store" : "vblank", r->pipe,
			   r->ns, r->scanline, r->frame, r->pixel);
	}
	kfree(copy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(psb_flips);

/* poulsback_scanout_a and _b: what the pipe's primary plane scans out
 * (docs/internals/kernel/display.md "Scanout readback"). The rows are read through the kernel's own
 * mapping of the buffer, never the GTT aperture: a user mmap of it has hung the machine. The copy
 * runs with no lock, on a framebuffer reference that keeps the pages or the stolen range. */
#define PSB_SCANOUT_MAX (16u << 20)
struct psb_scanout {
	char head[256];
	size_t head_len, len;
	u8 *rows;
};

static u32 psb_scanout_bpp(u32 cntr)
{
	switch (cntr & DISPPLANE_PIXFORMAT_MASK) {
	case DISPPLANE_8BPP:
		return 8;
	case DISPPLANE_15_16BPP:
	case DISPPLANE_16BPP:
		return 16;
	case DISPPLANE_32BPP_NO_ALPHA:
	case DISPPLANE_32BPP:
		return 32;
	}
	return 0;
}

/* Every modeset lock held. 0 when the display is off or the admission is refused. */
static u32 psb_scanout_frame(struct drm_device *dev, u32 pipe, u32 *base)
{
	struct psb_pipe_position at = {};
	if (!gma_power_begin(dev, false))
		return 0;
	if (!sgx535_epoch_external_begin(dev)) {
		(void)psb_pipe_position(dev, pipe, &at);
		if (at.enabled && base)
			*base = REGISTER_READ(dev, to_drm_psb_private(dev)->regmap[pipe].base);
		WARN_ON(sgx535_epoch_external_end(dev));
	}
	gma_power_end(dev);
	return at.frame;
}

struct psb_scanout_source {
	struct drm_framebuffer *fb;
	/* The CRTC's primary_swaps when the reference was taken. */
	u32 swaps;
	bool typed;
	u64 first;
	u32 stride, height;
	size_t row;
};

/* After the copy: whether the plane still shows the framebuffer it read. The client may draw into
 * it after a flip's event, so a flip away and back counts too (primary_swaps). */
static bool psb_scanout_after(struct drm_crtc *crtc, const struct psb_scanout_source *c, u32 *frame,
			      u32 *base)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 pipe = to_gma_crtc(crtc)->pipe;
	struct poulsback_display_owner *o;
	struct drm_modeset_acquire_ctx ctx;
	bool same = false;
	int locked;
	*frame = *base = 0;
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, locked);
	o = READ_ONCE(p->poulsback_display_owners[pipe]);
	if (o)
		mutex_lock(&o->window.lock);
	*frame = psb_scanout_frame(dev, pipe, base);
	same = to_gma_crtc(crtc)->primary_swaps == c->swaps && crtc->primary->state &&
	       crtc->primary->state->fb == c->fb && (!c->typed || (o && o->shown == c->fb));
	if (o)
		mutex_unlock(&o->window.lock);
	DRM_MODESET_LOCK_ALL_END(dev, ctx, locked);
	if (locked)
		*frame = *base = 0;
	return !locked && same;
}

static const char *psb_scanout_check(struct drm_crtc *crtc, u32 cntr, u32 stride, u32 src,
				     struct psb_scanout_source *c)
{
	struct drm_psb_private *p = to_drm_psb_private(crtc->dev);
	struct poulsback_display_owner *o =
		READ_ONCE(p->poulsback_display_owners[to_gma_crtc(crtc)->pipe]);
	const struct drm_plane_state *ps = crtc->primary->state;
	struct drm_framebuffer *fb = ps ? ps->fb : NULL;
	u32 bpp = psb_scanout_bpp(cntr), width = (src >> 16) + 1, height = (src & 0xffff) + 1;
	u32 x = ps ? ps->src_x >> 16 : 0, y = ps ? ps->src_y >> 16 : 0;
	size_t len;
	if (!bpp)
		return "format";
	if (!fb || !fb->obj[0])
		return "no-framebuffer";
	if (poulsback_framebuffer_is_object(fb)) {
		if (!o || o->shown != fb || !poulsback_framebuffer_image(fb)->window)
			return "not-shown";
	} else if (poulsback_bo_is_object(fb->obj[0]) || !to_psb_gem_object(fb->obj[0])->stolen) {
		return "not-stolen";
	}
	/* DRM's framebuffer check keeps width * cpp within the pitch, so the row is within the
	 * stride once the plane's rectangle is inside the framebuffer. */
	c->row = (size_t)width * bpp / 8;
	c->first = (u64)y * fb->pitches[0] + (u64)x * fb->format->cpp[0];
	if (fb->pitches[0] != stride || fb->format->cpp[0] * 8 != bpp ||
	    (u64)x + width > fb->width || (u64)y + height > fb->height ||
	    c->first + (u64)(height - 1) * stride + c->row > fb->obj[0]->size)
		return "layout";
	if (check_mul_overflow(c->row, (size_t)height, &len) || len > PSB_SCANOUT_MAX)
		return "too-large";
	c->fb = fb;
	c->typed = poulsback_framebuffer_is_object(fb);
	c->stride = stride;
	c->height = height;
	return NULL;
}

static void psb_scanout_take(struct drm_crtc *crtc, struct psb_scanout *s)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 pipe = to_gma_crtc(crtc)->pipe;
	const struct psb_offset *map = &p->regmap[pipe];
	struct psb_scanout_source c = {};
	struct poulsback_display_owner *o = NULL;
	struct drm_modeset_acquire_ctx ctx;
	u32 conf = 0, cntr = 0, stride = 0, src = 0, base = 0, before = 0, after = 0,
	    base_after = 0;
	u32 y;
	bool same = false;
	const char *note = NULL;
	char error[16];
	int ret = 0, locked;
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, locked);
	o = READ_ONCE(p->poulsback_display_owners[pipe]);
	if (o)
		mutex_lock(&o->window.lock);
	if (!gma_power_begin(dev, false)) {
		note = "power-off";
		goto unlock;
	}
	ret = sgx535_epoch_external_begin(dev);
	if (!ret) {
		/* A disabled pipe's other registers must not be read (HW-DISP-001). */
		conf = REGISTER_READ(dev, map->conf);
		if (conf & PIPEACONF_ENABLE) {
			cntr = REGISTER_READ(dev, map->cntr);
			stride = REGISTER_READ(dev, map->stride);
			src = REGISTER_READ(dev, map->src);
			base = REGISTER_READ(dev, map->base);
		}
		WARN_ON(sgx535_epoch_external_end(dev));
	}
	gma_power_end(dev);
	if (ret) {
		snprintf(error, sizeof(error), "error%d", ret);
		note = error;
	} else if (!(conf & PIPEACONF_ENABLE)) {
		note = "pipe-off";
	} else {
		note = psb_scanout_check(crtc, cntr, stride, src, &c);
	}
	if (!note) {
		drm_framebuffer_get(c.fb);
		c.swaps = to_gma_crtc(crtc)->primary_swaps;
		before = psb_scanout_frame(dev, pipe, NULL);
	}
unlock:
	if (o)
		mutex_unlock(&o->window.lock);
	DRM_MODESET_LOCK_ALL_END(dev, ctx, locked);
	if (locked && c.fb) {
		drm_framebuffer_put(c.fb);
		c.fb = NULL;
	}
	if (locked) {
		snprintf(error, sizeof(error), "error%d", locked);
		note = error;
	}
	if (c.fb) {
		s->rows = kvmalloc(c.row * c.height, GFP_KERNEL);
		if (!s->rows)
			note = "nomem";
		for (y = 0; s->rows && !ret && y < c.height; y++) {
			u64 at = c.first + (u64)y * c.stride;
			if (c.typed)
				ret = poulsback_bo_read(c.fb->obj[0], at, s->rows + y * c.row,
							c.row);
			else
				memcpy_fromio(s->rows + y * c.row,
					      p->vram_addr +
						      to_psb_gem_object(c.fb->obj[0])->offset + at,
					      c.row);
			cond_resched();
		}
		if (ret) {
			snprintf(error, sizeof(error), "read%d", ret);
			note = error;
		}
		if (note) {
			kvfree(s->rows);
			s->rows = NULL;
		} else {
			s->len = c.row * c.height;
			/* Compared while the reference still holds c.fb: no other framebuffer can
			 * take its address. */
			same = psb_scanout_after(crtc, &c, &after, &base_after);
		}
		drm_framebuffer_put(c.fb);
	}
	s->head_len = scnprintf(
		s->head, sizeof(s->head),
		"pipe=%c enabled=%d format=0x%08x bpp=%u width=%u height=%u stride=%u base=0x%08x source=%s frame_before=%u frame_after=%u base_after=0x%08x same_fb=%d bytes=%zu note=%s\n",
		'A' + pipe, !!(conf & PIPEACONF_ENABLE), cntr & DISPPLANE_PIXFORMAT_MASK,
		psb_scanout_bpp(cntr), conf & PIPEACONF_ENABLE ? (src >> 16) + 1 : 0,
		conf & PIPEACONF_ENABLE ? (src & 0xffff) + 1 : 0, stride, base,
		s->len ? (c.typed ? "typed" : "console") : "none", s->len ? before : 0,
		s->len ? after : 0, base_after, same, s->len, note ?: "ok");
}

static int psb_scanout_open(struct inode *inode, struct file *file)
{
	struct drm_crtc *crtc = inode->i_private;
	struct psb_scanout *s = kzalloc(sizeof(*s), GFP_KERNEL);
	int idx, ret;
	if (!s)
		return -ENOMEM;
	if (!drm_dev_enter(crtc->dev, &idx)) {
		kfree(s);
		return -ENODEV;
	}
	ret = gma_display_get(crtc->dev);
	if (!ret) {
		psb_scanout_take(crtc, s);
		gma_display_put(crtc->dev);
	}
	drm_dev_exit(idx);
	if (ret) {
		kfree(s);
		return ret;
	}
	file->private_data = s;
	return 0;
}

static ssize_t psb_scanout_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct psb_scanout *s = file->private_data;
	loff_t at;
	ssize_t n;
	if (*pos < (loff_t)s->head_len)
		return simple_read_from_buffer(buf, count, pos, s->head, s->head_len);
	at = *pos - (loff_t)s->head_len;
	n = simple_read_from_buffer(buf, count, &at, s->rows, s->len);
	if (n > 0)
		*pos += n;
	return n;
}

static int psb_scanout_release(struct inode *inode, struct file *file)
{
	struct psb_scanout *s = file->private_data;
	kvfree(s->rows);
	kfree(s);
	return 0;
}

static const struct file_operations psb_scanout_fops = {
	.owner = THIS_MODULE,
	.open = psb_scanout_open,
	.read = psb_scanout_read,
	.release = psb_scanout_release,
	.llseek = default_llseek,
};

int poulsback_display_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_display_info *info = data;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc *crtc;
	int ret;
	(void)file;
	/* The outputs come in zero. */
	if (info->abi != POULSBACK_BO_ABI || info->width || info->height || info->stride ||
	    info->format || memchr_inv(info->reserved, 0, sizeof(info->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	/* Software state only. A render node takes each CRTC's lock and its primary plane's in
	 * turn, never every modeset lock. A CRTC with a typed framebuffer is preferred, because a
	 * client's image flips there. */
	drm_modeset_acquire_init(&ctx, 0);
retry:
	info->width = info->height = info->stride = info->format = 0;
	ret = 0;
	drm_for_each_crtc(crtc, dev)
	{
		struct drm_framebuffer *fb;
		ret = drm_modeset_lock(&crtc->mutex, &ctx);
		if (!ret && crtc->primary)
			ret = drm_modeset_lock(&crtc->primary->mutex, &ctx);
		if (ret)
			break;
		fb = crtc->primary ? psb_plane_fb(crtc->primary) : NULL;
		if (!crtc->enabled || !fb || fb->dev != dev || !psb_fb_layout(fb, true) ||
		    !psb_fb_covers(fb, &crtc->mode))
			continue;
		if (info->width && !poulsback_framebuffer_is_object(fb))
			continue;
		info->width = crtc->mode.hdisplay;
		info->height = crtc->mode.vdisplay;
		info->stride = fb->pitches[0];
		info->format = DRM_FORMAT_XRGB8888;
		if (poulsback_framebuffer_is_object(fb))
			break;
	}
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret)
		info->width = info->height = info->stride = info->format = 0;
	return ret;
}

void poulsback_display_debugfs_init(struct drm_minor *minor)
{
	u32 pipe;
	if (minor->type != DRM_MINOR_PRIMARY)
		return;
	debugfs_create_file("poulsback_display", 0444, minor->debugfs_root, minor->dev,
			    &psb_display_fops);
	debugfs_create_file("poulsback_position", 0444, minor->debugfs_root, minor->dev,
			    &psb_position_fops);
	debugfs_create_file("poulsback_flips", 0444, minor->debugfs_root, minor->dev,
			    &psb_flips_fops);
	for (pipe = 0; pipe < 2; pipe++) {
		struct drm_crtc *crtc = to_drm_psb_private(minor->dev)->pipe_to_crtc_mapping[pipe];
		if (crtc)
			debugfs_create_file(pipe ? "poulsback_scanout_b" : "poulsback_scanout_a",
					    0400, minor->debugfs_root, crtc, &psb_scanout_fops);
	}
}
