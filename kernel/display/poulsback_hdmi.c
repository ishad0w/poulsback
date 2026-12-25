// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/*
 * Parts (pipe B's HDMI mode set, PLL and DPMS sequences and the SCU IPC
 * writes) follow Linux gma500's oaktrail_hdmi.c, which carries:
 *
 * Copyright © 2010 Intel Corporation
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
 */

/* The Oak Trail HDMI output (docs/internals/kernel/display.md, HW-GMA600-012 to -014): the HDMI
 * function (8086:080d), a PCI function beside the GPU whose interrupt pin shares its line, and pipe
 * B, which feeds it through the HDMI transcoder and PLL. */
#include <linux/delay.h>
#include <linux/hdmi.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

#include "gma_display.h"
#include "poulsback_errsite.h"
#include "poulsback_hdmi.h"
#include "poulsback_hdmi_ddc.h"
#include "poulsback_hdmi_mode.h"
#include "power.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"

#define HDMI_DEVICE 0x080d
/* The DDC pins' mux: alternate function 2 in bits [11:8]. Only this page is mapped: its neighbours
 * hold other functions' BARs. */
#define HDMI_GPIO_PAGE 0xff12c000
#define HDMI_GPIO_MUX 0x44
#define HDMI_GPIO_MUX_MASK 0x0f00u
#define HDMI_GPIO_MUX_DDC 0x0a00u
/* The SCU's IPC window. */
#define HDMI_SCU_IPC 0xff11c000

/* The HDMI function's registers (its BAR 0). */
#define HDMI_HCR 0x1000
/* TMDS, pixel and packet units; bits [10:8] are the mode's audio word. */
#define HDMI_HCR_VIDEO 0x27u
#define HDMI_HCR_AUDIO_PACKETS 0x40u
#define HDMI_HSR 0x1008
#define HDMI_HSR_HPD 0x01u
#define HDMI_HPD 0x01u /* HICR's and HISR's hotplug bit */
#define HDMI_TIMING 0x101c
#define HDMI_UNIT 0x2000
#define HDMI_UNIT_CONF 0x2008
#define HDMI_VIDEO 0x3000
#define HDMI_HBLANK 0x3100
#define HDMI_PIXEL_REP 0x3130
#define HDMI_AUDIO 0x4000
#define HDMI_AUDIO_ENABLE 0x01u
#define HDMI_AUDIO_CLOCK 0x51a8
#define HDMI_AUDIO_CLOCK_ON 0x10u
#define HDMI_AUDIO_CLOCK_OFF 0x08u
#define HDMI_DIP_DATA(slot) (0x4100 + 0x20 * (slot))
#define HDMI_DIP_CTL(slot) (0x4180 + 4 * (slot))
#define HDMI_DIP_AVI 0
#define HDMI_DIP_SPD 1

/* The audio unit's registers, through the function's I/O BAR 1: the register plus 0x1f0000 into
 * INDEX, then its value at DATA. */
#define HDMI_AUD_INDEX 0x10
#define HDMI_AUD_DATA 0x14
#define HDMI_AUD_BAR_LEN 0x18
#define HDMI_AUD_BASE 0x1f0000u
#define AUD_CONFIG 0x62000
#define AUD_CONFIG_CLOCK_SHIFT 16
#define AUD_CONFIG_CLOCK_MASK 0xf0000u
#define AUD_CONFIG_PIXEL_CLOCK 0x04u /* N/CTS from the pixel clock code */
#define AUD_CNTL_ST 0x620b4
#define AUD_CP_READY 0x8000u
#define AUD_ELD_VALID 0x4000u /* the codec's pin sees the ELD */
#define AUD_ELD_DWORDS(st) (((st) >> 9) & 0x1fu)
#define AUD_ELD_ADDR 0x1e0u    /* the ELD buffer's write pointer */
#define AUD_HDMIW_EDID 0x6210c /* the ELD buffer's write port */
#define AUD_1080I50 0x62128    /* nonzero for 1080i50 only */
#define HDMI_AUDIO_PACKETS_DELAY_MS 500

/* Pipe B's HDMI transcoder and the HDMI PLL, in the GPU's BAR. */
#define PCH_HTOTAL_B 0x3100
#define PCH_HBLANK_B 0x3104
#define PCH_HSYNC_B 0x3108
#define PCH_VTOTAL_B 0x310c
#define PCH_VBLANK_B 0x3110
#define PCH_VSYNC_B 0x3114
#define PCH_PIPEBSRC 0x311c
#define PCH_PIPEBCONF 0x3808
#define HDMI_DPLL_CTRL 0x6000
#define HDMI_DPLL_PDIV_SHIFT 16
#define HDMI_DPLL_PWRDN (1u << 4)
#define HDMI_DPLL_RESET (1u << 3)
#define HDMI_DPLL_ENSTAT (1u << 1)
#define HDMI_DPLL_DITHEN (1u << 0)
#define HDMI_DPLL_DIV 0x6004
#define HDMI_DPLL_CLK_ENABLE 0x6008
#define HDMI_DPLL_CLK_ON 0x80050102u /* display, HDMI select, HDMI enable */
#define HDMI_DPLL_ADJUST 0x600c
#define HDMI_DPLL_STATUS 0x6010
#define HDMI_DPLL_UPDATE 0x6014

struct poulsback_hdmi {
	struct drm_device *dev;
	struct pci_dev *pdev;
	void __iomem *regs;
	void __iomem *gpio;
	/* BAR 1's audio window, or NULL: no audio. */
	void __iomem *aud;
	/* Nonzero while requested. */
	unsigned int irq;
	/* Guards HICR and the three fields below: the I2C enables a DDC transfer wants, the I2C
	 * status the interrupt handler took for its poll, and a unit that must not be touched. */
	spinlock_t hicr_lock;
	u32 i2c_enable, i2c_seen;
	bool resetting;
	bool sleeping;
	/* System sleep set the function's INTx disable. */
	bool intx_closed;
	/* The unit's reset was not seen released: resetting stays set for the boot and the module
	 * stays loaded. */
	bool pinned;
	/* The encoder sends video. Under audio_lock, as are mode and video. */
	bool on;
	struct drm_display_mode mode;
	/* Guards BAR 1's index and data pair. */
	spinlock_t aud_lock;
	struct i2c_adapter ddc;
	struct work_struct hotplug;
	/* The HDMI_VIDEO word of the last mode set, for a DPMS on. */
	u32 video;
	u32 audio_clock, audio_hcr;
	/* Orders audio on and off and the HCR audio bits. audio_packets completes an audio on. */
	struct mutex audio_lock;
	struct delayed_work audio_packets;
	bool audio;
	/* Under audio_lock: a copy of the ELD of the connector's last probe, because a commit tail
	 * cannot take the mode_config.mutex a probe holds while it writes connector->eld; and the
	 * one the codec has. */
	u8 eld[MAX_ELD_BYTES], eld_sent[MAX_ELD_BYTES];
	/* The pipe is on, but its vblank waits for the frame counter to run. */
	bool vblank_pending;
	struct gma_encoder encoder;
	struct gma_connector connector;
	bool output;
};

/* The unit is in its reset, or held: none of its registers may be touched. */
static bool hdmi_held(struct poulsback_hdmi *hdmi)
{
	return READ_ONCE(hdmi->resetting);
}

/* All ones while the unit is held. The lock keeps a mode set from starting the reset between the
 * check and the read. */
