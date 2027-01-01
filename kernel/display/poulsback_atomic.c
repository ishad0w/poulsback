// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2006-2011 Intel Corporation
 *
 * Authors:
 *	Eric Anholt <eric@anholt.net>
 *	Patrik Jakobsson <patrik.r.jakobsson@gmail.com>
 */
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The atomic check, commit and commit tail, and the primary and cursor planes
 * (docs/internals/kernel/display.md). */
#include "poulsback_atomic.h"

#include <linux/delay.h>
#include <linux/dma-resv.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_print.h>

#include "framebuffer.h"
#include "gem.h"
#include "gma_display.h"
#include "poulsback_bo.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_errsite.h"
#include "poulsback_framebuffer.h"
#include "poulsback_hdmi.h"
#include "poulsback_overlay.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* The framebuffer CRTC's primary plane showed before this commit. */
static struct drm_framebuffer *psb_intel_old_fb(struct drm_atomic_state *state,
						struct drm_crtc *crtc)
{
	struct drm_plane_state *ps = drm_atomic_get_old_plane_state(state, crtc->primary);

	return ps ? ps->fb : crtc->primary->state->fb;
}

/* Whether the primary plane moves CRTC's base: a new framebuffer or source
 * position (the legacy set_config's base change). */
static bool psb_intel_base_changed(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	struct drm_plane_state *old_ps = drm_atomic_get_old_plane_state(state, crtc->primary);
	struct drm_plane_state *new_ps = drm_atomic_get_new_plane_state(state, crtc->primary);

	return new_ps && (new_ps->fb != old_ps->fb || new_ps->src_x != old_ps->src_x ||
			  new_ps->src_y != old_ps->src_y);
}

/* Whether every connector on crtc is off by DPMS (connector->dpms, which
 * drm_atomic_connector_commit_dpms writes before its commit). */
static bool psb_intel_connectors_off(struct drm_device *dev, struct drm_crtc *crtc)
{
	struct drm_connector_list_iter it;
	struct drm_connector *connector;
	bool off = true;

	drm_connector_list_iter_begin(dev, &it);
	drm_for_each_connector_iter(connector,
				    &it) if (connector->state && connector->state->crtc == crtc &&
					     connector->dpms == DRM_MODE_DPMS_ON) off = false;
	drm_connector_list_iter_end(&it);
	return off;
}

/* Every refusal of psb_intel_atomic_check names its step. */
static int psb_intel_check_step(struct drm_device *dev, const char *step, int ret)
{
	/* EDEADLK is the modeset locks' backoff, no refusal. */
	if (ret && ret != -EDEADLK)
		drm_dbg_kms(dev, "atomic check: %s refused (%d)\n", step, ret);
	return ret;
}

