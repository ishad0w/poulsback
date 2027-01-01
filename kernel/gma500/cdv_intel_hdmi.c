/*
 * Copyright © 2006-2011 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *	jim liu <jim.liu@intel.com>
 */

#include <linux/hdmi.h>
#include <linux/iopoll.h>
#include <linux/slab.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>

#include "cdv_device.h"
#include "poulsback_connector.h"
#include "poulsback_hdmi_mode.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

/* hdmi control bits */
#define HDMI_ENCODING_TMDS		(2 << 10)
#define HDMI_NULL_PACKETS_DURING_VSYNC	(1 << 9)
/* 16-235 in place of 0-255. On SDVOC the bit may do nothing. */
#define HDMI_COLOR_RANGE_LIMITED	(1 << 8)
#define HDMI_AUDIO_ENABLE		(1 << 6)
#define HDMI_VSYNC_ACTIVE_HIGH		(1 << 4)
#define HDMI_HSYNC_ACTIVE_HIGH		(1 << 3)
/* hdmi-b control bits */
#define HDMIB_PIPE_B_SELECT		(1 << 30)

/* The unit that sends the InfoFrames in the vertical blank: one for both ports. */
#define CDV_DIP_CTL		0x61170
#define CDV_DIP_ENABLE		(1U << 31)
#define CDV_DIP_PORT_MASK	(3 << 29)	/* changes only while the unit is off */
#define CDV_DIP_PORT_B		(1 << 29)
#define CDV_DIP_PORT_C		(2 << 29)
#define CDV_DIP_SENDING		(1 << 28)	/* the buffer that CDV_DIP_BUFFER names */
#define CDV_DIP_SEND(buffer)	(1 << (21 + (buffer)))
#define CDV_DIP_BUFFER(buffer)	((buffer) << 19)
#define CDV_DIP_EVERY_VSYNC	(1 << 16)
#define CDV_DIP_DATA		0x61178		/* a word a write; the unit counts on */
#define CDV_DIP_AVI		0
#define CDV_DIP_SPD		3

struct cdv_infoframe {
	u32 buffer;
	bool valid;
	u32 words[POULSBACK_HDMI_DIP_DWORDS];
};

struct cdv_hdmi {
	u32 reg;	/* SDVOB or SDVOC: HDMI ports on Cedarview */
	/* The sink's EDID at the last detect: HDMI and not DVI, and HDMI with sound. */
	bool sink, audio;
	struct drm_connector *connector;	/* of that detect */
	struct cdv_infoframe frames[2];		/* of the last mode set; none valid for DVI */
	int max_clock;	/* kHz: the port's, or what the display clock allows */
};

/* The range of colours in MODE, for the port's word and the AVI InfoFrame alike: full, unless an
 * HDMI sink takes the mode for the limited one and its EDID does not let us tell it otherwise. */
static enum hdmi_quantization_range cdv_hdmi_range(const struct cdv_hdmi *hdmi,
						   const struct drm_display_mode *mode)
{
	if (!hdmi->sink || hdmi->connector->display_info.rgb_quant_range_selectable)
		return HDMI_QUANTIZATION_RANGE_FULL;
	return drm_default_rgb_quant_range(mode);
}

/* The InfoFrames for MODE, sent in RANGE. */
static void cdv_hdmi_build_infoframes(struct cdv_hdmi *hdmi, const struct drm_display_mode *mode,
				      enum hdmi_quantization_range range)
{
	struct cdv_infoframe *avi = &hdmi->frames[0], *spd = &hdmi->frames[1];
	union hdmi_infoframe frame;
	u8 buf[HDMI_INFOFRAME_SIZE(SPD)];	/* the longer of the two */
	ssize_t len;

	BUILD_BUG_ON(HDMI_INFOFRAME_SIZE(AVI) > sizeof(buf));
	avi->buffer = CDV_DIP_AVI;
	spd->buffer = CDV_DIP_SPD;
	avi->valid = false;
	spd->valid = false;
	if (!hdmi->sink)
		return;
	if (!drm_hdmi_avi_infoframe_from_display_mode(&frame.avi, hdmi->connector, mode)) {
		drm_hdmi_avi_infoframe_quant_range(&frame.avi, hdmi->connector, mode,
						   range);
		len = hdmi_infoframe_pack(&frame, buf, sizeof(buf));
		avi->valid = len > 0 && poulsback_hdmi_dip_pack(buf, len, avi->words);
	}
	if (!hdmi_spd_infoframe_init(&frame.spd, "Intel", "GMA 3600")) {
		frame.spd.sdi = HDMI_SPD_SDI_PC;
		len = hdmi_infoframe_pack(&frame, buf, sizeof(buf));
		spd->valid = len > 0 && poulsback_hdmi_dip_pack(buf, len, spd->words);
	}
}