static u32 hdmi_hsr(struct poulsback_hdmi *hdmi)
{
	unsigned long flags;
	u32 hsr = ~0u;

	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	if (!hdmi->resetting)
		hsr = ioread32(hdmi->regs + HDMI_HSR);
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
	return hsr;
}

static void hdmi_sleep(void *ctx, unsigned int us)
{
	fsleep(us);
}

/* HISR's bits, and those the interrupt handler took while the transfer slept. */
static u32 ddc_read(void *ctx, u32 reg)
{
	struct poulsback_hdmi *hdmi = ctx;
	unsigned long flags;
	u32 value = ioread32(hdmi->regs + reg);

	if (reg == POULSBACK_HDMI_HISR) {
		spin_lock_irqsave(&hdmi->hicr_lock, flags);
		value |= hdmi->i2c_seen;
		spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
	}
	return value;
}

/* Clearing HISR bits also clears the handler's copy and enables again the I2C bits the transfer
 * wants. */
static void ddc_write(void *ctx, u32 reg, u32 value)
{
	struct poulsback_hdmi *hdmi = ctx;
	unsigned long flags;

	if (reg != POULSBACK_HDMI_HISR) {
		iowrite32(value, hdmi->regs + reg);
		return;
	}
	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	hdmi->i2c_seen &= ~value;
	iowrite32(value, hdmi->regs + reg);
	iowrite32((ioread32(hdmi->regs + POULSBACK_HDMI_HICR) & ~POULSBACK_HDMI_I2C_BITS) |
			  hdmi->i2c_enable,
		  hdmi->regs + POULSBACK_HDMI_HICR);
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
}

static void ddc_hicr(void *ctx, u32 clear, u32 set)
{
	struct poulsback_hdmi *hdmi = ctx;
	unsigned long flags;

	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	hdmi->i2c_enable = (hdmi->i2c_enable & ~clear) | (set & POULSBACK_HDMI_I2C_BITS);
	iowrite32((ioread32(hdmi->regs + POULSBACK_HDMI_HICR) & ~clear) | set,
		  hdmi->regs + POULSBACK_HDMI_HICR);
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
}

/* The i2c core holds the adapter's bus lock. */
static int poulsback_hdmi_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	struct poulsback_hdmi *hdmi = i2c_get_adapdata(adapter);
	const struct poulsback_hdmi_ddc_io io = {
		.ctx = hdmi,
		.read = ddc_read,
		.write = ddc_write,
		.hicr = ddc_hicr,
		.sleep_us = hdmi_sleep,
	};
	struct poulsback_hdmi_ddc_pointers pointers = {0, 0};
	u32 mux;
	int i, ret;

	if (hdmi_held(hdmi))
		return POULSBACK_REFUSE(-EIO);
	ret = gma_i2c_get(hdmi->dev);
	if (ret)
		return ret;
	mux = ioread32(hdmi->gpio + HDMI_GPIO_MUX);
	if ((mux & HDMI_GPIO_MUX_MASK) != HDMI_GPIO_MUX_DDC)
		iowrite32((mux & ~HDMI_GPIO_MUX_MASK) | HDMI_GPIO_MUX_DDC,
			  hdmi->gpio + HDMI_GPIO_MUX);
	for (i = 0; i < num && !ret; i++)
		ret = msgs[i].flags & ~(I2C_M_RD | I2C_M_DMA_SAFE)
			      ? POULSBACK_REFUSE(-EOPNOTSUPP)
			      : poulsback_hdmi_ddc_message(&io, &pointers, msgs[i].addr,
							   msgs[i].flags & I2C_M_RD, msgs[i].buf,
							   msgs[i].len);
	gma_i2c_put(hdmi->dev);
	return ret ? ret : num;
}