int psb_intel_atomic_check(struct drm_device *dev, struct drm_atomic_state *state)
{
	/* The qualified pipes: those an output's encoder can drive (the
	 * panel's, an SDVO VGA's, a bound HDMI function's), one rule for
	 * every output. */
	struct drm_crtc_state *old_cs, *new_cs;
	struct drm_encoder *encoder;
	struct drm_crtc *crtc;
	u32 qualified = 0;
	int i, ret;

	drm_for_each_encoder(encoder, dev) qualified |= encoder->possible_crtcs;

	ret = psb_intel_check_step(dev, "modeset lock", poulsback_display_psb_atomic_lock(state));
	if (ret)
		return ret;
	for_each_oldnew_crtc_in_state(state, crtc, old_cs, new_cs, i)
	{
		struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
		struct drm_framebuffer *old_fb = psb_intel_old_fb(state, crtc);
		struct drm_framebuffer *fb = ps ? ps->fb : old_fb;

		/* A state that enables an unqualified pipe is refused before any
		 * encoder or CRTC callback. */
		if (new_cs->enable && !(qualified & BIT(to_gma_crtc(crtc)->pipe))) {
			drm_dbg_kms(dev, "[CRTC:%d] pipe is not qualified\n", crtc->base.id);
			return -EINVAL;
		}
		/* The palette's 256 entries, as GAMMA_LUT_SIZE says. */
		if (new_cs->gamma_lut && drm_color_lut_size(new_cs->gamma_lut) != 256) {
			drm_dbg_kms(dev, "[CRTC:%d] GAMMA_LUT is not 256 entries\n", crtc->base.id);
			return -EINVAL;
		}
		/* A CRTC routing an HDMI unit held in its reset for the boot
		 * stays off (its mode set programs nothing past the PLL): only
		 * a commit that leaves it inactive passes. */
		if (new_cs->active && poulsback_hdmi_pipe_held(crtc, new_cs)) {
			drm_dbg_kms(dev, "[CRTC:%d] HDMI unit held in reset\n", crtc->base.id);
			return -EIO;
		}
		/* A CRTC-only disable (no plane in the commit) under a typed
		 * front would leave the typed framebuffer on a disabled CRTC,
		 * and a CRTC-only enable would then show it with no scanout
		 * pin of the console: a compositor takes
		 * the plane off in its disable. */
		if (old_cs->enable && !new_cs->enable && !ps &&
		    poulsback_framebuffer_is_object(old_fb)) {
			drm_dbg_kms(dev,
				    "[CRTC:%d] disable under a typed front without its plane\n",
				    crtc->base.id);
			return -EOPNOTSUPP;
		}
		/* A plane taken off the typed framebuffer it shows on an
		 * enabled pipe gets the console's back (X dead before its own
		 * restore: atomic_remove_fb's first try). An atomic client's
		 * primary disable (FB_ID 0 with the CRTC on) is the same state
		 * and gets the same console. */
		if (new_cs->enable && !fb && ps) {
			ret = psb_intel_check_step(
				dev, "console return",
				poulsback_display_psb_legacy_back(crtc, new_cs, ps, old_fb));
			if (ret)
				return ret;
			fb = ps->fb;
		}
		/* Otherwise an enabled pipe may run with its primary plane off:
		 * the plane's enable bit follows its framebuffer
		 * (gma_crtc_plane_shown, gma_pipe_set_base). A CRTC-only
		 * enable without one is refused under a display owner, whose
		 * finish needs its console or a disabled CRTC, but
		 * a late owner's, which has no console; a
		 * commit with the plane in it (atomic_remove_fb's first try)
		 * runs the owner's finish first (psb_commit_legacy). */
		if (new_cs->enable && !fb && !ps && to_gma_crtc(crtc)->pipe < 2 &&
		    READ_ONCE(to_drm_psb_private(dev)
				      ->poulsback_display_owners[to_gma_crtc(crtc)->pipe]) &&
		    !poulsback_display_psb_late(crtc)) {
			drm_dbg_kms(dev, "[CRTC:%d] primary plane off under a display owner\n",
				    crtc->base.id);
			return -EOPNOTSUPP;
		}
		/* A pipe whose plane the hardware no longer showed as the
		 * state has it when a master came or the last client left
		 * (poulsback_display_psb_plane_audit: the VGA BIOS's text mode,
		 * which X's vesa fallback, started before this module bound,
		 * restored at its exit): a commit with its primary plane
		 * (fbdev's restore, X's first typed show, another client's
		 * legacy framebuffer) is a mode set, which programs the whole
		 * pipe again. The mark only: no hardware access here. So is
		 * one on a pipe that a refused mode left off (mode_failed). */
		if (ps && old_cs->active && new_cs->active &&
		    !drm_atomic_crtc_needs_modeset(new_cs) && to_gma_crtc(crtc)->pipe < 2 &&
		    (to_gma_crtc(crtc)->mode_failed ||
		     READ_ONCE(to_drm_psb_private(dev)
				       ->poulsback_display_plane_lost[to_gma_crtc(crtc)->pipe])))
			new_cs->mode_changed = true;
		/* A new format is a mode set, as in drm_crtc_helper_set_config;
		 * a typed switch keeps its own format rules, as before atomic
		 * commits. */
		if (old_cs->enable && new_cs->enable && old_fb && fb &&
		    old_fb->format != fb->format && !poulsback_framebuffer_is_object(old_fb) &&
		    !poulsback_framebuffer_is_object(fb))
			new_cs->mode_changed = true;
		/* A legacy framebuffer onto a late owner's typed front (fbdev's
		 * restore; the owner has no console to return), or a typed one
		 * onto a legacy one there (a compositor's return in fbdev's
		 * mode): a mode set, whose prepare stops the pipe, so that the
		 * typed image retires at that stop before gma500's legacy base,
		 * or the typed base comes on a stopped pipe
		 * (poulsback_display_psb_late). */
		if (old_cs->enable && new_cs->enable && fb && old_fb &&
		    poulsback_framebuffer_is_object(fb) !=
			    poulsback_framebuffer_is_object(old_fb) &&
		    poulsback_display_psb_late(crtc))
			new_cs->mode_changed = true;
		/* DPMS under a typed front keeps the pipe (Present needs its
		 * vblanks), and so does connector DPMS (no plane in the commit:
		 * X's output off) while this pipe has a display owner: the
		 * images the console's restore replaced retire on the pipe's
		 * frames, and a stopped pipe would keep them mapped. Another
		 * pipe's owner does not keep this one. fbdev's blank carries
		 * its plane and stops the pipe. The tail switches the panel
		 * only. Not on Oak Trail's HDMI pipe: its output off stops
		 * the pipe's frame counter (HW-GMA600-013), so its DPMS off
		 * stops the pipe, as the vendor drivers' does. */
		if (old_cs->active && !new_cs->active && new_cs->enable && !new_cs->mode_changed &&
		    fb == old_fb && !gma_pipe_has_type(crtc, INTEL_OUTPUT_HDMI) &&
		    (poulsback_framebuffer_is_object(fb) ||
		     (!ps && to_gma_crtc(crtc)->pipe < 2 &&
		      READ_ONCE(to_drm_psb_private(dev)
					->poulsback_display_owners[to_gma_crtc(crtc)->pipe]))) &&
		    drm_mode_equal(&old_cs->mode, &new_cs->mode) &&
		    psb_intel_connectors_off(dev, crtc) &&
		    to_gma_crtc(crtc)->panel_dpms == DRM_MODE_DPMS_ON) {
			/* Only the legacy DPMS entry, which turned its
			 * connectors off first and finds the panel still on,
			 * switches the panel alone. An atomic ACTIVE 0, or
			 * one after the panel is off, stops the pipe:
			 * ACTIVE then reads 0. */
			new_cs->active = true;
		}
		/* A pipe that ends off takes no new base, unless the commit
		 * disables it: its store would program a stopped pipe's plane
		 * (HW-DISP-001), and a store left for DPMS on would pin and
		 * unpin a buffer the plane never showed. EINVAL: libdrm retries
		 * EAGAIN, and nothing would turn the pipe on. */
		/* A typed switch in the commit that stops the pipe is
		 * stored while the pipe still runs, and the console's return
		 * on a pipe that stays off writes nothing. A legacy
		 * framebuffer taken off the plane of a pipe that is off (IGT's
		 * exit after a CRTC disable that left its planes) stores
		 * no base: the plane is off with its pipe. */
		if (!new_cs->active && (new_cs->enable || !old_cs->enable) &&
		    psb_intel_base_changed(state, crtc) &&
		    (fb || poulsback_framebuffer_is_object(old_fb)) &&
		    !(old_cs->active && (poulsback_framebuffer_is_object(old_fb) ||
					 poulsback_framebuffer_is_object(fb))) &&
		    !(!old_cs->active && new_cs->enable &&
		      poulsback_display_psb_stopped_back(crtc, old_fb, fb))) {
			drm_dbg_kms(dev, "[CRTC:%d] is off\n", crtc->base.id);
			return -EINVAL;
		}
	}
	ret = psb_intel_check_step(dev, "modeset", drm_atomic_helper_check_modeset(dev, state));
	if (ret)
		return ret;
	/* A held owner's pipe (poulsback_display_psb_pipe_held) is in an
	 * unknown state: no mode set, DPMS change or disable reaches it, with
	 * or without its primary plane (a late owner's curtain), TEST_ONLY
	 * too. The mode-set flags exist only once check_modeset ran. */
	for_each_new_crtc_in_state(state, crtc, new_cs, i)
	{
		if (drm_atomic_crtc_needs_modeset(new_cs) &&
		    poulsback_display_psb_pipe_held(crtc)) {
			drm_dbg_kms(dev, "[CRTC:%d] owner held\n", crtc->base.id);
			return -EBUSY;
		}
	}
	/* The overlay follows its pipe's mode sets and DPMS. */
	ret = psb_intel_check_step(dev, "overlay", poulsback_overlay_atomic_check(state));
	if (ret)
		return ret;
	ret = psb_intel_check_step(dev, "planes", drm_atomic_helper_check_planes(dev, state));
	if (ret)
		return ret;
	/* The typed switches' and the legacy flips' rules: what passes here,
	 * TEST_ONLY's answer, the commit refuses only for its listed reasons
	 * (poulsback_display_psb_commit_prepare). */
	ret = psb_intel_check_step(dev, "typed framebuffer",
				   poulsback_display_psb_atomic_check(state));
	if (ret)
		return ret;
	/* A legacy cursor ioctl's update is async when it can be
	 * (drm_atomic_helper_check's rule). */
	if (state->legacy_cursor_update)
		state->async_update = !drm_atomic_helper_async_check(dev, state);
	return 0;
}

/* Every walk below takes the encoders on a CRTC in the encoder list's order,
 * as the legacy helpers do, on the legacy routing: the old one until the tail
 * updates it. */
static void psb_intel_encoders_dpms(struct drm_crtc *crtc, int mode)
{
	struct drm_encoder *encoder;

	drm_for_each_encoder(encoder, crtc->dev)
	{
		const struct drm_encoder_helper_funcs *funcs = encoder->helper_private;

		if (encoder->crtc == crtc && funcs->dpms)
			funcs->dpms(encoder, mode);
	}
	to_gma_crtc(crtc)->panel_dpms = mode;
}

/* What the connectors on CRTC ask for: on when any of them is. */
static int psb_intel_connectors_dpms(struct drm_crtc *crtc)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *connector;
	int mode = DRM_MODE_DPMS_OFF;

	drm_connector_list_iter_begin(crtc->dev, &iter);
	drm_for_each_connector_iter(connector, &iter) if (connector->state->crtc == crtc &&
							  connector->dpms == DRM_MODE_DPMS_ON)
		mode = DRM_MODE_DPMS_ON;
	drm_connector_list_iter_end(&iter);
	return mode;
}

/* A set_config on an active CRTC (its primary plane and connectors in the
 * commit) turns those connectors on, as a mode set does in
 * drm_atomic_helper_update_legacy_modeset_state. DPMS off under a typed front
 * keeps the CRTC active (atomic_check), so the console's restore or X's
 * SETCRTC is no mode set and would leave the panel dark. A DPMS commit has no
 * plane in it, a page flip no connector. Those legacy entries' states allow a
 * mode set (drm_atomic_state_init); an atomic client's without
 * DRM_MODE_ATOMIC_ALLOW_MODESET does not, and leaves DPMS as it is (read
 * here, not to choose a mode set). */
