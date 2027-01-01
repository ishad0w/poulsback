// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2006-2011 Intel Corporation
 *
 * Authors:
 *	Eric Anholt <eric@anholt.net>
 */

#include <linux/delay.h>
#include <linux/iopoll.h>

#include <drm/drm_crtc.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>

#include "cdv_device.h"
#include "gma_display.h"
#include "poulsback_atomic.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* Single-channel LVDS from 96 or 100 MHz: its one P2 is 14. */
static const struct gma_limit_t cdv_intel_limits_lvds = {
	.dot = {.min = 20000, .max = 115500},
	.vco = {.min = 1800000, .max = 3600000},
	.n = {.min = 2, .max = 6},
	.m = {.min = 60, .max = 160},
	.m1 = {.min = 0, .max = 0},
	.m2 = {.min = 58, .max = 158},
	.p = {.min = 28, .max = 140},
	.p1 = {.min = 2, .max = 10},
	.p2 = {.dot_limit = 200000, .p2_slow = 14, .p2_fast = 14},
	.find_pll = gma_find_best_pll,
};

static const struct gma_limit_t cdv_intel_limits_dac_hdmi_27 = {
	.dot = {.min = 20000, .max = 400000},
	.vco = {.min = 1809000, .max = 3564000},
	.n = {.min = 1, .max = 1},
	.m = {.min = 67, .max = 132},
	.m1 = {.min = 0, .max = 0},
	.m2 = {.min = 65, .max = 130},
	.p = {.min = 5, .max = 90},
	.p1 = {.min = 1, .max = 9},
	.p2 = {.dot_limit = 225000, .p2_slow = 10, .p2_fast = 5},
	.find_pll = gma_find_best_pll,
};

static const struct gma_limit_t cdv_intel_limits_dac_hdmi_96 = {
	.dot = {.min = 20000, .max = 400000},
	.vco = {.min = 1800000, .max = 3600000},
	.n = {.min = 2, .max = 6},
	.m = {.min = 60, .max = 160},
	.m1 = {.min = 0, .max = 0},
	.m2 = {.min = 58, .max = 158},
	.p = {.min = 5, .max = 100},
	.p1 = {.min = 1, .max = 10},
	.p2 = {.dot_limit = 225000, .p2_slow = 10, .p2_fast = 5},
	.find_pll = gma_find_best_pll,
};

static int cdv_sb_idle(struct drm_device *dev)
{
	u32 pckt;
	int ret = read_poll_timeout(REGISTER_READ, pckt, !(pckt & SB_BUSY), 10, 1000000, false, dev,
				    SB_PCKT);

	if (ret)
		drm_err(dev, "display sideband busy (0x%08x)\n", pckt);
	return ret;
}

static int cdv_sb_read(struct drm_device *dev, u32 reg, u32 *val)
{
	int ret = cdv_sb_idle(dev);

	if (ret)
		return ret;
	REG_WRITE(SB_ADDR, reg);
	REG_WRITE(SB_PCKT, SET_FIELD(SB_OPCODE_READ, SB_OPCODE) | SET_FIELD(SB_DEST_DPLL, SB_DEST) |
			   SET_FIELD(0xf, SB_BYTE_ENABLE));
	ret = cdv_sb_idle(dev);
	if (!ret)
		*val = REG_READ(SB_DATA);
	return ret;
}

static int cdv_sb_write(struct drm_device *dev, u32 reg, u32 val)
{
	int ret = cdv_sb_idle(dev);

	if (ret)
		return ret;
	REG_WRITE(SB_ADDR, reg);
	REG_WRITE(SB_DATA, val);
	REG_WRITE(SB_PCKT, SET_FIELD(SB_OPCODE_WRITE, SB_OPCODE) | SET_FIELD(SB_DEST_DPLL, SB_DEST) |
			   SET_FIELD(0xf, SB_BYTE_ENABLE));
	return cdv_sb_idle(dev);
}