/* After the port is on, so that the pipe's clock runs. A buffer is filled only while the unit does
 * not send it. The unit is free: pipe A lights one port at a time, and a port's DPMS off stops it.
 * Only a firmware can have left it on, for a port that is not wired. */
static void cdv_hdmi_send_infoframes(struct drm_device *dev, const struct cdv_hdmi *hdmi)
{
	const u32 port = hdmi->reg == SDVOB ? CDV_DIP_PORT_B : CDV_DIP_PORT_C;
	u32 ctl = CDV_DIP_ENABLE | port, val;
	unsigned int i, j;

	if (!hdmi->frames[0].valid && !hdmi->frames[1].valid)
		return;
	REG_WRITE(CDV_DIP_CTL, REG_READ(CDV_DIP_CTL) & CDV_DIP_PORT_MASK);
	REG_WRITE(CDV_DIP_CTL, port);
	for (i = 0; i < ARRAY_SIZE(hdmi->frames); i++) {
		const struct cdv_infoframe *frame = &hdmi->frames[i];

		if (!frame->valid)
			continue;
		val = ctl | CDV_DIP_BUFFER(frame->buffer) | CDV_DIP_EVERY_VSYNC;
		REG_WRITE(CDV_DIP_CTL, val);
		/* Three frames at 60 Hz. */
		if (read_poll_timeout(REGISTER_READ, val, !(val & CDV_DIP_SENDING), 1000, 50000,
				      false, dev, CDV_DIP_CTL)) {
			drm_dbg_kms(dev, "HDMI InfoFrame buffer %u stays busy\n", frame->buffer);
			continue;
		}
		for (j = 0; j < POULSBACK_HDMI_DIP_DWORDS; j++)
			REG_WRITE(CDV_DIP_DATA, frame->words[j]);
		ctl |= CDV_DIP_SEND(frame->buffer);
		REG_WRITE(CDV_DIP_CTL, ctl | CDV_DIP_BUFFER(frame->buffer) | CDV_DIP_EVERY_VSYNC);
	}
	REG_READ(CDV_DIP_CTL);
}

/* Before the port goes off, also when the firmware started the unit: the load turns every port off
 * first. The port's field stays: it may not change with the enable bit. */
static void cdv_hdmi_stop_infoframes(struct drm_device *dev, const struct cdv_hdmi *hdmi)
{
	const u32 port = hdmi->reg == SDVOB ? CDV_DIP_PORT_B : CDV_DIP_PORT_C;
	u32 ctl = REG_READ(CDV_DIP_CTL);

	if (ctl & CDV_DIP_ENABLE && (ctl & CDV_DIP_PORT_MASK) == port)
		REG_WRITE(CDV_DIP_CTL, port);
}

static void cdv_hdmi_mode_set(struct drm_encoder *encoder,
			      struct drm_display_mode *mode,
			      struct drm_display_mode *adjusted_mode)
{
	struct cdv_hdmi *hdmi = to_gma_encoder(encoder)->dev_priv;
	struct drm_device *dev = encoder->dev;
	const enum hdmi_quantization_range range = cdv_hdmi_range(hdmi, adjusted_mode);
	u32 hdmib = HDMI_ENCODING_TMDS;

	if (adjusted_mode->flags & DRM_MODE_FLAG_PVSYNC)
		hdmib |= HDMI_VSYNC_ACTIVE_HIGH;
	if (adjusted_mode->flags & DRM_MODE_FLAG_PHSYNC)
		hdmib |= HDMI_HSYNC_ACTIVE_HIGH;
	if (to_gma_crtc(encoder->crtc)->pipe == 1)
		hdmib |= HDMIB_PIPE_B_SELECT;
	/* HDMI needs the null packets, with sound or without; DVI knows no packets. */
	if (hdmi->sink)
		hdmib |= HDMI_NULL_PACKETS_DURING_VSYNC;
	if (hdmi->audio)
		hdmib |= HDMI_AUDIO_ENABLE;
	if (range == HDMI_QUANTIZATION_RANGE_LIMITED)
		hdmib |= HDMI_COLOR_RANGE_LIMITED;
	cdv_hdmi_build_infoframes(hdmi, adjusted_mode, range);