static void psb_intel_set_config_dpms(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	struct drm_connector_state *conn_state;
	struct drm_connector *connector;
	int i;

	if (!state->allow_modeset || !drm_atomic_get_new_plane_state(state, crtc->primary))
		return;
	for_each_new_connector_in_state(state, connector, conn_state,
					i) if (conn_state->crtc == crtc) connector->dpms =
		DRM_MODE_DPMS_ON;
}

/* drm_crtc_helper_set_mode's calls without drm_crtc_prepare_encoders' writes
 * to unused encoders, in three deliberate departures: the timestamp
 * constants before mode_set (below); the encoders' mode_set before the
 * CRTC's, so that the LVDS encoder programs PFIT_CONTROL before the CRTC
 * enables the pipe (the CRTC leaves PFIT alone on LVDS); and a mode that the
 * CRTC's mode_set refuses leaves the pipe and its encoders off (mode_failed),
 * as their registers are still an earlier mode's. True when the CRTC's
 * mode_set ran and accepted the mode. */
static bool psb_intel_crtc_set_mode(struct drm_crtc *crtc, const struct drm_crtc_state *old_cs,
				    struct drm_crtc_state *new_cs, struct drm_framebuffer *old_fb)
{
	const struct drm_crtc_helper_funcs *crtc_funcs = crtc->helper_private;
	struct drm_encoder *encoder;
	int ret;

	drm_mode_copy(&crtc->hwmode, &new_cs->adjusted_mode);
	drm_for_each_encoder(encoder, crtc->dev) if (encoder->crtc == crtc &&
						     encoder->helper_private->prepare)
		encoder->helper_private->prepare(encoder);
	poulsback_display_psb_pipe_stopping(crtc);
	crtc_funcs->prepare(crtc);
	/* prepare's vblank_off cleared their clock: the commit's vblank_on
	 * needs it, and so does DRM's vblank time of a held pipe. */
	drm_calc_timestamping_constants(crtc, &new_cs->adjusted_mode);
	/* A stop no witness confirmed (the typed owner held): no new mode on
	 * a pipe that may still run. */
	if (poulsback_display_psb_pipe_stopped(crtc, &old_cs->adjusted_mode))
		return false;
	drm_for_each_encoder(encoder, crtc->dev) if (encoder->crtc == crtc &&
						     encoder->helper_private->mode_set)
		encoder->helper_private->mode_set(encoder, &new_cs->mode, &new_cs->adjusted_mode);
	ret = crtc_funcs->mode_set(crtc, &new_cs->mode, &new_cs->adjusted_mode, crtc->x, crtc->y,
				   old_fb);
	to_gma_crtc(crtc)->mode_failed = ret;
	to_gma_crtc(crtc)->programmed = !ret;
	to_gma_crtc(crtc)->panel_dpms = ret ? DRM_MODE_DPMS_OFF : DRM_MODE_DPMS_ON;
	if (ret) {
		drm_err(crtc->dev, "[CRTC:%d] mode set failed (%d): the pipe stays off\n",
			crtc->base.id, ret);
		to_gma_crtc(crtc)->cursor_lost = true;
		return false;
	}
	crtc_funcs->commit(crtc);
	drm_for_each_encoder(encoder, crtc->dev) if (encoder->crtc == crtc &&
						     encoder->helper_private->commit)
		encoder->helper_private->commit(encoder);
	return true;
}

/* Whether the primary plane shows a framebuffer: with none (an atomic
 * client's primary off) the plane stays off while its pipe runs. */
bool gma_crtc_plane_shown(struct drm_crtc *crtc)
{
	return crtc->primary->state && crtc->primary->state->fb &&
	       !poulsback_display_psb_borrowed(crtc->primary->state);
}

/* The framebuffer whose BO holds the pipe's scanout pin, with a reference:
 * gma500's base change and a flip's store move it, a disable returns it. It
 * is never derived from the plane state, which a CRTC-only commit leaves on
 * a framebuffer the pipe no longer shows. FB's pin is
 * the caller's, now the record's; the replaced framebuffer is returned with
 * its pin and reference for gma_crtc_scanout_release (or a flip's release). */
struct drm_framebuffer *gma_crtc_scanout_swap(struct drm_crtc *crtc, struct drm_framebuffer *fb)
{
	struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
	struct drm_framebuffer *old = gma_crtc->scanout;

	if (fb)
		drm_framebuffer_get(fb);
	gma_crtc->scanout = fb;
	return old;
}

void gma_crtc_scanout_release(struct drm_framebuffer *fb)
{
	if (!fb)
		return;
	psb_gem_unpin(to_psb_gem_object(fb->obj[0]));
	drm_framebuffer_put(fb);
}

/*
 * A cursor image (prepare_fb pinned it) into the cursor's own stolen memory, the
 * only one its plane fetches (psb_intel_cursor_init), outside the power gate
 * (stolen is RAM). So a replaced image may be unpinned at once, without a wait
 * for the running pipe.
 */
void gma_cursor_load(struct drm_crtc *crtc, struct drm_framebuffer *fb)
{
	struct drm_device *dev = crtc->dev;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
	struct psb_gem_object *pobj, *cursor_pobj = gma_crtc->cursor_pobj;
	void *tmp_dst = dev_priv->vram_addr + cursor_pobj->offset;
	int i, cursor_pages;

	if (poulsback_framebuffer_is_object(fb)) {
		if (poulsback_framebuffer_cursor_copy(fb, tmp_dst))
			drm_err_once(dev, "cursor image not copied\n");
		return;
	}
	pobj = to_psb_gem_object(fb->obj[0]);
	cursor_pages = fb->obj[0]->size / PAGE_SIZE;
	if (cursor_pages > 4)
		cursor_pages = 4; /* Prevent overflow */

	/* Copy the cursor to cursor mem */
	for (i = 0; i < cursor_pages; i++) {
		memcpy_from_page(tmp_dst, pobj->pages[i], 0, PAGE_SIZE);
		tmp_dst += PAGE_SIZE;
	}
}

/* The cursor off and its base 0. */
static void gma_cursor_hide(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	int pipe = to_gma_crtc(crtc)->pipe;

	if (gma_power_begin(dev, false)) {
		REG_WRITE((pipe == 0) ? CURACNTR : CURBCNTR, CURSOR_MODE_DISABLE);
		REG_WRITE((pipe == 0) ? CURABASE : CURBBASE, 0);
		gma_power_end(dev);
	}
}

/* The cursor plane's registers, in gma500's legacy order: a new
 * image is loaded first (gma_cursor_load), then CNTR and BASE; a move writes POS and BASE; no image
 * writes CNTR off and BASE 0. */
static void gma_cursor_update(struct drm_crtc *crtc, struct drm_framebuffer *old_fb,
			      struct drm_plane_state *state, bool moved)
{
	struct drm_device *dev = crtc->dev;
	struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
	int pipe = gma_crtc->pipe;
	uint32_t control = (pipe == 0) ? CURACNTR : CURBCNTR;
	uint32_t base = (pipe == 0) ? CURABASE : CURBBASE;
	struct drm_framebuffer *fb = state->fb;
	int x = state->crtc_x, y = state->crtc_y;
	uint32_t temp = 0;

	if (!fb) {
		gma_cursor_hide(crtc);
		return;
	}

	/*
	 * A typed image is loaded whenever it becomes the plane's: wlroots
	 * renders each shape into a new framebuffer, and a redraw of the shown
	 * one is not copied.
	 */
	if (fb != old_fb)
		gma_cursor_load(crtc, fb);
	if (!moved && fb == old_fb)
		return;