static u32 hdmi_ddc_functionality(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm hdmi_ddc_algorithm = {
	.master_xfer = poulsback_hdmi_xfer,
	.functionality = hdmi_ddc_functionality,
};

static struct poulsback_hdmi *connector_hdmi(struct drm_connector *connector)
{
	return container_of(connector, struct poulsback_hdmi, connector.base);
}

static struct poulsback_hdmi *encoder_hdmi(struct drm_encoder *encoder)
{
	return container_of(encoder, struct poulsback_hdmi, encoder.base);
}

static enum drm_connector_status hdmi_detect(struct drm_connector *connector, bool force)
{
	u32 hsr = hdmi_hsr(connector_hdmi(connector));

	/* All ones: the function does not answer or is held. */
	return hsr != ~0u && hsr & HDMI_HSR_HPD ? connector_status_connected
						: connector_status_disconnected;
}

/* No EDID, no modes and no ELD. */
static int hdmi_get_modes(struct drm_connector *connector)
{
	struct poulsback_hdmi *hdmi = connector_hdmi(connector);
	struct edid *edid = drm_get_edid(connector, &hdmi->ddc);
	int count = 0;

	drm_connector_update_edid_property(connector, edid);
	if (edid) {
		count = drm_add_edid_modes(connector, edid);
		kfree(edid);
	}
	mutex_lock(&hdmi->audio_lock);
	if (edid)
		memcpy(hdmi->eld, connector->eld, sizeof(hdmi->eld));
	else
		memset(hdmi->eld, 0, sizeof(hdmi->eld));
	mutex_unlock(&hdmi->audio_lock);
	return count;
}

/* Both the probed list and the atomic check ask it. */
static enum drm_mode_status hdmi_encoder_mode_valid(struct drm_encoder *encoder,
						    const struct drm_display_mode *mode)
{
	struct poulsback_hdmi_pll pll;

	if (mode->clock > POULSBACK_HDMI_CLOCK_MAX_KHZ)
		return MODE_CLOCK_HIGH;
	if (mode->clock < POULSBACK_HDMI_CLOCK_MIN_KHZ)
		return MODE_CLOCK_LOW;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (mode->hdisplay > 2048 || mode->vdisplay > 2048)
		return MODE_VIRTUAL_X;
	if (!poulsback_hdmi_pll_find(mode->clock, &pll))
		return MODE_CLOCK_RANGE;
	if (!poulsback_hdmi_pipe_htotal_fits(mode->htotal, mode->clock))
		return MODE_H_ILLEGAL;
	return MODE_OK;
}

static void hdmi_connector_destroy(struct drm_connector *connector)
{
	drm_connector_unregister(connector);
	drm_connector_cleanup(connector);
}

static const struct drm_connector_funcs hdmi_connector_funcs = {
	.dpms = drm_helper_connector_dpms,
	.detect = hdmi_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = hdmi_connector_destroy,
	.reset = gma_connector_reset,
	.atomic_duplicate_state = gma_connector_duplicate_state,
	.atomic_destroy_state = gma_connector_destroy_state,
};

static const struct drm_connector_helper_funcs hdmi_connector_helper_funcs = {
	.get_modes = hdmi_get_modes,
	.best_encoder = gma_best_encoder,
};

static void hdmi_dip_write(struct poulsback_hdmi *hdmi, unsigned int slot, const u8 *frame,
			   ssize_t len)
{
	u32 words[POULSBACK_HDMI_DIP_DWORDS];
	unsigned int i;

	iowrite32(0, hdmi->regs + HDMI_DIP_CTL(slot));
	if (len < 0 || !poulsback_hdmi_dip_pack(frame, len, words))
		return;
	for (i = 0; i < POULSBACK_HDMI_DIP_DWORDS; i++)
		iowrite32(words[i], hdmi->regs + HDMI_DIP_DATA(slot) + 4 * i);
	iowrite32(1, hdmi->regs + HDMI_DIP_CTL(slot));
}

/* A DVI sink gets no InfoFrames. */
static void hdmi_infoframes(struct poulsback_hdmi *hdmi, const struct drm_display_mode *mode)
{
	struct drm_connector *connector = &hdmi->connector.base;
	union hdmi_infoframe frame;
	u8 buf[HDMI_INFOFRAME_SIZE(AVI) > HDMI_INFOFRAME_SIZE(SPD) ? HDMI_INFOFRAME_SIZE(AVI)
								   : HDMI_INFOFRAME_SIZE(SPD)];

	if (!(hdmi->video & POULSBACK_HDMI_VIDEO_HDMI)) {
		iowrite32(0, hdmi->regs + HDMI_DIP_CTL(HDMI_DIP_AVI));
		iowrite32(0, hdmi->regs + HDMI_DIP_CTL(HDMI_DIP_SPD));
		return;
	}
	if (!drm_hdmi_avi_infoframe_from_display_mode(&frame.avi, connector, mode))
		hdmi_dip_write(hdmi, HDMI_DIP_AVI, buf,
			       hdmi_infoframe_pack(&frame, buf, sizeof(buf)));
	if (!hdmi_spd_infoframe_init(&frame.spd, "Intel", "GMA 600")) {
		frame.spd.sdi = HDMI_SPD_SDI_PC;
		hdmi_dip_write(hdmi, HDMI_DIP_SPD, buf,
			       hdmi_infoframe_pack(&frame, buf, sizeof(buf)));
	}
}

static void hdmi_rmw(struct poulsback_hdmi *hdmi, u32 reg, u32 clear, u32 set)
{
	iowrite32((ioread32(hdmi->regs + reg) & ~clear) | set, hdmi->regs + reg);
}

/* clear ~0 writes set without a read. */
static u32 aud_access(struct poulsback_hdmi *hdmi, u32 reg, bool write, u32 clear, u32 set)
{
	unsigned long flags;
	u32 value = 0;

	spin_lock_irqsave(&hdmi->aud_lock, flags);
	iowrite32(HDMI_AUD_BASE + reg, hdmi->aud + HDMI_AUD_INDEX);
	if (clear != ~0u)
		value = ioread32(hdmi->aud + HDMI_AUD_DATA);
	if (write)
		iowrite32((value & ~clear) | set, hdmi->aud + HDMI_AUD_DATA);
	spin_unlock_irqrestore(&hdmi->aud_lock, flags);
	return value;
}

static u32 aud_read(struct poulsback_hdmi *hdmi, u32 reg)
{
	return aud_access(hdmi, reg, false, 0, 0);
}

static void aud_write(struct poulsback_hdmi *hdmi, u32 reg, u32 value)
{
	aud_access(hdmi, reg, true, ~0u, value);
}

static void aud_rmw(struct poulsback_hdmi *hdmi, u32 reg, u32 clear, u32 set)
{
	aud_access(hdmi, reg, true, clear, set);
}

/* The codec reads HCR bit 6 (audio packets) as the sink's presence, so the packets come before
 * CP_READY and ELD_VALID, its unsolicited event; the reversed order left no sink at the codec
 * (HW-GMA600-014). audio_packets sends both 500 ms later, a chosen delay. */
static void hdmi_audio_on(struct poulsback_hdmi *hdmi)
{
	u8 eld[POULSBACK_HDMI_ELD_MAX];
	u32 st, cap, len, i;

	if (!hdmi->aud || hdmi->audio || !(hdmi->video & POULSBACK_HDMI_VIDEO_HDMI))
		return;
	st = aud_read(hdmi, AUD_CNTL_ST);
	if (st == ~0u)
		return;
	cap = min(POULSBACK_HDMI_ELD_MAX, 4 * AUD_ELD_DWORDS(st));
	len = poulsback_hdmi_eld_fit(hdmi->eld, sizeof(hdmi->eld), cap, eld);
	if (!len) {
		drm_dbg_kms(hdmi->dev, "HDMI audio: no ELD fits %u bytes\n", cap);
		return;
	}
	aud_rmw(hdmi, AUD_CONFIG, AUD_CONFIG_CLOCK_MASK,
		hdmi->audio_clock << AUD_CONFIG_CLOCK_SHIFT | AUD_CONFIG_PIXEL_CLOCK);
	aud_write(hdmi, AUD_1080I50, 0); /* interlaced modes are not offered */
	iowrite32(0, hdmi->regs + HDMI_AUDIO_CLOCK);
	iowrite32(HDMI_AUDIO_CLOCK_ON, hdmi->regs + HDMI_AUDIO_CLOCK);
	hdmi_rmw(hdmi, HDMI_AUDIO, HDMI_AUDIO_ENABLE, 0);
	hdmi_rmw(hdmi, HDMI_AUDIO, 0, HDMI_AUDIO_ENABLE);
	hdmi_rmw(hdmi, HDMI_HCR, POULSBACK_HDMI_HCR_AUDIO_MASK, hdmi->audio_hcr);
	aud_write(hdmi, AUD_CNTL_ST, st & ~(AUD_ELD_ADDR | AUD_CP_READY | AUD_ELD_VALID));
	for (i = 0; i < cap; i += 4)
		aud_write(hdmi, AUD_HDMIW_EDID,
			  eld[i] | eld[i + 1] << 8 | eld[i + 2] << 16 | (u32)eld[i + 3] << 24);
	hdmi->audio = true;
	memcpy(hdmi->eld_sent, hdmi->eld, sizeof(hdmi->eld_sent));
	schedule_delayed_work(&hdmi->audio_packets, msecs_to_jiffies(HDMI_AUDIO_PACKETS_DELAY_MS));
	drm_dbg_kms(hdmi->dev, "HDMI audio on: clock code %u, ELD %u of %u bytes\n",
		    hdmi->audio_clock, len, cap);
}

static void hdmi_audio_off(struct poulsback_hdmi *hdmi)
{
	if (!hdmi->audio)
		return;
	cancel_delayed_work_sync(&hdmi->audio_packets);
	/* With the PLL down the audio registers are not written (HW-GMA600-013); the codec keeps a
	 * stale ELD until the next audio on. */
	if (hdmi_held(hdmi) || REGISTER_READ(hdmi->dev, HDMI_DPLL_CTRL) & HDMI_DPLL_PWRDN) {
		hdmi->audio = false;
		drm_dbg_kms(hdmi->dev, "HDMI audio off: unit not written\n");
		return;
	}
	aud_rmw(hdmi, AUD_CNTL_ST, AUD_CP_READY, 0);
	hdmi_rmw(hdmi, HDMI_HCR, HDMI_HCR_AUDIO_PACKETS, 0);
	aud_rmw(hdmi, AUD_CNTL_ST, AUD_ELD_VALID, 0);
	iowrite32(HDMI_AUDIO_CLOCK_OFF, hdmi->regs + HDMI_AUDIO_CLOCK);
	hdmi_rmw(hdmi, HDMI_AUDIO, HDMI_AUDIO_ENABLE, 0);
	hdmi->audio = false;
}

static void hdmi_audio_stop(struct poulsback_hdmi *hdmi)
{
	mutex_lock(&hdmi->audio_lock);
	hdmi_audio_off(hdmi);
	mutex_unlock(&hdmi->audio_lock);
}

/* With on cleared no hotplug brings the audio back. */
static void hdmi_output_stop(struct poulsback_hdmi *hdmi)
{
	mutex_lock(&hdmi->audio_lock);
	hdmi->on = false;
	hdmi_audio_off(hdmi);
	mutex_unlock(&hdmi->audio_lock);
}

static void hdmi_audio_packets(struct work_struct *work)
{
	struct poulsback_hdmi *hdmi =
		container_of(to_delayed_work(work), struct poulsback_hdmi, audio_packets);

	if (hdmi_held(hdmi) || REGISTER_READ(hdmi->dev, HDMI_DPLL_CTRL) & HDMI_DPLL_PWRDN)
		return;
	hdmi_rmw(hdmi, HDMI_HCR, 0, HDMI_HCR_AUDIO_PACKETS);
	aud_rmw(hdmi, AUD_CNTL_ST, 0, AUD_CP_READY | AUD_ELD_VALID);
	drm_dbg_kms(hdmi->dev, "HDMI audio packets: HCR 0x%08x, AUD_CNTL_ST 0x%08x\n",
		    ioread32(hdmi->regs + HDMI_HCR), aud_read(hdmi, AUD_CNTL_ST));
}

/* The hotplug work rebuilds the word from the mode, so both change under audio_lock. */
static void hdmi_encoder_mode_set(struct drm_encoder *encoder, struct drm_display_mode *mode,
				  struct drm_display_mode *adjusted)
{
	struct poulsback_hdmi *hdmi = encoder_hdmi(encoder);

	mutex_lock(&hdmi->audio_lock);
	hdmi->video = poulsback_hdmi_video_word(adjusted->flags & DRM_MODE_FLAG_PHSYNC,
						adjusted->flags & DRM_MODE_FLAG_PVSYNC,
						hdmi->connector.base.display_info.is_hdmi);
	hdmi->audio_clock = poulsback_hdmi_audio_clock(adjusted->clock);
	hdmi->audio_hcr = poulsback_hdmi_hcr_audio(adjusted->hdisplay, adjusted->vdisplay,
						   drm_mode_vrefresh(adjusted));
	drm_mode_copy(&hdmi->mode, adjusted);
	mutex_unlock(&hdmi->audio_lock);
}

static u32 hdmi_frame(struct drm_device *dev)
{
	u32 high, low;

	do {
		high = REG_READ(PIPEBFRAMEHIGH) & PIPE_FRAME_HIGH_MASK;
		low = REG_READ(PIPEBFRAMEPIXEL) & PIPE_FRAME_LOW_MASK;
	} while (high != (REG_READ(PIPEBFRAMEHIGH) & PIPE_FRAME_HIGH_MASK));
	return high << 8 | low >> PIPE_FRAME_LOW_SHIFT;
}

/* The frame counter moves within a frame of the output's start (HW-GMA600-013); waits 100 ms at
 * most. */
static void hdmi_vblank_on(struct poulsback_hdmi *hdmi, struct drm_crtc *crtc)
{
	struct drm_device *dev = hdmi->dev;
	u32 frozen = hdmi_frame(dev), frame;
	unsigned int ms;

	for (ms = 0; ms < 100 && (frame = hdmi_frame(dev)) == frozen; ms++)
		usleep_range(1000, 1100);
	drm_dbg_kms(dev, "HDMI vblank on: frame %u -> %u after %u ms\n", frozen, frame, ms);
	hdmi->vblank_pending = false;
	drm_crtc_vblank_on(crtc);
}

static void hdmi_encoder_dpms(struct drm_encoder *encoder, int mode)
{
	struct poulsback_hdmi *hdmi = encoder_hdmi(encoder);
	struct drm_device *dev = hdmi->dev;

	/* With the PLL down the output is dark already, and a write to HDMI_VIDEO then coincided
	 * with a machine stop (HW-GMA600-013). HICR, HISR and the DDC registers need no PLL. */
	if (REG_READ(HDMI_DPLL_CTRL) & HDMI_DPLL_PWRDN) {
		drm_dbg_kms(dev, "HDMI encoder DPMS %d: PLL down, unit not written\n", mode);
		hdmi_output_stop(hdmi);
		return;
	}
	if (hdmi_held(hdmi))
		return;
	mutex_lock(&hdmi->audio_lock);
	if (mode != DRM_MODE_DPMS_ON)
		hdmi_audio_off(hdmi);
	/* After a DPMS cycle the InfoFrames must be written again, though the AVI slot still reads
	 * enabled: without them the sink may play no sound (HW-GMA600-014). */
	if (mode == DRM_MODE_DPMS_ON && hdmi->mode.clock) {
		drm_dbg_kms(dev, "HDMI InfoFrames again: AVI slot 0x%x\n",
			    ioread32(hdmi->regs + HDMI_DIP_CTL(HDMI_DIP_AVI)));
		hdmi_infoframes(hdmi, &hdmi->mode);
	}
	iowrite32(mode == DRM_MODE_DPMS_ON ? hdmi->video : 0, hdmi->regs + HDMI_VIDEO);
	hdmi->on = mode == DRM_MODE_DPMS_ON;
	if (mode == DRM_MODE_DPMS_ON)
		hdmi_audio_on(hdmi);
	mutex_unlock(&hdmi->audio_lock);
	if (mode == DRM_MODE_DPMS_ON && hdmi->vblank_pending && encoder->crtc)
		hdmi_vblank_on(hdmi, encoder->crtc);
}

static const struct drm_encoder_helper_funcs hdmi_encoder_helper_funcs = {
	.mode_valid = hdmi_encoder_mode_valid,
	.dpms = hdmi_encoder_dpms,
	.prepare = gma_encoder_prepare,
	.mode_set = hdmi_encoder_mode_set,
	.commit = gma_encoder_commit,
};

/* The HDMI unit's reset through the SCU's IPC, as the Oak Trail vendor stack sends it before each
 * mode set: assert, then release. True when the assert went out and the release was not seen
 * completed: the unit stays held. */
static bool hdmi_scu_reset(struct drm_device *dev)
{
	void __iomem *scu = ioremap(HDMI_SCU_IPC, 0x100);
	static const u32 mask[2] = {0x7fffffdf, 0x7fffffff};
	unsigned int i;
	u32 busy;

	if (!scu) {
		drm_warn(dev, "HDMI reset: no SCU IPC window\n");
		return false;
	}
	for (i = 0; i < 2; i++) {
		if (readl_poll_timeout(scu + 0x04, busy, !(busy & 1), 50, 100000)) {
			drm_warn(dev, "HDMI reset: SCU IPC busy, command %u not sent\n", i);
			break;
		}
		iowrite32(0xff11d118, scu + 0x0c);
		iowrite32(mask[i], scu + 0x80);
		iowrite32(0x42005, scu + 0x00);
	}
	if (readl_poll_timeout(scu + 0x04, busy, !(busy & 1), 50, 100000)) {
		drm_warn(dev, "HDMI reset: SCU IPC still busy\n");
		if (i == 2)
			i = 1;
	}
	iounmap(scu);
	return i == 1;
}

/* No other handler of the shared line reads the unit, and ours must not while it is in reset. */
static void hdmi_reset_begin(struct poulsback_hdmi *hdmi)
{
	unsigned long flags;

	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	hdmi->resetting = true;
	iowrite32(0, hdmi->regs + POULSBACK_HDMI_HICR);
	ioread32(hdmi->regs + POULSBACK_HDMI_HICR); /* posted before the reset */
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
	if (hdmi->irq)
		synchronize_irq(hdmi->irq);
}

static void hdmi_reset_end(struct poulsback_hdmi *hdmi)
{
	unsigned long flags;

	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	hdmi->resetting = false;
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
}

/* start - 1 low, end - 1 high. HTOTAL is given: pipe B's differs from the transcoder's. */
enum {
	TIMING_HTOTAL,
	TIMING_HBLANK,
	TIMING_HSYNC,
	TIMING_VTOTAL,
	TIMING_VBLANK,
	TIMING_VSYNC,
	TIMINGS
};
static const u32 pipe_b[TIMINGS] = {HTOTAL_B, HBLANK_B, HSYNC_B, VTOTAL_B, VBLANK_B, VSYNC_B};
static const u32 transcoder_b[TIMINGS] = {PCH_HTOTAL_B, PCH_HBLANK_B, PCH_HSYNC_B,
					  PCH_VTOTAL_B, PCH_VBLANK_B, PCH_VSYNC_B};

static u32 hdmi_span(int start, int end)
{
	return (start - 1) | (end - 1) << 16;
}

static void hdmi_timings(struct drm_device *dev, const u32 regs[TIMINGS],
			 const struct drm_display_mode *m, u32 htotal)
{
	const u32 words[TIMINGS] = {
		[TIMING_HTOTAL] = htotal,
		[TIMING_HBLANK] = hdmi_span(m->crtc_hblank_start, m->crtc_hblank_end),
		[TIMING_HSYNC] = hdmi_span(m->crtc_hsync_start, m->crtc_hsync_end),
		[TIMING_VTOTAL] = hdmi_span(m->crtc_vdisplay, m->crtc_vtotal),
		[TIMING_VBLANK] = hdmi_span(m->crtc_vblank_start, m->crtc_vblank_end),
		[TIMING_VSYNC] = hdmi_span(m->crtc_vsync_start, m->crtc_vsync_end),
	};
	unsigned int i;

	for (i = 0; i < TIMINGS; i++)
		REG_WRITE(regs[i], words[i]);
}

static const struct {
	u32 reg, value;
} hdmi_video_setup[] = {
	{HDMI_HCR, HDMI_HCR_VIDEO}, {HDMI_AUDIO_CLOCK, 0}, {HDMI_AUDIO, 0},	     {HDMI_UNIT, 1},
	{HDMI_UNIT_CONF, 0},	    {HDMI_PIXEL_REP, 8},   {HDMI_TIMING, 0x1800810},
};

int poulsback_hdmi_crtc_mode_set(struct drm_crtc *crtc, struct drm_display_mode *mode,
				 struct drm_display_mode *adjusted, int x, int y,
				 struct drm_framebuffer *old_fb)
{
	struct drm_device *dev = crtc->dev;
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;
	const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
	struct poulsback_hdmi_pll pll;
	u32 hblank = adjusted->crtc_hblank_end - adjusted->crtc_hblank_start, conf;
	unsigned int i;
	bool held;

	if (!poulsback_hdmi_pll_find(adjusted->clock, &pll))
		return POULSBACK_ERRSITE(-EINVAL);
	if (!gma_power_begin(dev, true))
		return 0;
	/* The unit reset below must never meet running audio. */
	hdmi_output_stop(hdmi);
	if (hdmi_held(hdmi)) {
		gma_power_end(dev);
		return POULSBACK_ERRSITE(-EIO);
	}
	/* From here until the PLL runs again the unit is not touched, as in the vendor drivers: its
	 * interrupt off first (it clears the enables; no DDC transfer runs across the reset), then
	 * the PLL down, the reset, and the PLL up and settled (HW-GMA600-013). */
	i2c_lock_bus(&hdmi->ddc, I2C_LOCK_ROOT_ADAPTER);
	hdmi_reset_begin(hdmi);
	REG_WRITE(VGACNTRL, VGA_DISP_DISABLE);
	conf = REG_READ(HDMI_DPLL_CTRL);
	if (!(conf & HDMI_DPLL_PWRDN)) {
		REG_WRITE(HDMI_DPLL_CTRL, conf | HDMI_DPLL_PWRDN | HDMI_DPLL_RESET);
		REG_WRITE(HDMI_DPLL_DIV, 0);
		REG_WRITE(HDMI_DPLL_STATUS, 1);
	}
	udelay(150);
	drm_dbg_kms(dev, "HDMI mode set %dx%d, %d kHz: unit reset\n", adjusted->crtc_hdisplay,
		    adjusted->crtc_vdisplay, adjusted->clock);
	held = hdmi_scu_reset(dev);

	REG_WRITE(HDMI_DPLL_CTRL, HDMI_DPLL_RESET);
	REG_WRITE(HDMI_DPLL_DIV, pll.nf << 20 | (pll.nr - 1));
	REG_WRITE(HDMI_DPLL_ADJUST, pll.nf - 1);
	REG_WRITE(HDMI_DPLL_CTRL,
		  pll.np << HDMI_DPLL_PDIV_SHIFT | HDMI_DPLL_ENSTAT | HDMI_DPLL_DITHEN);
	REG_WRITE(HDMI_DPLL_UPDATE, 0x80000000);
	REG_WRITE(HDMI_DPLL_CLK_ENABLE, HDMI_DPLL_CLK_ON);
	udelay(150);
	if (held) {
		/* A new load would not know the unit is held, so the module stays. */
		if (!hdmi->pinned) {
			__module_get(THIS_MODULE);
			WRITE_ONCE(hdmi->pinned, true);
		}
		i2c_unlock_bus(&hdmi->ddc, I2C_LOCK_ROOT_ADAPTER);
		drm_err(dev, "HDMI unit held in reset: the output stays off\n");
		/* The hotplug work reports no sink to fbdev and the clients, whose next plans leave
		 * pipe B off; atomic check refuses them otherwise. */
		schedule_work(&hdmi->hotplug);
		gma_power_end(dev);
		return POULSBACK_ERRSITE(-EIO);
	}
	hdmi_reset_end(hdmi);
	i2c_unlock_bus(&hdmi->ddc, I2C_LOCK_ROOT_ADAPTER);
	poulsback_hdmi_hotplug_enable(dev, true);
	/* An edge inside the reset is lost, because the enable acknowledges HISR. */
	if (!(hdmi_hsr(hdmi) & HDMI_HSR_HPD) !=
	    (READ_ONCE(hdmi->connector.base.status) != connector_status_connected))
		schedule_work(&hdmi->hotplug);
	drm_dbg_kms(dev, "HDMI unit reset done: HICR 0x%08x HISR 0x%08x HSR 0x%08x\n",
		    ioread32(hdmi->regs + POULSBACK_HDMI_HICR),
		    ioread32(hdmi->regs + POULSBACK_HDMI_HISR), hdmi_hsr(hdmi));

	for (i = 0; i < ARRAY_SIZE(hdmi_video_setup); i++)
		iowrite32(hdmi_video_setup[i].value, hdmi->regs + hdmi_video_setup[i].reg);
	iowrite32((adjusted->crtc_hdisplay - 1) << 16 | hblank, hdmi->regs + HDMI_HBLANK);

	hdmi_timings(dev, pipe_b, adjusted,
		     poulsback_hdmi_pipe_htotal(adjusted->crtc_htotal, adjusted->crtc_hdisplay,
						adjusted->clock));
	REG_WRITE(PIPEBSRC, (mode->crtc_hdisplay - 1) << 16 | (mode->crtc_vdisplay - 1));
	hdmi_timings(dev, transcoder_b, adjusted,
		     (adjusted->crtc_hdisplay - 1) | (adjusted->crtc_htotal - 1) << 16);
	REG_WRITE(PCH_PIPEBSRC, (mode->crtc_hdisplay - 1) << 16 | (mode->crtc_vdisplay - 1));
	REG_WRITE(DSPBPOS, 0);
	hdmi_infoframes(hdmi, adjusted);

	funcs->mode_set_base(crtc, x, y, old_fb);
	REG_WRITE(DSPBCNTR, REG_READ(DSPBCNTR) | DISPPLANE_GAMMA_ENABLE | DISPPLANE_SEL_PIPE_B);
	gma_power_end(dev);
	return 0;
}

/* The HDMI unit is not written. */
void poulsback_hdmi_pipe_stop(struct drm_device *dev)
{
	ktime_t deadline;
	u32 temp;

	temp = REG_READ(DSPBCNTR);
	if (temp & DISPLAY_PLANE_ENABLE) {
		REG_WRITE(DSPBCNTR, temp & ~DISPLAY_PLANE_ENABLE);
		REG_WRITE(DSPBSURF, REG_READ(DSPBSURF));
	}
	temp = REG_READ(PIPEBCONF);
	if (temp & PIPEACONF_ENABLE)
		REG_WRITE(PIPEBCONF, temp & ~PIPEACONF_ENABLE);
	temp = REG_READ(PCH_PIPEBCONF);
	if (temp & PIPEACONF_ENABLE)
		REG_WRITE(PCH_PIPEBCONF, temp & ~PIPEACONF_ENABLE);
	/* The pipe stops at its frame's end, on its own clock; the PLL goes down only after that. An
	 * owner's stop witness reads the same state bit. */
	deadline = ktime_add_ms(ktime_get(), 50);
	while ((REG_READ(PIPEBCONF) & PIPEACONF_PIPE_STATE) && ktime_before(ktime_get(), deadline))
		usleep_range(1000, 2000);
	if (REG_READ(PIPEBCONF) & PIPEACONF_PIPE_STATE)
		drm_dbg_kms(dev, "HDMI pipe B still running: PIPEBCONF 0x%08x\n",
			    REG_READ(PIPEBCONF));
	udelay(150);
	temp = REG_READ(HDMI_DPLL_CTRL);
	if (!(temp & HDMI_DPLL_PWRDN)) {
		REG_WRITE(HDMI_DPLL_CTRL, temp | HDMI_DPLL_PWRDN | HDMI_DPLL_RESET);
		REG_WRITE(HDMI_DPLL_STATUS, 1);
	}
	udelay(150);
}

/* The FIFO split is the CRTC DPMS's. */
void poulsback_hdmi_crtc_dpms(struct drm_crtc *crtc, int mode)
{
	struct drm_device *dev = crtc->dev;
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;
	u32 temp;

	if (mode != DRM_MODE_DPMS_ON) {
		/* Audio off before its clock stops, whatever the encoder did. */
		if (hdmi) {
			hdmi->vblank_pending = false;
			hdmi_output_stop(hdmi);
		}
		drm_crtc_vblank_off(crtc);
		poulsback_hdmi_pipe_stop(dev);
		return;
	}
	/* The mode set programmed nothing past the PLL. */
	if (hdmi && hdmi_held(hdmi)) {
		drm_dbg_kms(dev, "HDMI pipe B stays off: unit held in reset\n");
		return;
	}
	temp = REG_READ(HDMI_DPLL_CTRL);
	if (temp & HDMI_DPLL_PWRDN) {
		REG_WRITE(HDMI_DPLL_CTRL, temp & ~(HDMI_DPLL_PWRDN | HDMI_DPLL_RESET));
		REG_WRITE(HDMI_DPLL_CLK_ENABLE, REG_READ(HDMI_DPLL_CLK_ENABLE) | HDMI_DPLL_CLK_ON);
	}
	udelay(150);
	temp = REG_READ(PIPEBCONF);
	if (!(temp & PIPEACONF_ENABLE))
		REG_WRITE(PIPEBCONF, temp | PIPEACONF_ENABLE);
	temp = REG_READ(PCH_PIPEBCONF);
	if (!(temp & PIPEACONF_ENABLE))
		REG_WRITE(PCH_PIPEBCONF, temp | PIPEACONF_ENABLE);
	gma_wait_for_vblank(dev);
	temp = REG_READ(DSPBCNTR);
	if (!(temp & DISPLAY_PLANE_ENABLE) && gma_crtc_plane_shown(crtc)) {
		REG_WRITE(DSPBCNTR, temp | DISPLAY_PLANE_ENABLE);
		REG_WRITE(DSPBSURF, REG_READ(DSPBSURF));
	}
	gma_crtc_load_lut(crtc);
	/* Pipe B's frame counter keeps its old value until the output runs, then starts from 0,
	 * which DRM would read as a wrap of 2^24 frames. The encoder's DPMS on turns the vblank on
	 * once it runs. */
	if (hdmi)
		hdmi->vblank_pending = true;
	else
		drm_crtc_vblank_on(crtc);
}

void poulsback_hdmi_output_init(struct drm_device *dev)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;
	struct drm_connector *connector;

	if (!hdmi)
		return;
	connector = &hdmi->connector.base;
	if (drm_connector_init_with_ddc(dev, connector, &hdmi_connector_funcs,
					DRM_MODE_CONNECTOR_HDMIA, &hdmi->ddc))
		return;
	if (drm_simple_encoder_init(dev, &hdmi->encoder.base, DRM_MODE_ENCODER_TMDS)) {
		drm_connector_cleanup(connector);
		return;
	}
	gma_connector_attach_encoder(&hdmi->connector, &hdmi->encoder);
	hdmi->encoder.type = INTEL_OUTPUT_HDMI;
	drm_encoder_helper_add(&hdmi->encoder.base, &hdmi_encoder_helper_funcs);
	drm_connector_helper_add(connector, &hdmi_connector_helper_funcs);
	connector->polled = DRM_CONNECTOR_POLL_HPD;
	connector->interlace_allowed = false;
	connector->doublescan_allowed = false;
	hdmi->output = true;
	/* The IRQ's postinstall ran before the mode config and found no output. */
	poulsback_hdmi_hotplug_enable(dev, true);
}