/* We don't know what the other fields of these regs are, so leave them in place. */
static int cdv_sb_rmw(struct drm_device *dev, u32 reg, u32 clear, u32 set)
{
	u32 val;

	return cdv_sb_read(dev, reg, &val) ?: cdv_sb_write(dev, reg, (val & ~clear) | set);
}

/* The VCO's band: its tuning and selection fields */
static u32 cdv_vco_band(int vco)
{
	if (vco < 2250000)
		return 2 << SB_N_CB_TUNE_SHIFT | 0 << SB_N_VCO_SEL_SHIFT;
	if (vco < 2750000)
		return 1 << SB_N_CB_TUNE_SHIFT | 1 << SB_N_VCO_SEL_SHIFT;
	if (vco < 3300000)
		return 0 << SB_N_CB_TUNE_SHIFT | 2U << SB_N_VCO_SEL_SHIFT;
	return 0 << SB_N_CB_TUNE_SHIFT | 3U << SB_N_VCO_SEL_SHIFT;
}

/* Unlike most Intel display engines, on Cedarview the DPLL registers
 * are behind this sideband bus.  They must be programmed while the
 * DPLL reference clock is on in the DPLL control register, but before
 * the DPLL is enabled in the DPLL control register.
 */
static int cdv_dpll_set_clock(struct drm_device *dev, int pipe, const struct gma_clock_t *clock,
			      u32 ddi_select)
{
	static const u32 lanes[2][2] = { { PSB_LANE0, PSB_LANE1 }, { PSB_LANE2, PSB_LANE3 } };
	u32 p2 = clock->p2 == 5 ? SB_P2_5 : clock->p2 == 10 ? SB_P2_10 : SB_P2_14;
	int i, ret;

	/* Reset the DPIO configuration register.  The BIOS does this at every
	 * mode set.
	 */
	REG_WRITE(DPIO_CFG, 0);
	REG_READ(DPIO_CFG);
	REG_WRITE(DPIO_CFG, DPIO_MODE_SELECT_0 | DPIO_CMN_RESET_N);

	REG_WRITE(pipe ? DPLL_B : DPLL_A, DPLL_SYNCLOCK_ENABLE | DPLL_VGA_MODE_DIS);
	udelay(100);

	/* Follow the BIOS and write the REF/SFR Register. Hardcoded value */
	ret = cdv_sb_write(dev, SB_REF_SFR(pipe), 0x68A701);
	/* Each pipe on its own DPLL */
	if (!ret)
		ret = cdv_sb_rmw(dev, pipe ? SB_REF_DPLLB : SB_REF_DPLLA, REF_CLK_MASK,
				 REF_CLK_DPLL);
	if (!ret)
		ret = cdv_sb_rmw(dev, SB_M(pipe), SB_M_DIVIDER_MASK,
				 (u32)clock->m2 << SB_M_DIVIDER_SHIFT);
	/* Follow the BIOS to program the N_DIVIDER REG */
	if (!ret)
		ret = cdv_sb_rmw(dev, SB_N_VCO(pipe), 0xffff0000,
				 0x107 | clock->n << SB_N_DIVIDER_SHIFT | cdv_vco_band(clock->vco));
	if (!ret)
		ret = cdv_sb_rmw(dev, SB_P(pipe), SB_P2_DIVIDER_MASK | SB_P1_DIVIDER_MASK,
				 SET_FIELD(clock->p1, SB_P1_DIVIDER) | SET_FIELD(p2, SB_P2_DIVIDER));
	/* An HDMI port's lanes can stay dead on a cold machine with the reference
	 * they start with: they take the alternate one, and its amplifier is off. */
	if (!ret && ddi_select)
		ret = cdv_sb_write(dev, SB_ALT_REF(pipe), 0x14100300) ?:
		      cdv_sb_write(dev, SB_REF_AMP(pipe), 0x1ffb0010) ?:
		      cdv_sb_write(dev, SB_ALT_REF(pipe), 0x10100300);
	/* An HDMI port's lanes take the pipe's clock. */
	for (i = 0; !ret && ddi_select && i < 2; i++)
		ret = cdv_sb_rmw(dev, lanes[(ddi_select & DDI_MASK) != DDI0_SELECT][i],
				 LANE_PLL_MASK, LANE_PLL_ENABLE | LANE_PLL_PIPE(pipe));
	return ret;
}