	temp = 0;
	if (x < 0) {
		temp |= (CURSOR_POS_SIGN << CURSOR_X_SHIFT);
		x = -x;
	}
	if (y < 0) {
		temp |= (CURSOR_POS_SIGN << CURSOR_Y_SHIFT);
		y = -y;
	}

	temp |= ((x & CURSOR_POS_MASK) << CURSOR_X_SHIFT);
	temp |= ((y & CURSOR_POS_MASK) << CURSOR_Y_SHIFT);

	if (gma_power_begin(dev, false)) {
		REG_WRITE((pipe == 0) ? CURAPOS : CURBPOS, temp);
		if (fb != old_fb)
			REG_WRITE(control,
				  (pipe << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE);
		REG_WRITE(base, gma_crtc->cursor_addr);
		gma_power_end(dev);
	}
}

/* The cursor planes of a blocking commit (an async update writes its own):
 * a hide while the pipe still runs, before any pipe stops; a shown cursor's
 * new image or position once its pipe runs. A pipe that is off, also after a
 * refused mode, is written nothing. A shown cursor goes off before its pipe
 * stops, for a mode set too: the pipe does not start on an image that the plane
 * may have left, whose pin is gone. Where the registers are not the plane's
 * (cursor_lost), the mode set or DPMS on that lights the pipe is followed by
 * all of them, or by the hide. */
static void psb_intel_cursors(struct drm_atomic_state *state, bool hide)
{
	struct drm_plane_state *old_ps, *new_ps;
	struct drm_crtc_state *old_cs, *new_cs;
	struct drm_plane *plane;
	struct drm_crtc *lit;
	int i;

	for_each_oldnew_plane_in_state(state, plane, old_ps, new_ps, i)
	{
		struct drm_crtc *crtc = hide ? old_ps->crtc : new_ps->crtc;
		struct drm_crtc_state *cs =
			crtc && hide ? drm_atomic_get_old_crtc_state(state, crtc) : NULL;
		bool moved = new_ps->crtc_x != old_ps->crtc_x || new_ps->crtc_y != old_ps->crtc_y;

		if (crtc && !cs)
			cs = crtc->state;
		if (plane->type != DRM_PLANE_TYPE_CURSOR || !crtc || !new_ps->fb != hide ||
		    (!hide && new_ps->fb == old_ps->fb && !moved) || (hide && !old_ps->fb))
			continue;
		if (!cs->active)
			to_gma_crtc(crtc)->cursor_lost = true;
		/* A held owner's pipe (poulsback_display_psb_pipe_held) is
		 * in an unknown state: no cursor write reaches it. */
		if (poulsback_display_psb_pipe_held(crtc) || to_gma_crtc(crtc)->mode_failed ||
		    to_gma_crtc(crtc)->cursor_lost)
			continue;
		gma_cursor_update(crtc, old_ps->fb, new_ps, moved);
	}
	for_each_oldnew_crtc_in_state(state, lit, old_cs, new_cs, i)
	{
		if (to_gma_crtc(lit)->mode_failed || poulsback_display_psb_pipe_held(lit))
			continue;
		if (hide) {
			if (old_cs->active && drm_atomic_crtc_needs_modeset(new_cs) &&
			    lit->cursor->state->fb) {
				gma_cursor_hide(lit);
				to_gma_crtc(lit)->cursor_lost = true;
			}
			continue;
		}
		if (!to_gma_crtc(lit)->cursor_lost || !new_cs->active)
			continue;
		/* The plane's own state: a hidden cursor is not in the commit. */
		gma_cursor_update(lit, NULL, lit->cursor->state, true);
		to_gma_crtc(lit)->cursor_lost = false;
	}
}

/* The legacy helpers' sequence (drm_crtc_helper.c) minus
 * their calls on objects no state holds: pipes that go off or stop, on the
 * old routing; the new routing; then each pipe's mode set, DPMS on or plane
 * update, and its panel's DPMS; the cursors around them; last every event not
 * armed for a typed latch, a client's on a commit with no mode or new
 * base for the next vblank. */
static void psb_intel_atomic_commit_tail(struct drm_atomic_state *state,
					 struct poulsback_display_psb_commit *typed)
{
	struct drm_device *dev = state->dev;
	struct drm_crtc_state *old_cs, *new_cs;
	struct drm_crtc *crtc, *overlay_crtc = NULL;
	bool armed;
	int i, ret;