/* Whether cs routes the HDMI connector to a unit held for the boot. Not a mode set's reset or
 * system sleep, which also set resetting: a commit waits for those. */
bool poulsback_hdmi_pipe_held(struct drm_crtc *crtc, const struct drm_crtc_state *cs)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(crtc->dev)->hdmi;

	return hdmi && READ_ONCE(hdmi->output) && READ_ONCE(hdmi->pinned) &&
	       cs->connector_mask & drm_connector_mask(&hdmi->connector.base);
}

/* In the GPU's IRQ handler, for the display IIR's bit 17. */
int poulsback_hdmi_hotplug(struct drm_device *dev)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;
	bool hpd;

	if (!hdmi)
		return 0;
	spin_lock(&hdmi->hicr_lock);
	hpd = !hdmi->resetting && (ioread32(hdmi->regs + POULSBACK_HDMI_HISR) & HDMI_HPD) != 0;
	if (hpd)
		iowrite32(HDMI_HPD, hdmi->regs + POULSBACK_HDMI_HISR);
	spin_unlock(&hdmi->hicr_lock);
	/* Without an output the edge is only acknowledged. */
	if (hpd && READ_ONCE(hdmi->output))
		schedule_work(&hdmi->hotplug);
	return hpd;
}

/* The function's own shared line: a latched HISR bit that HICR enables holds it (HW-GMA600-012).
 * I2C bits latch only while enabled, so the handler saves those it finds for the transfer's poll and
 * masks their enables alone: another may latch before the poll enables them again. */