/* Pipe B drives the panel, pipe A the DAC and the HDMI ports (cdv_chip_ops). */
static const struct gma_limit_t *cdv_intel_limit(struct drm_crtc *crtc, int refclk)
{
	if (to_gma_crtc(crtc)->pipe == 1)
		return &cdv_intel_limits_lvds;
	return refclk == 27000 ? &cdv_intel_limits_dac_hdmi_27 : &cdv_intel_limits_dac_hdmi_96;
}

/* m1 is reserved as 0 in CDV, n is a ring counter */
static void cdv_intel_clock(int refclk, struct gma_clock_t *clock)
{
	clock->m = clock->m2 + 2;
	clock->p = clock->p1 * clock->p2;
	clock->vco = (refclk * clock->m) / clock->n;
	clock->dot = clock->vco / clock->p;
}

/* The low-end SKU's reference is 96 MHz, the high-end one's 27 MHz; a panel may
 * take the VBT's spread-spectrum clock. gma_find_best_pll takes the nearest
 * clock however far it is, so a target outside the limits is refused here. */
static bool cdv_intel_find_pll(struct drm_crtc *crtc, int target, struct gma_clock_t *clock)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(crtc->dev);
	int refclk = dev_priv->dplla_96mhz ? 96000 : 27000;
	const struct gma_limit_t *limit;

	if (to_gma_crtc(crtc)->pipe == 1 && dev_priv->lvds_use_ssc)
		refclk = dev_priv->lvds_ssc_freq * 1000;
	limit = to_gma_crtc(crtc)->clock_funcs->limit(crtc, refclk);
	return target >= limit->dot.min && target <= limit->dot.max &&
	       limit->find_pll(limit, crtc, target, refclk, clock);
}

/* In the commit's check: a clock the PLL cannot make is refused there. */
static bool cdv_intel_crtc_mode_fixup(struct drm_crtc *crtc, const struct drm_display_mode *mode,
				      struct drm_display_mode *adjusted_mode)
{
	struct gma_clock_t clock;

	return cdv_intel_find_pll(crtc, adjusted_mode->clock, &clock);
}

/* The FIFO's split and watermarks. Self-refresh stays off (cdv_firmware_off). */
void cdv_update_wm(struct drm_device *dev, struct drm_crtc *crtc)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	bool a = to_gma_crtc(dev_priv->pipe_to_crtc_mapping[0])->active;
	bool b = to_gma_crtc(dev_priv->pipe_to_crtc_mapping[1])->active;
	u32 fw;

	/* One split for one pipe and for two. The firmware's may leave a pipe
	 * that it did not light without lines. */
	REG_WRITE(DSPARB, 0x3f3e);

	/* Is only one pipe enabled? */
	if (a != b) {
		fw = REG_READ(DSPFW1);
		fw &= ~(DSP_FIFO_SR_WM_MASK | CURSOR_B_FIFO_WM_MASK);
		fw |= 0x7e << DSP_FIFO_SR_WM_SHIFT | 0x4 << CURSOR_B_FIFO_WM_SHIFT;
		REG_WRITE(DSPFW1, fw);

		fw = REG_READ(DSPFW2);
		fw &= ~(CURSOR_A_FIFO_WM_MASK | DSP_PLANE_C_FIFO_WM_MASK);
		fw |= 0x6 << CURSOR_A_FIFO_WM_SHIFT | 0x8 << DSP_PLANE_C_FIFO_WM_SHIFT;
		REG_WRITE(DSPFW2, fw);

		REG_WRITE(DSPFW3, 0x36000000);
		/* ignore FW4 */
		REG_WRITE(CDV_DSPFW5, b ? 0x00040330 : 0x03040304);
		REG_WRITE(CDV_DSPFW6, 0x10);
	} else {
		/* HW team suggested values... */
		REG_WRITE(DSPFW1, 0x3f880808);
		REG_WRITE(DSPFW2, 0x0b020202);
		REG_WRITE(DSPFW3, 0x24000000);
		REG_WRITE(CDV_DSPFW4, 0x08030202);
		REG_WRITE(CDV_DSPFW5, 0x01010101);
		REG_WRITE(CDV_DSPFW6, 0x1d0);
	}
	gma_wait_for_vblank(dev);
}