	psb_intel_cursors(state, true);
	/* The overlay off before its pipe's planes, vblank, pipe, PLL or port.
	 * A failed off reports on the event of the CRTC it was on. */
	ret = poulsback_overlay_commit_off(state, &overlay_crtc);
	new_cs = ret && overlay_crtc ? drm_atomic_get_new_crtc_state(state, overlay_crtc) : NULL;
	if (new_cs)
		poulsback_display_psb_event_error(typed, overlay_crtc, new_cs, ret);
	for_each_oldnew_crtc_in_state(state, crtc, old_cs, new_cs, i)
	{
		struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
		struct drm_encoder *encoder;

		if (!drm_atomic_crtc_needs_modeset(new_cs))
			continue;
		/* A typed switch in a commit that stops the pipe: stored
		 * while it runs (atomic_check), the replaced image retiring
		 * at the stop; a disable's console return on a pipe
		 * already off is the stop's witness alone; a late
		 * owner's typed front, or one the console replaces in a mode
		 * set, leaves before this mode set's stop. */
		if ((old_cs->active && !new_cs->active) || (old_cs->enable && !new_cs->enable) ||
		    poulsback_display_psb_mode_set_return(typed, crtc))
			poulsback_display_psb_commit_plane(typed, crtc, new_cs);
		if (poulsback_display_psb_pipe_held(crtc)) {
			/* That store held the owner (its readback missed, the
			 * source lost): no encoder or pipe write reaches it. */
		} else if (old_cs->enable && !new_cs->enable) {
			/* drm_crtc_helper_disable: encoders, then the pipe. */
			drm_for_each_encoder(encoder, dev)
			{
				const struct drm_encoder_helper_funcs *funcs =
					encoder->helper_private;

				if (encoder->crtc != crtc)
					continue;
				if (funcs->disable)
					funcs->disable(encoder);
				else if (funcs->dpms)
					funcs->dpms(encoder, DRM_MODE_DPMS_OFF);
			}
			poulsback_display_psb_pipe_stopping(crtc);
			gma_crtc_disable(crtc);
			poulsback_display_psb_pipe_stopped(crtc, &old_cs->adjusted_mode);
			gma_crtc->panel_dpms = DRM_MODE_DPMS_OFF;
		} else if (old_cs->active && !new_cs->active) {
			/* DPMS off: encoders, then the pipe. */
			psb_intel_encoders_dpms(crtc, DRM_MODE_DPMS_OFF);
			poulsback_display_psb_pipe_stopping(crtc);
			crtc->helper_private->dpms(crtc, DRM_MODE_DPMS_OFF);
			poulsback_display_psb_pipe_stopped(crtc, &old_cs->adjusted_mode);
		}
		if (!new_cs->active && (new_cs->mode_changed || new_cs->connectors_changed))
			gma_crtc->programmed = false;
	}
	drm_atomic_helper_update_legacy_modeset_state(dev, state);
	drm_atomic_helper_calc_timestamping_constants(state);
	for_each_oldnew_crtc_in_state(state, crtc, old_cs, new_cs, i)
	{
		struct gma_crtc *gma_crtc = to_gma_crtc(crtc);
		struct drm_framebuffer *old_fb = psb_intel_old_fb(state, crtc);
		int dpms;

		if (!new_cs->enable)
			continue;
		if (drm_atomic_crtc_needs_modeset(new_cs)) {
			if (!new_cs->active)
				continue;
			/* An off pipe kept its base (atomic_check): DPMS on
			 * with a new framebuffer or position is a mode set, and
			 * so is DPMS on of a pipe whose plane the audit found
			 * not the driver's (poulsback_display_psb_plane_audit).
			 * A pipe the driver stopped that something outside it
			 * lit meanwhile (the VGA BIOS, X's vesa fallback)
			 * counts as on, in any mode set: its prepare stops it
			 * (VGACNTRL too) before its DPLL, pipe and plane are
			 * written. At init the pipe already counts as on. */
			bool *lost =
				gma_crtc->pipe < 2
					? &to_drm_psb_private(dev)
						   ->poulsback_display_plane_lost[gma_crtc->pipe]
					: NULL;
			bool dpms_on = old_cs->enable && !old_cs->active && !new_cs->mode_changed &&
				       !new_cs->connectors_changed && gma_crtc->programmed &&
				       !psb_intel_base_changed(state, crtc) &&
				       !(lost && READ_ONCE(*lost));

			if (!old_cs->active && !gma_crtc->active &&
			    poulsback_display_psb_pipe_running(crtc)) {
				drm_info(
					dev,
					"pipe %d runs where the driver stopped it (firmware or another driver): the mode set stops it first\n",
					gma_crtc->pipe);
				gma_crtc->active = true;
				dpms_on = false;
			}
			if (dpms_on) {
				/* DPMS on: the pipe, then the encoders. */
				crtc->helper_private->dpms(crtc, DRM_MODE_DPMS_ON);
				psb_intel_encoders_dpms(crtc, DRM_MODE_DPMS_ON);
			} else if (psb_intel_crtc_set_mode(crtc, old_cs, new_cs, old_fb) && lost) {
				/* The mode set ran: the pipe is the driver's again
				 * (atomic_check). */
				WRITE_ONCE(*lost, false);
			}
			/* A typed framebuffer's store once the pipe runs. */
			poulsback_display_psb_commit_plane(typed, crtc, new_cs);
		} else if (!poulsback_display_psb_commit_plane(typed, crtc, new_cs) &&
			   psb_intel_base_changed(state, crtc)) {
			/* The legacy set_config's base change. */
			crtc->helper_private->mode_set_base(crtc, crtc->x, crtc->y, old_fb);
		}
		/* A held owner's pipe (a stop no witness confirmed, in this
		 * mode set or before) is in an unknown state: its panel's
		 * DPMS is not written. A pipe that a refused mode left off
		 * keeps its panel off. */
		if (!new_cs->active || gma_crtc->mode_failed ||
		    poulsback_display_psb_pipe_held(crtc))
			continue;
		/* A new gamma table on a running pipe; a mode set and DPMS on
		 * load the state's own. */
		if (new_cs->color_mgmt_changed && !drm_atomic_crtc_needs_modeset(new_cs))
			gma_crtc_load_lut(crtc);
		/* A typed front's panel follows its connectors' DPMS. */
		psb_intel_set_config_dpms(state, crtc);
		dpms = psb_intel_connectors_dpms(crtc);
		if (dpms != gma_crtc->panel_dpms)
			psb_intel_encoders_dpms(crtc, dpms);
	}

	/* An overlay load that failed reports on its CRTC's event, wherever
	 * that event waits (here, or a typed primary's latch). */
	ret = poulsback_overlay_commit_on(state, &overlay_crtc);
	new_cs = ret && overlay_crtc ? drm_atomic_get_new_crtc_state(state, overlay_crtc) : NULL;
	if (new_cs)
		poulsback_display_psb_event_error(typed, overlay_crtc, new_cs, ret);
	/* A primary's scaled image on the overlay now: its plane off. */
	poulsback_display_psb_commit_dark(typed, state, ret ? overlay_crtc : NULL);
	psb_intel_cursors(state, false);