	REG_WRITE(hdmi->reg, hdmib);
	REG_READ(hdmi->reg);
}

static void cdv_hdmi_dpms(struct drm_encoder *encoder, int mode)
{
	const struct cdv_hdmi *hdmi = to_gma_encoder(encoder)->dev_priv;
	struct drm_device *dev = encoder->dev;
	u32 hdmib = REG_READ(hdmi->reg);

	if (mode != DRM_MODE_DPMS_ON)
		cdv_hdmi_stop_infoframes(dev, hdmi);
	if (mode == DRM_MODE_DPMS_ON)
		REG_WRITE(hdmi->reg, hdmib | HDMIB_PORT_EN);
	else
		REG_WRITE(hdmi->reg, hdmib & ~HDMIB_PORT_EN);
	REG_READ(hdmi->reg);
	if (mode == DRM_MODE_DPMS_ON)
		cdv_hdmi_send_infoframes(dev, hdmi);
}

static enum drm_connector_status cdv_hdmi_detect(struct drm_connector *connector, bool force)
{
	struct cdv_hdmi *hdmi = gma_attached_encoder(connector)->dev_priv;
	enum drm_connector_status status = connector_status_disconnected;
	struct edid *edid;

	if (gma_display_get(connector->dev))
		return connector_status_unknown;
	edid = drm_get_edid(connector, connector->ddc);
	gma_display_put(connector->dev);

	hdmi->connector = connector;
	hdmi->sink = false;
	hdmi->audio = false;
	if (edid && (edid->input & DRM_EDID_INPUT_DIGITAL)) {
		status = connector_status_connected;
		hdmi->sink = drm_detect_hdmi_monitor(edid);
		hdmi->audio = hdmi->sink && drm_detect_monitor_audio(edid);
	}
	kfree(edid);
	return status;
}

static enum drm_mode_status cdv_hdmi_mode_valid(struct drm_encoder *encoder,
						const struct drm_display_mode *mode)
{
	const struct cdv_hdmi *hdmi = to_gma_encoder(encoder)->dev_priv;

	return cdv_output_mode_valid(mode, hdmi->max_clock);
}

static const struct drm_encoder_helper_funcs cdv_hdmi_helper_funcs = {
	.dpms = cdv_hdmi_dpms,
	.mode_valid = cdv_hdmi_mode_valid,
	.atomic_check = cdv_output_atomic_check,
	.prepare = gma_encoder_prepare,
	.mode_set = cdv_hdmi_mode_set,
	.commit = gma_encoder_commit,
};

static const struct drm_connector_funcs cdv_hdmi_connector_funcs = {
	.dpms = drm_helper_connector_dpms,
	.detect = cdv_hdmi_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = cdv_output_destroy,
	.reset = gma_connector_reset,
	.atomic_duplicate_state = gma_connector_duplicate_state,
	.atomic_destroy_state = gma_connector_destroy_state,
};

/* The port at REG, SDVOB or SDVOC. */
void cdv_hdmi_init(struct drm_device *dev, u32 reg)
{
	const struct cdv_output port = {
		.ddc_reg = reg == SDVOB ? GPIOE : GPIOD,
		.ddc_name = reg == SDVOB ? "HDMIB" : "HDMIC",
		.type = INTEL_OUTPUT_HDMI,
		.connector_type = DRM_MODE_CONNECTOR_DVID,
		.encoder_type = DRM_MODE_ENCODER_TMDS,
		.connector_funcs = &cdv_hdmi_connector_funcs,
		.encoder_helper_funcs = &cdv_hdmi_helper_funcs,
	};
	struct cdv_hdmi *hdmi = drmm_kzalloc(dev, sizeof(*hdmi), GFP_KERNEL);
	struct gma_encoder *encoder;

	if (!hdmi)
		return;
	hdmi->reg = reg;
	hdmi->max_clock = min(165000, (int)poulsback_overlay_max_clock(
					      REG_READ(POULSBACK_OVL_DISPLAY_CLOCK)));
	encoder = cdv_output_create(dev, &port, hdmi);
	if (encoder)
		encoder->ddi_select = reg == SDVOB ? DDI0_SELECT : DDI1_SELECT;
}