/* The PLL, the timings, then the pipe. On a failure the pipe and its PLL are off,
 * but for the LAST try of a pipe whose PLL is locked: then its state bit alone is
 * missing, and a picture is likelier with the pipe on. */
static int cdv_intel_pipe_start(struct drm_device *dev, const struct psb_offset *map, u32 pipeconf,
				bool last,
				const struct drm_display_mode *mode,
				const struct drm_display_mode *adjusted_mode)
{
	u32 val, dpll;
	int ret;

	REG_WRITE(map->dpll, (REG_READ(map->dpll) & ~DPLL_LOCK) | DPLL_VCO_ENABLE);
	REG_READ(map->dpll);
	/* Wait for the clocks to stabilize. */
	udelay(150); /* 42 usec w/o calibration, 110 with.  rounded up. */
	ret = read_poll_timeout(REGISTER_READ, val, val & DPLL_LOCK, 20, 2000, false, dev, map->dpll);
	if (!ret) {
		REG_WRITE(map->dpll_md, 0); /* no pixel multiplier: no SDVO */
		gma_pipe_timings(dev, map, mode, adjusted_mode);
		REG_WRITE(map->conf, pipeconf);
		ret = read_poll_timeout(REGISTER_READ, val, val & PIPEACONF_PIPE_STATE, 250, 60000,
					false, dev, map->conf);
		if (ret && last) {
			drm_warn(dev, "pipe left on without its state bit: DPLL 0x%08x, PIPECONF 0x%08x\n",
				 REG_READ(map->dpll), val);
			return 0;
		}
	}
	if (ret) {
		dpll = REG_READ(map->dpll);
		val = REG_READ(map->conf);
		drm_warn(dev, "pipe did not start: DPLL 0x%08x, PIPECONF 0x%08x\n", dpll, val);
		REG_WRITE(map->conf, pipeconf & ~PIPEACONF_ENABLE);
		REG_READ(map->conf);
		gma_wait_for_vblank(dev);
		REG_WRITE(map->dpll, DPLL_SYNCLOCK_ENABLE | DPLL_VGA_MODE_DIS);
		REG_READ(map->dpll);
		udelay(150);
	}
	return ret;
}

static int cdv_intel_crtc_mode_set(struct drm_crtc *crtc,
				   struct drm_display_mode *mode,
				   struct drm_display_mode *adjusted_mode,
				   int x, int y,
				   struct drm_framebuffer *old_fb)
{
	struct drm_device *dev = crtc->dev;
	u32 pipe = to_gma_crtc(crtc)->pipe;
	const struct psb_offset *map = &to_drm_psb_private(dev)->regmap[pipe];
	bool is_lvds = pipe == 1;
	u32 pipeconf, dspcntr, val, ddi_select = 0;
	struct drm_encoder *encoder;
	struct gma_clock_t clock;
	int ret;

	drm_for_each_encoder_mask(encoder, dev, crtc->state->encoder_mask)
		ddi_select |= to_gma_encoder(encoder)->ddi_select;
	if (!cdv_intel_find_pll(crtc, adjusted_mode->clock, &clock)) {
		drm_err(dev, "no PLL setting for %d kHz\n", adjusted_mode->clock);
		return -EINVAL;
	}
	drm_dbg_kms(dev, "pipe %u: %d kHz from VCO %d, n %d, m2 %d, p1 %d, p2 %d\n", pipe,
		    adjusted_mode->clock, clock.vco, clock.n, clock.m2, clock.p1, clock.p2);