	/* A client's event on a commit that neither sets a mode nor shows a
	 * new legacy base (the CRTC alone, a cursor, the overlay, or the
	 * primary plane off: Weston's planes-only frames) reports the next
	 * vblank: armed for it under a vblank reference, which DRM's vblank
	 * handler returns as it sends it. Sent now, it would carry the count
	 * and time cached when the vblank interrupt last ran, stale on a pipe
	 * whose interrupt is off. Sent at once, as the legacy entries':
	 * setup_commit's own event (fbdev, SETCRTC), a mode set's or a new
	 * base's (X's flips rely on it), an inactive CRTC's, or one whose
	 * reference is refused (the pipe off, the device asleep). */
	for_each_new_crtc_in_state(state, crtc, new_cs, i)
	{
		const struct drm_plane_state *ps =
			drm_atomic_get_new_plane_state(state, crtc->primary);
		const struct drm_plane_state *old_ps =
			drm_atomic_get_old_plane_state(state, crtc->primary);
		bool fresh;

		if (!new_cs->event)
			continue;
		armed = new_cs->active && poulsback_display_psb_event_real(new_cs) &&
			!drm_atomic_crtc_needs_modeset(new_cs) &&
			(!psb_intel_base_changed(state, crtc) || !ps->fb) &&
			!drm_crtc_vblank_get(crtc);
		/* A flip between scaled primary images is sent at once:
		 * the overlay's load passed the vblank that latched it. Its
		 * reference brings the count and time up to that vblank, also
		 * on a pipe whose interrupt went off during the game. */
		fresh = !armed && ps && old_ps && poulsback_display_psb_borrowed(ps) &&
			poulsback_display_psb_borrowed(old_ps) && !drm_crtc_vblank_get(crtc);
		spin_lock_irq(&dev->event_lock);
		if (armed)
			drm_crtc_arm_vblank_event(crtc, new_cs->event);
		else
			drm_crtc_send_vblank_event(crtc, new_cs->event);
		spin_unlock_irq(&dev->event_lock);
		if (fresh)
			drm_crtc_vblank_put(crtc);
		new_cs->event = NULL;
	}
}

static void psb_intel_commit_cleanup(struct drm_atomic_state *state)
{
	drm_atomic_helper_cleanup_planes(state->dev, state);
	drm_atomic_helper_commit_cleanup_done(state);
	drm_atomic_state_put(state);
}

/* The tail and its completion: hw_done, then each store's event armed for
 * its latch, whose release runs the cleanup; else the cleanup now. */
static void psb_intel_commit_finish(struct drm_atomic_state *state,
				    struct poulsback_display_psb_commit *typed)
{
	psb_intel_atomic_commit_tail(state, typed);
	drm_atomic_helper_commit_hw_done(state);
	if (!poulsback_display_psb_commit_arm(typed, state))
		psb_intel_commit_cleanup(state);
	poulsback_display_psb_commit_free(typed);
}

/* A nonblocking commit's work on the display workqueue, which PCI remove
 * drains: its buffers' writers, then the tail. */
struct psb_intel_commit {
	struct work_struct work;
	struct drm_atomic_state *state;
	struct poulsback_display_psb_commit *typed;
};

static void psb_intel_commit_work(struct work_struct *work)
{
	struct psb_intel_commit *c = container_of(work, struct psb_intel_commit, work);
	struct drm_device *dev = c->state->dev;

	drm_atomic_helper_wait_for_fences(dev, c->state, false);
	psb_intel_commit_finish(c->state, c->typed);
	gma_display_put(dev);
	kfree(c);
}

/* Each primary plane whose framebuffer this swap changed, counted on its
 * CRTC under the plane's lock (the scanout readback's witness). */
static void psb_intel_count_swaps(struct drm_atomic_state *state)
{
	struct drm_plane_state *old_ps, *new_ps;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	int i;

	for_each_oldnew_plane_in_state(state, plane, old_ps, new_ps, i)
	{
		if (plane->type != DRM_PLANE_TYPE_PRIMARY || old_ps->fb == new_ps->fb)
			continue;
		drm_for_each_crtc(crtc, state->dev) if (crtc->primary == plane) to_gma_crtc(crtc)
			->primary_swaps++;
	}
}

/* drm_atomic_helper_commit's steps. Every refusal comes
 * before the swap: setup_commit refuses a nonblocking commit while the last
 * one's flip is pending (-EBUSY), the earlier commits' hw_done and flip_done
 * come first, then the typed and gma500 preparation, prepare_planes (a typed
 * buffer's first show maps it) and its writers. A blocking commit waits for
 * them (interruptible) and runs the tail in the caller; a page flip's work
 * waits for them after the ioctl returns. Only the cleanup waits for a latch:
 * the flip's release runs it after that vblank. */
int psb_intel_atomic_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock)
{
	struct psb_intel_commit *work = NULL;
	struct poulsback_display_psb_commit *typed;
	int ret;

	ret = gma_display_get(dev);
	if (ret)
		return ret;
	/* A legacy cursor update in place (drm_atomic_helper_commit's). */
	if (state->async_update) {
		ret = drm_atomic_helper_prepare_planes(dev, state);
		if (ret)
			goto put;
		drm_atomic_helper_async_commit(dev, state);
		drm_atomic_helper_unprepare_planes(dev, state);
		goto put;
	}
	/* Only plane changes run in the work; any other nonblocking commit (an
	 * atomic client's first typed show, mode set or DPMS) runs in the caller,
	 * on the blocking commit's one path. */
	nonblock = nonblock && poulsback_display_psb_commit_async(state);
	ret = drm_atomic_helper_setup_commit(state, nonblock);
	if (ret)
		goto put;
	drm_atomic_helper_wait_for_dependencies(state);
	ret = poulsback_display_psb_commit_prepare(state, nonblock, &typed);
	if (ret)
		goto put;
	ret = drm_atomic_helper_prepare_planes(dev, state);
	if (ret)
		goto free;
	if (nonblock) {
		work = kzalloc(sizeof(*work), GFP_KERNEL);
		ret = work ? 0 : -ENOMEM;
	}
	if (!ret)
		ret = poulsback_display_psb_commit_writers(state, !nonblock);
	/* A blocking commit also waits for every other plane's fence: a
	 * client's IN_FENCE_FD on a legacy framebuffer or a cursor. */
	if (!ret && !nonblock)
		ret = drm_atomic_helper_wait_for_fences(dev, state, true);
	/* The driver's connector properties last before the swap: a property
	 * the hardware refuses (SDVO's command) fails the commit with nothing
	 * swapped, and the tail's mode sets read the stored scaling mode. */
	if (!ret)
		ret = gma_connector_apply(state);
	if (!ret) {
		ret = drm_atomic_helper_swap_state(state, true);
		/* A refusal leaves every store and connector as before. */
		if (ret)
			gma_connector_unapply(state);
	}
	if (ret)
		goto planes;
	psb_intel_count_swaps(state);
	drm_atomic_state_get(state);
	if (!nonblock) {
		psb_intel_commit_finish(state, typed);
		goto put;
	}
	*work = (struct psb_intel_commit){.state = state, .typed = typed};
	INIT_WORK(&work->work, psb_intel_commit_work);
	queue_work(to_drm_psb_private(dev)->poulsback_display_wq, &work->work);
	return 0;
planes:
	kfree(work);
	drm_atomic_helper_unprepare_planes(dev, state);
free:
	poulsback_display_psb_commit_free(typed);
put:
	gma_display_put(dev);
	return ret;
}

/* drm_helper_disable_unused_functions before fbdev's first commit, which
 * the legacy helpers WARN in for an atomic driver: every encoder and pipe
 * off, in its order. */
void psb_intel_disable_unused(struct drm_device *dev)
{
	struct drm_encoder *encoder;
	struct drm_crtc *crtc;

	drm_modeset_lock_all(dev);
	drm_for_each_encoder(encoder, dev)
	{
		const struct drm_encoder_helper_funcs *funcs = encoder->helper_private;

		if (funcs->disable)
			funcs->disable(encoder);
		else if (funcs->dpms)
			funcs->dpms(encoder, DRM_MODE_DPMS_OFF);
		encoder->crtc = NULL;
	}
	drm_for_each_crtc(crtc, dev)
	{
		const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;

		crtc->enabled = false;
		if (funcs->disable)
			funcs->disable(crtc);
		else
			funcs->dpms(crtc, DRM_MODE_DPMS_OFF);
		to_gma_crtc(crtc)->panel_dpms = DRM_MODE_DPMS_OFF;
		to_gma_crtc(crtc)->programmed = false;
	}
	drm_modeset_unlock_all(dev);
}

/* DRM's vblank timestamps from the scanout position
 * (drm_crtc_vblank_helper_get_vblank_timestamp): lines and pixels from the end
 * of vblank, negative inside it, from the pipe's pixel counter as i915 reads
 * this display generation (i915_get_crtc_scanoutpos). In vblank from the
 * start of line vblank_start - 1 (HW-TNC-012: later in it on Tunnel Creek's
 * pipe B), where the vblank count advances (poulsback_display_vblank_count), so
 * a count and its timestamp name the same vblank; i915 shifts by
 * htotal - hsync_start for its own counter. Without this query DRM stamps each
 * vblank at interrupt time, and the interrupt's latency is the stamp's jitter
 * (IGT kms_flip calibrate_ts). Where the pixel counter stands still
 * (scan_lines), the line counter below PIPECONF gives the start of the line:
 * that is exact to a line. The vblank count steps somewhere in line
 * vblank_start - 1 there, which is still shown, so that line is waited out:
 * DRM reads the count again after this query, so no count gets the time of its
 * neighbour, and none that it takes is seen before the vblank has begun. A
 * disabled pipe has only PIPECONF read (HW-DISP-001), as
 * gma_crtc_get_vblank_counter does. */
#define PSB_LAST_LINE_READS 100 /* a microsecond apart; a line takes less than 50 */
bool psb_intel_crtc_get_scanout_position(struct drm_crtc *crtc, bool in_vblank_irq, int *vpos,
					 int *hpos, ktime_t *stime, ktime_t *etime,
					 const struct drm_display_mode *mode)
{
	struct drm_device *dev = crtc->dev;
	int pipe = to_gma_crtc(crtc)->pipe;
	int htotal = mode->crtc_htotal;
	int vtotal, vbl_start, vbl_end;
	unsigned long flags;
	int position = 0;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	const struct psb_offset *map = &p->regmap[pipe];
	bool enabled = false;
	int width = 0, past = 0, tries = 0;
	u32 conf_reg = pipe ? PIPEBCONF : PIPEACONF;

	if (!htotal || !gma_power_begin(dev, false))
		return false;
	spin_lock_irqsave(&p->irqmask_lock, flags);
	if (p->poulsback_sleeping)
		goto unlock;
	enabled = REG_READ(conf_reg) & PIPEACONF_ENABLE;
	if (enabled) {
		for (;;) {
			if (stime)
				*stime = ktime_get();
			if (p->ops->scan_lines)
				position = REG_READ(conf_reg - 8) & 0x1fff;
			else
				position = REG_READ(pipe ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL) &
					   PIPE_PIXEL_MASK;
			if (etime)
				*etime = ktime_get();
			if (!p->ops->scan_lines || position != mode->crtc_vblank_start - 1 ||
			    ++tries == PSB_LAST_LINE_READS)
				break;
			udelay(1);
		}
		width = ((REG_READ(map->htotal) >> 16) & 0x1fff) + 1;
		if (p->ops->scan_lines)
			position *= width;
		if (p->ops->vblank_late & BIT(pipe))
			past = (REG_READ(map->hsync) & 0x1fff) + 1;
	}
unlock:
	spin_unlock_irqrestore(&p->irqmask_lock, flags);
	gma_power_end(dev);
	if (!enabled)
		return false;
	/* The pixel count runs in the pipe's HTOTAL units, which differ from
	 * the mode's where the pipe's clock is not the pixel clock (Oak Trail
	 * HDMI, HW-GMA600-013): lines in those units, hpos in the mode's. */
	vtotal = mode->crtc_vtotal * width;
	vbl_start = (mode->crtc_vblank_start - 1) * width + past;
	vbl_end = mode->crtc_vblank_end * width;
	position = min(position, vtotal - 1);
	if (position >= vbl_start)
		position -= vbl_end;
	else
		position += vtotal - vbl_end;
	*vpos = position / width;
	position -= *vpos * width;
	/* Rounded down, so a position just before the boundary stays negative. */
	*hpos = (position * htotal - (position < 0 ? width - 1 : 0)) / width;
	return true;
}