static irqreturn_t hdmi_irq(int irq, void *arg)
{
	struct poulsback_hdmi *hdmi = arg;
	u32 hicr, pending;

	spin_lock(&hdmi->hicr_lock);
	/* A read of the unit in reset coincided with a machine stop (HW-GMA600-012). */
	if (hdmi->resetting) {
		spin_unlock(&hdmi->hicr_lock);
		return IRQ_NONE;
	}
	hicr = ioread32(hdmi->regs + POULSBACK_HDMI_HICR);
	pending = ioread32(hdmi->regs + POULSBACK_HDMI_HISR);
	/* All ones: the function does not answer; never claim the line. */
	if (hicr == ~0u || pending == ~0u) {
		spin_unlock(&hdmi->hicr_lock);
		return IRQ_NONE;
	}
	pending &= hicr & (HDMI_HPD | POULSBACK_HDMI_I2C_BITS);
	if (pending & POULSBACK_HDMI_I2C_BITS) {
		hdmi->i2c_seen |= pending & POULSBACK_HDMI_I2C_BITS;
		iowrite32(hicr & ~(pending & POULSBACK_HDMI_I2C_BITS),
			  hdmi->regs + POULSBACK_HDMI_HICR);
	}
	if (pending & HDMI_HPD)
		iowrite32(HDMI_HPD, hdmi->regs + POULSBACK_HDMI_HISR);
	spin_unlock(&hdmi->hicr_lock);
	if (pending & HDMI_HPD && READ_ONCE(hdmi->output))
		schedule_work(&hdmi->hotplug);
	return pending ? IRQ_HANDLED : IRQ_NONE;
}