	/* No DisplayPort clock ratio. */
	REG_WRITE(PIPE_GMCH_DATA_M(pipe), 0);
	REG_WRITE(PIPE_GMCH_DATA_N(pipe), 0);
	REG_WRITE(PIPE_DP_LINK_M(pipe), 0);
	REG_WRITE(PIPE_DP_LINK_N(pipe), 0);

	pipeconf = REG_READ(map->conf) & ~PIPE_BPC_MASK;
	/* the BPC will be 6 if it is 18-bit LVDS panel */
	if (is_lvds && (REG_READ(LVDS) & LVDS_A3_POWER_MASK) != LVDS_A3_POWER_UP)
		pipeconf |= PIPE_6BPC;
	else
		pipeconf |= PIPE_8BPC;
	pipeconf |= PIPEACONF_ENABLE;

	REG_WRITE(map->dpll, DPLL_VGA_MODE_DIS | DPLL_SYNCLOCK_ENABLE);
	REG_READ(map->dpll);
	ret = cdv_dpll_set_clock(dev, pipe, &clock, ddi_select);
	if (ret)
		goto failed;
	udelay(150);

	if (is_lvds) {
		/* The LVDS pin pair needs to be on before the DPLLs are enabled.
		 * This is an exception to the general rule that mode_set doesn't turn
		 * things on. The panel is single channel.
		 */
		val = REG_READ(LVDS);
		val |= LVDS_PORT_EN | LVDS_A0A2_CLKA_POWER_UP | LVDS_PIPEB_SELECT;
		val &= ~(LVDS_B0B3_POWER_UP | LVDS_CLKB_POWER_UP);
		/* Center's border lies between the picture and the blank. The bit
		 * stays set afterwards: without a border it has nothing to send. */
		if (adjusted_mode->crtc_hblank_start != adjusted_mode->crtc_hdisplay ||
		    adjusted_mode->crtc_vblank_start != adjusted_mode->crtc_vdisplay)
			val |= LVDS_BORDER_EN;
		/* The port dithers 24 bits to an 18-bit panel, not the fitter. */
		if (pipeconf & PIPE_6BPC)
			val |= MRST_PANEL_8TO6_DITHER_ENABLE;
		REG_WRITE(LVDS, val);
		REG_READ(LVDS);
	} else {
		/* Disable the panel fitter if it was on our pipe */
		val = REG_READ(PFIT_CONTROL);
		if ((val & PFIT_ENABLE) && ((val >> PFIT_PIPE_SHIFT) & 3) == pipe)
			REG_WRITE(PFIT_CONTROL, 0);
	}

	ret = cdv_intel_pipe_start(dev, map, pipeconf, false, mode, adjusted_mode);
	if (ret)
		ret = cdv_intel_pipe_start(dev, map, pipeconf, true, mode, adjusted_mode);
	if (ret) {
		ret = -EIO;
		goto failed;
	}
	gma_wait_for_vblank(dev);

	dspcntr = DISPPLANE_GAMMA_ENABLE | (pipe ? DISPPLANE_SEL_PIPE_B : DISPPLANE_SEL_PIPE_A);
	if (gma_crtc_plane_shown(crtc))
		dspcntr |= DISPLAY_PLANE_ENABLE;
	REG_WRITE(map->cntr, dspcntr);
	/* Flush the plane changes */
	gma_pipe_set_base(crtc, x, y, old_fb);
	gma_wait_for_vblank(dev);
	return 0;
failed:
	drm_err(dev, "pipe %u failed: %d kHz from VCO %d, n %d, m2 %d, p1 %d, p2 %d\n", pipe,
		adjusted_mode->clock, clock.vco, clock.n, clock.m2, clock.p1, clock.p2);
	return ret;
}

/* Every DPMS on is a mode set, which checks the lock and the pipe's start. */
static void cdv_intel_crtc_dpms(struct drm_crtc *crtc, int mode)
{
	gma_crtc_dpms(crtc, mode);
	if (mode == DRM_MODE_DPMS_OFF)
		to_gma_crtc(crtc)->programmed = false;
}