/* A pipe's primary plane: the formats gma_pipe_set_base programs (an 8-bit
 * palette, 15 and 16 bits, 32 bits with the alpha byte ignored), unscaled
 * over the whole pipe, with the atomic helpers' plane functions; on Poulsbo a
 * typed XRGB8888 image scaled over the whole pipe, which the overlay shows
 * (the scaled primary: any upscale, a downscale below 4.0, HW-OVL-003). XRGB1555
 * comes first, because Tunnel Creek leaves it out: over such a picture its
 * overlay stops taking loads (HW-TNC-016). */
static const u32 psb_intel_primary_formats[] = {
	DRM_FORMAT_XRGB1555, DRM_FORMAT_C8,	  DRM_FORMAT_RGB565,
	DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
};

static int psb_intel_primary_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *new_ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state =
		new_ps->crtc ? drm_atomic_get_new_crtc_state(state, new_ps->crtc) : NULL;
	bool scaled = poulsback_display_psb_borrowed(new_ps);

	if (!crtc_state)
		return 0;
	return drm_atomic_helper_check_plane_state(
		       new_ps, crtc_state, scaled ? 1 : DRM_PLANE_NO_SCALING,
		       scaled ? (4 << 16) - 1 : DRM_PLANE_NO_SCALING, false, true)
		       ?: poulsback_display_psb_plane_check(new_ps);
}

static const struct drm_plane_helper_funcs psb_intel_primary_helper_funcs = {
	.prepare_fb = poulsback_display_psb_prepare_fb,
	.atomic_check = psb_intel_primary_atomic_check,
};

static const struct drm_plane_funcs psb_intel_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_helper_destroy,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* A pipe's cursor plane: one 64x64 ARGB image of a gma500 BO
 * or a typed framebuffer of a SCANOUT BO (a wlroots hardware cursor, copied
 * into the CRTC's cursor memory). The legacy cursor ioctls reach it through
 * the core's universal path, which makes a framebuffer of the handle; an image
 * or a move on a running pipe is an async update that writes the registers at
 * once, and a hide is a blocking commit; a move of a
 * shown cursor skips the atomic state (psb_intel_cursor_update_plane).
 * prepare_fb pins a new gma500 image, cleanup_fb unpins the one it replaced;
 * a typed one needs no pin (its pages are pinned for the BO's life), only its
 * writers once, when it becomes the plane's image. */
static const u32 psb_intel_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

static int psb_intel_cursor_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_framebuffer *fb = ps->fb;

	if (!fb)
		return 0;
	/* 64x64 only; never the position (psb_intel_cursor_update_plane's moves skip it). */
	if (fb->width != PSB_CURSOR_SIZE || fb->height != PSB_CURSOR_SIZE ||
	    ps->crtc_w != PSB_CURSOR_SIZE || ps->crtc_h != PSB_CURSOR_SIZE || ps->src_x ||
	    ps->src_y || ps->src_w != PSB_CURSOR_SIZE << 16 || ps->src_h != PSB_CURSOR_SIZE << 16)
		return -EINVAL;
	/* Every image is copied into the cursor memory. A typed framebuffer's BO,
	 * format and pitch ADDFB2 checked; other poulsback BOs cannot enter stock
	 * cursor casts. */
	if (!to_gma_crtc(ps->crtc)->cursor_pobj)
		return -ENOMEM;
	if (poulsback_framebuffer_is_object(fb))
		return 0;
	if (poulsback_bo_is_object(fb->obj[0]))
		return -EOPNOTSUPP;
	/* Stolen memory has no pages to copy: the console's object, whose
	 * handle GETFB gives the DRM master. */
	if (to_psb_gem_object(fb->obj[0])->stolen)
		return -EINVAL;
	/* gma_cursor_update copies a gma500 BO's pages from its first byte, packed:
	 * a padded pitch or a plane offset, which ADDFB2 admits, would show
	 * other pixels. */
	if (fb->pitches[0] != PSB_CURSOR_SIZE * 4 || fb->offsets[0])
		return -EINVAL;
	if (fb->obj[0]->size < PSB_CURSOR_SIZE * PSB_CURSOR_SIZE * 4)
		return -ENOMEM;
	return 0;
}

/* A typed image's writers (its BO's WRITE fences) only when it becomes the
 * plane's: the same framebuffer comes back in every commit, and none waits
 * for it again (poulsback_display_psb_commit_writers shows a failed one).
 * A gma500 image is pinned per state: cleanup_fb unpins the state it is
 * given, whatever the plane shows by then (a flip's cleanup runs after its
 * vblank, when a later commit may have swapped the old image back). */
static int psb_intel_cursor_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	if (!ps->fb)
		return 0;
	if (!poulsback_framebuffer_is_object(ps->fb))
		return psb_gem_pin(to_psb_gem_object(ps->fb->obj[0]));
	if (ps->fb == plane->state->fb)
		return 0;
	return drm_gem_plane_helper_prepare_fb(plane, ps);
}

/* No pipe fetches the image itself, only its copy (gma_cursor_load). */
static void psb_intel_cursor_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	if (ps->fb && !poulsback_framebuffer_is_object(ps->fb))
		psb_gem_unpin(to_psb_gem_object(ps->fb->obj[0]));
}

/* The async update waits for nothing: a typed image whose writers still run
 * takes the blocking commit, which waits for them. Only legacy SetCursor
 * takes this path, and its fences are tested here, not at the copy: a render
 * the client queues into the image in between is copied mid-render and shown
 * until its next image (wlroots' cursor swapchain never redraws a submitted
 * buffer; the DDX's cursors are gma500 BOs). */
static int psb_intel_cursor_async_check(struct drm_plane *plane,
					struct drm_atomic_state *state POULSBACK_ASYNC_CHECK_FLIP)
{
	const struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_framebuffer *fb = ps->fb;

	/* Only the primary plane flips off the vblank. */
	if (poulsback_async_check_flip(flip))
		return -EINVAL;
	/* A held owner's pipe, or one that is off, also after a refused mode:
	 * the blocking commit, which writes it nothing. */
	if (!fb || !ps->crtc || !ps->crtc->state->active || to_gma_crtc(ps->crtc)->mode_failed ||
	    poulsback_display_psb_pipe_held(ps->crtc))
		return -EINVAL;
	if (poulsback_framebuffer_is_object(fb) &&
	    !dma_resv_test_signaled(fb->obj[0]->resv, DMA_RESV_USAGE_WRITE))
		return -EBUSY;
	return 0;
}