/* Leaves the line quiet for whoever owns it next. */
static void hdmi_irq_quiet(struct poulsback_hdmi *hdmi)
{
	unsigned long flags;

	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	if (!hdmi->resetting) {
		iowrite32(0, hdmi->regs + POULSBACK_HDMI_HICR);
		iowrite32(HDMI_HPD | POULSBACK_HDMI_I2C_BITS, hdmi->regs + POULSBACK_HDMI_HISR);
	}
	hdmi->i2c_enable = 0;
	hdmi->i2c_seen = 0;
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
}

static void hdmi_irq_release(struct poulsback_hdmi *hdmi)
{
	hdmi_irq_quiet(hdmi);
	if (hdmi->irq)
		free_irq(hdmi->irq, hdmi);
	hdmi->irq = 0;
}

void poulsback_hdmi_hotplug_enable(struct drm_device *dev, bool on)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	unsigned long flags;
	u32 hicr;

	if (!hdmi || !hdmi->output)
		return;
	spin_lock_irqsave(&hdmi->hicr_lock, flags);
	if (!hdmi->resetting) {
		hicr = ioread32(hdmi->regs + POULSBACK_HDMI_HICR);
		iowrite32(HDMI_HPD, hdmi->regs + POULSBACK_HDMI_HISR);
		iowrite32(on ? hicr | HDMI_HPD : hicr & ~HDMI_HPD,
			  hdmi->regs + POULSBACK_HDMI_HICR);
	}
	spin_unlock_irqrestore(&hdmi->hicr_lock, flags);
}