/* What the firmware left on the panel's pipe, before the first mode set: its
 * dividers and timings tell which reference clock it used. */
void cdv_lit_panel_report(struct drm_device *dev)
{
	const struct psb_offset *map = &to_drm_psb_private(dev)->regmap[1];
	u32 m, n, p, h, v, conf;

	if (cdv_sb_read(dev, SB_M(1), &m) || cdv_sb_read(dev, SB_N_VCO(1), &n) ||
	    cdv_sb_read(dev, SB_P(1), &p))
		return;
	h = REG_READ(map->htotal);
	v = REG_READ(map->vtotal);
	conf = REG_READ(map->conf);
	drm_info(dev, "firmware's panel: HTOTAL 0x%08x, VTOTAL 0x%08x, PIPECONF 0x%08x, PLL m 0x%08x, n 0x%08x, p 0x%08x\n",
		 h, v, conf, m, n, p);
}

/* The timings are the panel's own even when the firmware scales. The PLL's
 * dividers lie behind the sideband, over a reference the firmware chose: the
 * clock is 60 Hz of these timings instead, as laptop panels run. */
struct drm_display_mode *cdv_lit_panel_mode(struct drm_device *dev, struct drm_crtc *crtc)
{
	const struct psb_offset *map =
		&to_drm_psb_private(dev)->regmap[to_gma_crtc(crtc)->pipe];
	u32 h = REG_READ(map->htotal), hsync = REG_READ(map->hsync);
	u32 v = REG_READ(map->vtotal), vsync = REG_READ(map->vsync);
	u32 conf = REG_READ(map->conf);
	struct drm_display_mode *mode = drm_mode_create(dev);

	if (!mode)
		return NULL;
	mode->hdisplay = (h & 0xffff) + 1;
	mode->htotal = (h >> 16) + 1;
	mode->hsync_start = (hsync & 0xffff) + 1;
	mode->hsync_end = (hsync >> 16) + 1;
	mode->vdisplay = (v & 0xffff) + 1;
	mode->vtotal = (v >> 16) + 1;
	mode->vsync_start = (vsync & 0xffff) + 1;
	mode->vsync_end = (vsync >> 16) + 1;
	mode->clock = DIV_ROUND_CLOSEST(mode->htotal * mode->vtotal * 60, 1000);
	if (!(conf & PIPEACONF_ENABLE) || mode->hsync_start < mode->hdisplay ||
	    mode->hsync_end <= mode->hsync_start || mode->htotal < mode->hsync_end ||
	    mode->vsync_start < mode->vdisplay || mode->vsync_end <= mode->vsync_start ||
	    mode->vtotal < mode->vsync_end || mode->clock < cdv_intel_limits_lvds.dot.min ||
	    mode->clock > cdv_intel_limits_lvds.dot.max) {
		drm_info(dev, "no panel mode in PIPECONF 0x%08x, HTOTAL 0x%08x, VTOTAL 0x%08x\n",
			 conf, h, v);
		drm_mode_destroy(dev, mode);
		return NULL;
	}
	drm_mode_set_name(mode);
	drm_mode_set_crtcinfo(mode, 0);
	drm_info(dev, "panel mode from the firmware: %dx%d, taken as 60 Hz\n",
		 mode->hdisplay, mode->vdisplay);
	return mode;
}

const struct drm_crtc_helper_funcs cdv_intel_helper_funcs = {
	.dpms = cdv_intel_crtc_dpms,
	.mode_fixup = cdv_intel_crtc_mode_fixup,
	.mode_set = cdv_intel_crtc_mode_set,
	.mode_set_base = gma_pipe_set_base,
	.prepare = gma_crtc_prepare,
	.commit = gma_crtc_commit,
	.disable = gma_crtc_disable,
	.get_scanout_position = psb_intel_crtc_get_scanout_position,
};

const struct gma_clock_funcs cdv_clock_funcs = {
	.clock = cdv_intel_clock,
	.limit = cdv_intel_limit,
	.pll_is_valid = gma_pll_is_valid,
};