/* In place, as drm_atomic_helper_async_commit expects: the new position and
 * image in the plane's state, the replaced image in the new state, which the
 * helper then unpins. */
static void psb_intel_cursor_async_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *new_ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *ps = plane->state;
	struct drm_framebuffer *old_fb = ps->fb;
	bool moved = ps->crtc_x != new_ps->crtc_x || ps->crtc_y != new_ps->crtc_y;

	ps->crtc_x = new_ps->crtc_x;
	ps->crtc_y = new_ps->crtc_y;
	ps->crtc_w = new_ps->crtc_w;
	ps->crtc_h = new_ps->crtc_h;
	ps->src_x = new_ps->src_x;
	ps->src_y = new_ps->src_y;
	ps->src_w = new_ps->src_w;
	ps->src_h = new_ps->src_h;
	swap(ps->fb, new_ps->fb);
	/* The pipe held since async_check: no write. A flip's worker whose
	 * store fails between this read and the write below is not excluded
	 * (waiting for it would stall every cursor update behind a flip). */
	if (!poulsback_display_psb_pipe_held(new_ps->crtc))
		gma_cursor_update(new_ps->crtc, old_fb, ps, moved);
}

static const struct drm_plane_helper_funcs psb_intel_cursor_helper_funcs = {
	.prepare_fb = psb_intel_cursor_prepare_fb,
	.cleanup_fb = psb_intel_cursor_cleanup_fb,
	.atomic_check = psb_intel_cursor_atomic_check,
	.atomic_async_check = psb_intel_cursor_async_check,
	.atomic_async_update = psb_intel_cursor_async_update,
};

static bool psb_intel_cursor_done(struct drm_crtc_commit *commit)
{
	return !commit || try_wait_for_completion(&commit->hw_done);
}

static bool psb_intel_cursor_held(struct drm_modeset_lock *lock,
				  struct drm_modeset_acquire_ctx *ctx)
{
	return ctx && READ_ONCE(lock->mutex.ctx) == &ctx->ww_ctx;
}

/* A move of a shown cursor without an atomic state (as i915's
 * intel_legacy_cursor_update): the async update's writes,
 * taken only where that update would be taken. The same image, CRTC, size and
 * source (the core's __setplane_check ran; the cursor check passed for them);
 * an active pipe; the plane's and the CRTC's last commits at hw_done (no flip
 * worker is in psb_intel_cursors(); the locks keep blocking commits out), both
 * locks held by this request's context. An async update never swaps the
 * CRTC's state, so hw_done, not its mode-set flags, says no mode set is
 * pending. A held owner's pipe (poulsback_display_psb_pipe_held), or one that is
 * off, takes the blocking commit, which writes it nothing.
 * Anything else is the atomic helper's update. */
static int psb_intel_cursor_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
					 struct drm_framebuffer *fb, int crtc_x, int crtc_y,
					 unsigned int crtc_w, unsigned int crtc_h, u32 src_x,
					 u32 src_y, u32 src_w, u32 src_h,
					 struct drm_modeset_acquire_ctx *ctx)
{
	struct drm_plane_state *ps = plane->state;
	bool moved;
	int ret;

	if (!psb_intel_cursor_held(&plane->mutex, ctx) ||
	    !psb_intel_cursor_held(&crtc->mutex, ctx) || !fb || fb != ps->fb || crtc != ps->crtc ||
	    crtc_w != ps->crtc_w || crtc_h != ps->crtc_h || src_x != ps->src_x ||
	    src_y != ps->src_y || src_w != ps->src_w || src_h != ps->src_h ||
	    !crtc->state->active || !psb_intel_cursor_done(ps->commit) ||
	    !psb_intel_cursor_done(crtc->state->commit) || to_gma_crtc(crtc)->mode_failed ||
	    poulsback_display_psb_pipe_held(crtc))
		return drm_atomic_helper_update_plane(plane, crtc, fb, crtc_x, crtc_y, crtc_w,
						      crtc_h, src_x, src_y, src_w, src_h, ctx);
	ret = gma_display_get(crtc->dev);
	if (ret)
		return ret;
	moved = ps->crtc_x != crtc_x || ps->crtc_y != crtc_y;
	ps->crtc_x = crtc_x;
	ps->crtc_y = crtc_y;
	gma_cursor_update(crtc, fb, ps, moved);
	gma_display_put(crtc->dev);
	return 0;
}

static const struct drm_plane_funcs psb_intel_cursor_plane_funcs = {
	.update_plane = psb_intel_cursor_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_helper_destroy,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

void psb_intel_plane_free(struct drm_plane *plane)
{
	drm_plane_cleanup(plane);
	kfree(plane);
}

static struct drm_plane *psb_intel_plane_create(struct drm_device *dev, enum drm_plane_type type,
						const struct drm_plane_funcs *funcs,
						const struct drm_plane_helper_funcs *helper,
						const u32 *formats, unsigned int count)
{
	struct drm_plane *plane = kzalloc(sizeof(*plane), GFP_KERNEL);

	if (!plane ||
	    drm_universal_plane_init(dev, plane, 0, funcs, formats, count, NULL, type, NULL)) {
		kfree(plane);
		return NULL;
	}
	drm_plane_helper_add(plane, helper);
	return plane;
}

/* The planes that a pipe's CRTC is made with; psb_intel_plane_free ends each. */
int psb_intel_planes_create(struct drm_device *dev, int pipe, struct drm_plane **primary_out,
			    struct drm_plane **cursor_out)
{
	/* The first format is XRGB1555. */
	const unsigned int skip = to_drm_psb_private(dev)->ops->no_xrgb1555 ? 1 : 0;
	struct drm_plane *primary, *cursor;

	primary = psb_intel_plane_create(dev, DRM_PLANE_TYPE_PRIMARY, &psb_intel_plane_funcs,
					 &psb_intel_primary_helper_funcs,
					 psb_intel_primary_formats + skip,
					 ARRAY_SIZE(psb_intel_primary_formats) - skip);
	if (!primary)
		return -ENOMEM;
	/* The primary plane ignores ARGB8888's alpha. It is the lowest one, over
	 * black, so pre-multiplied blending, which clients expect of every plane,
	 * gives the same pixels. */
	if (poulsback_plane_blend_modes(primary, BIT(DRM_MODE_BLEND_PIXEL_NONE) |
							 BIT(DRM_MODE_BLEND_PREMULTI)) ||
	    poulsback_display_psb_plane_init(primary, pipe))
		goto err_primary;
	cursor = psb_intel_plane_create(dev, DRM_PLANE_TYPE_CURSOR, &psb_intel_cursor_plane_funcs,
					&psb_intel_cursor_helper_funcs, psb_intel_cursor_formats,
					ARRAY_SIZE(psb_intel_cursor_formats));
	if (!cursor)
		goto err_primary;
	/* The cursor stacks topmost: primary 0, the overlay 1, the cursor 2 (the
	 * core wants a zpos on every plane or none, drm_plane_register_all). */
	if (drm_plane_create_zpos_immutable_property(cursor, 2) ||
	    poulsback_plane_blend_modes(cursor, BIT(DRM_MODE_BLEND_PREMULTI)))
		goto err_cursor;
	*primary_out = primary;
	*cursor_out = cursor;
	return 0;
err_cursor:
	psb_intel_plane_free(cursor);
err_primary:
	psb_intel_plane_free(primary);
	return -ENOMEM;
}