static void hdmi_hotplug_run(struct poulsback_hdmi *hdmi)
{
	struct drm_device *dev = hdmi->dev;
	bool pinned = READ_ONCE(hdmi->pinned), is_hdmi, running;
	u32 hsr;

	/* The display user lets system sleep's prepare drain this work. A unit held for the boot
	 * reads all ones, no sink, which the clients learn here. */
	if ((hdmi_held(hdmi) && !pinned) || gma_display_get(dev))
		return;
	hsr = hdmi_hsr(hdmi);
	if (hsr == ~0u || !(hsr & HDMI_HSR_HPD)) {
		hdmi_audio_stop(hdmi);
		drm_helper_hpd_irq_event(dev);
		gma_display_put(dev);
		return;
	}
	drm_helper_hpd_irq_event(dev);
	/* A console keeps its mode, so no mode set brings back the audio of a sink that returns.
	 * The probe comes first, for the ELD. */
	mutex_lock(&dev->mode_config.mutex);
	drm_helper_probe_single_connector_modes(&hdmi->connector.base, dev->mode_config.max_width,
						dev->mode_config.max_height);
	is_hdmi = hdmi->connector.base.display_info.is_hdmi;
	mutex_unlock(&dev->mode_config.mutex);
	mutex_lock(&hdmi->audio_lock);
	running = hdmi->on && !hdmi_held(hdmi) && !(REG_READ(HDMI_DPLL_CTRL) & HDMI_DPLL_PWRDN);
	/* A sink that changes between HDMI and DVI needs another output word: a DVI sink gets no
	 * data islands. With the output off only the word is kept, for DPMS on. */
	if (hdmi->mode.clock) {
		u32 video =
			poulsback_hdmi_video_word(hdmi->mode.flags & DRM_MODE_FLAG_PHSYNC,
						  hdmi->mode.flags & DRM_MODE_FLAG_PVSYNC, is_hdmi);

		if (video != hdmi->video && running)
			hdmi_audio_off(hdmi);
		if (video != hdmi->video) {
			hdmi->video = video;
			if (running) {
				hdmi_infoframes(hdmi, &hdmi->mode);
				iowrite32(video, hdmi->regs + HDMI_VIDEO);
			}
		}
	}
	if (running) {
		/* Two plugs the work saw as one edge: another sink's ELD. */
		if (hdmi->audio && memcmp(hdmi->eld_sent, hdmi->eld, sizeof(hdmi->eld)))
			hdmi_audio_off(hdmi);
		hdmi_audio_on(hdmi);
	}
	mutex_unlock(&hdmi->audio_lock);
	gma_display_put(dev);
}

/* Waits for a queued or running hotplug: once the polling ended, none after it reaches a client,
 * so none lights an output. */
void poulsback_hdmi_hotplug_flush(struct drm_device *dev)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	if (hdmi)
		flush_work(&hdmi->hotplug);
}

/* After the device's logical removal the work must not touch it. */
static void hdmi_hotplug_work(struct work_struct *work)
{
	struct poulsback_hdmi *hdmi = container_of(work, struct poulsback_hdmi, hotplug);
	int idx;

	if (!drm_dev_enter(hdmi->dev, &idx))
		return;
	hdmi_hotplug_run(hdmi);
	drm_dev_exit(idx);
}

/* The structure embeds the connector and encoder, which the managed mode config destroys at the
 * device's release; it is drmm memory, allocated before the mode config and so freed after it. */
static void hdmi_unbind(struct poulsback_hdmi *hdmi)
{
	if (hdmi->gpio)
		iounmap(hdmi->gpio);
	if (hdmi->aud)
		pci_iounmap(hdmi->pdev, hdmi->aud);
	if (hdmi->regs)
		pci_iounmap(hdmi->pdev, hdmi->regs);
	pci_disable_device(hdmi->pdev);
	pci_dev_put(hdmi->pdev);
}

static int hdmi_setup_failed(struct poulsback_hdmi *hdmi, int ret)
{
	hdmi_unbind(hdmi);
	drmm_kfree(hdmi->dev, hdmi);
	return ret;
}

int poulsback_hdmi_setup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = pci_get_device(PCI_VENDOR_ID_INTEL, HDMI_DEVICE, NULL);
	struct poulsback_hdmi *hdmi;
	int ret;

	if (!pdev)
		return 0;
	hdmi = drmm_kzalloc(dev, sizeof(*hdmi), GFP_KERNEL);
	if (!hdmi) {
		pci_dev_put(pdev);
		return POULSBACK_ERRSITE(-ENOMEM);
	}
	hdmi->dev = dev;
	hdmi->pdev = pdev;
	spin_lock_init(&hdmi->hicr_lock);
	spin_lock_init(&hdmi->aud_lock);
	mutex_init(&hdmi->audio_lock);
	INIT_WORK(&hdmi->hotplug, hdmi_hotplug_work);
	INIT_DELAYED_WORK(&hdmi->audio_packets, hdmi_audio_packets);
	ret = pci_enable_device(pdev);
	if (ret) {
		pci_dev_put(pdev);
		drmm_kfree(dev, hdmi);
		return POULSBACK_ERRSITE(ret);
	}
	hdmi->regs = pci_iomap(pdev, 0, 0);
	hdmi->gpio = ioremap(HDMI_GPIO_PAGE, PAGE_SIZE);
	if (!hdmi->regs || !hdmi->gpio)
		return hdmi_setup_failed(hdmi, POULSBACK_ERRSITE(-ENOMEM));
	/* Without the I/O BAR the output has no audio. */
	if (pci_resource_flags(pdev, 1) & IORESOURCE_IO &&
	    pci_resource_len(pdev, 1) >= HDMI_AUD_BAR_LEN)
		hdmi->aud = pci_iomap(pdev, 1, 0);
	hdmi->ddc.owner = THIS_MODULE;
	hdmi->ddc.algo = &hdmi_ddc_algorithm;
	hdmi->ddc.dev.parent = &pdev->dev;
	strscpy(hdmi->ddc.name, "poulsback hdmi ddc", sizeof(hdmi->ddc.name));
	i2c_set_adapdata(&hdmi->ddc, hdmi);
	/* Firmware or an earlier load may have left enables and latched bits, which would hold the
	 * shared line. The handler is in place before the DDC adapter can start a transfer. Without
	 * a line the hotplug relies on the GPU's IIR. */
	hdmi_irq_quiet(hdmi);
	if (pdev->irq && !request_irq(pdev->irq, hdmi_irq, IRQF_SHARED, "poulsback hdmi", hdmi))
		hdmi->irq = pdev->irq;
	ret = i2c_add_adapter(&hdmi->ddc);
	if (ret) {
		hdmi_irq_release(hdmi);
		return hdmi_setup_failed(hdmi, POULSBACK_ERRSITE(ret));
	}
	dev_priv->hdmi = hdmi;
	return 0;
}

/* The PCI core saves this bit with the command word and restores it ahead of the interrupts'
 * return, so a unit the firmware left latched after a power cut (HW-GMA600-012) cannot hold the
 * shared line before the resume clears its enables. Cleared only if sleep set it. */
static void hdmi_intx(struct poulsback_hdmi *hdmi, bool open)
{
	u16 cmd;

	if (open) {
		if (hdmi->intx_closed)
			pci_intx(hdmi->pdev, 1);
		hdmi->intx_closed = false;
		return;
	}
	if (pci_read_config_word(hdmi->pdev, PCI_COMMAND, &cmd) || cmd == U16_MAX ||
	    (cmd & PCI_COMMAND_INTX_DISABLE))
		return;
	pci_intx(hdmi->pdev, 0);
	hdmi->intx_closed = true;
}

/* The unit is held across system sleep, so no path reads it while the platform may cut its power. A
 * unit already held by a failed reset stays held. */
void poulsback_hdmi_sleep(struct drm_device *dev, bool sleep)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	if (!hdmi)
		return;
	if (!sleep) {
		if (hdmi->sleeping) {
			hdmi->sleeping = false;
			hdmi_reset_end(hdmi);
			/* Firmware may have left its enables; the IRQ's postinstall sets the HPD
			 * one. */
			hdmi_irq_quiet(hdmi);
		}
		hdmi_intx(hdmi, true);
		return;
	}
	/* The line closed first: no interrupt queues the work after its cancel. */
	if (!hdmi_held(hdmi)) {
		hdmi_reset_begin(hdmi);
		hdmi->sleeping = true;
	}
	hdmi_intx(hdmi, false);
	cancel_work_sync(&hdmi->hotplug);
	hdmi_audio_stop(hdmi);
}

/* Holds the unit for the overlay's display island cycle. The caller has master_mutex and the
 * modeset locks, which the hotplug work takes, so there is no sync cancel: a running work refuses
 * the cycle (-EBUSY), and the closed display gate refuses a new one. The end enables the HPD again,
 * and the caller then probes for an edge the gate refused. A unit held for the boot is left
 * alone. */
int poulsback_hdmi_cycle(struct drm_device *dev, bool begin)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	if (!hdmi)
		return 0;
	if (begin) {
		if (hdmi_held(hdmi))
			return 0;
		hdmi_reset_begin(hdmi);
		hdmi->sleeping = true;
		cancel_work(&hdmi->hotplug);
		if (!(work_busy(&hdmi->hotplug) & WORK_BUSY_RUNNING))
			return 0;
		poulsback_hdmi_cycle(dev, false);
		return POULSBACK_REFUSE(-EBUSY);
	}
	if (hdmi->sleeping) {
		hdmi->sleeping = false;
		hdmi_reset_end(hdmi);
		hdmi_irq_quiet(hdmi);
		poulsback_hdmi_hotplug_enable(dev, true);
	}
	return 0;
}

/* The display gate refused the hotplug work, whose edge was acknowledged, so the connector is
 * probed again. */
void poulsback_hdmi_reprobe(struct drm_device *dev)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	if (hdmi && READ_ONCE(hdmi->output) && !hdmi_held(hdmi))
		schedule_work(&hdmi->hotplug);
}

/* After the IRQ is gone and before the mode config: no probe may run on a connector being
 * destroyed, and the codec loses the ELD. */
void poulsback_hdmi_quiesce(struct drm_device *dev)
{
	struct poulsback_hdmi *hdmi = to_drm_psb_private(dev)->hdmi;

	if (!hdmi)
		return;
	hdmi_irq_release(hdmi);
	cancel_work_sync(&hdmi->hotplug);
	hdmi_audio_stop(hdmi);
}

/* Before the managed mode config destroys the connector and encoder. */
void poulsback_hdmi_teardown(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct poulsback_hdmi *hdmi = dev_priv->hdmi;

	if (!hdmi)
		return;
	hdmi_irq_release(hdmi);
	dev_priv->hdmi = NULL;
	/* psb_driver_unload closed the transfers; the PCI shutdown keeps the adapter. */
	if (!dev_priv->poulsback_shut_down)
		i2c_del_adapter(&hdmi->ddc);
	hdmi_unbind(hdmi);
}
