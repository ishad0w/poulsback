/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Oak Trail HDMI mode, InfoFrame and ELD arithmetic (HW-GMA600-013, -014). No device access. The
 * PLL limits are those of Linux gma500's oaktrail_hdmi.c (MIT, Intel). */
#ifndef POULSBACK_HDMI_MODE_H
#define POULSBACK_HDMI_MODE_H

#ifdef __KERNEL__
#include <linux/math64.h>
#include <linux/types.h>
/* 32-bit kernels have no 64-bit division operator. */
#define POULSBACK_HDMI_DIV64(n, d) div64_u64((n), (d))
#else
#include <stdbool.h>
#include <stdint.h>
#define POULSBACK_HDMI_DIV64(n, d) ((n) / (d))
#endif

/* VCO = 25 MHz * nf / nr; the TMDS bit clock (ten times the pixel clock) = VCO / np. */
#define POULSBACK_HDMI_REF_KHZ 25000u
#define POULSBACK_HDMI_VCO_MIN_KHZ 320000u
#define POULSBACK_HDMI_VCO_MAX_KHZ 1650000u
#define POULSBACK_HDMI_CLOCK_MIN_KHZ 25000u
#define POULSBACK_HDMI_CLOCK_MAX_KHZ 165000u /* single-link TMDS */

struct poulsback_hdmi_pll {
	uint32_t np, nr, nf;
};

/* The divisors closest to clock_khz; of equal errors the highest VCO wins, then the smallest nr.
 * False when no VCO is in range. */
static inline bool poulsback_hdmi_pll_find(uint32_t clock_khz, struct poulsback_hdmi_pll *best)
{
	uint64_t target = (uint64_t)clock_khz * 10, best_err = ~(uint64_t)0;
	uint32_t np, nr;

	for (np = 15; np >= 1; np--) {
		uint64_t vco = target * np;

		if (vco < POULSBACK_HDMI_VCO_MIN_KHZ || vco > POULSBACK_HDMI_VCO_MAX_KHZ)
			continue;
		for (nr = 1; nr <= 64; nr++) {
			uint64_t nf = POULSBACK_HDMI_DIV64(vco * nr + POULSBACK_HDMI_REF_KHZ / 2,
							   POULSBACK_HDMI_REF_KHZ);
			uint64_t got, err;

			if (nf < 2 || nf > 4095)
				continue;
			/* got and target in kHz * nr */
			got = (uint64_t)POULSBACK_HDMI_REF_KHZ * nf;
			err = got > vco * nr ? got - vco * nr : vco * nr - got;
			err = POULSBACK_HDMI_DIV64(err * 1000000, vco * nr); /* parts per million */
			if (err < best_err) {
				best_err = err;
				best->np = np;
				best->nr = nr;
				best->nf = (uint32_t)nf;
			}
		}
	}
	return best_err != ~(uint64_t)0;
}

/* HDMI_VIDEO_REG */
#define POULSBACK_HDMI_VIDEO_ENABLE 0x80u
#define POULSBACK_HDMI_VIDEO_VSYNC_HIGH 0x10u
#define POULSBACK_HDMI_VIDEO_HSYNC_HIGH 0x08u
#define POULSBACK_HDMI_VIDEO_HDMI 0x01u

static inline uint32_t poulsback_hdmi_video_word(bool phsync, bool pvsync, bool hdmi)
{
	return POULSBACK_HDMI_VIDEO_ENABLE | (pvsync ? POULSBACK_HDMI_VIDEO_VSYNC_HIGH : 0) |
	       (phsync ? POULSBACK_HDMI_VIDEO_HSYNC_HIGH : 0) |
	       (hdmi ? POULSBACK_HDMI_VIDEO_HDMI : 0);
}

/* Pipe B runs from the 200 MHz display clock and the HDMI transcoder from the PLL, so the pipe's
 * HTOTAL is in display clock units; its active width stays in pixels. */
static inline uint32_t poulsback_hdmi_pipe_htotal(uint32_t htotal, uint32_t hdisplay,
						  uint32_t clock_khz)
{
	uint32_t scaled =
		(uint32_t)POULSBACK_HDMI_DIV64((uint64_t)(htotal - 1) * 200000u, clock_khz);

	return (scaled & 0x1fff) << 16 | ((hdisplay - 1) & 0x1fff);
}

/* HTOTAL has 13 bits, so a line rate below about 24.4 kHz does not fit (720p at 24, 25 or 30
 * Hz). */
static inline int poulsback_hdmi_pipe_htotal_fits(uint32_t htotal, uint32_t clock_khz)
{
	return htotal >= 1 && clock_khz &&
	       POULSBACK_HDMI_DIV64((uint64_t)(htotal - 1) * 200000u, clock_khz) <= 0x1fff;
}

/* A data island slot: the 3 header bytes in dword 0, the checksum and payload from dword 1,
 * little-endian. frame is the packed InfoFrame of len bytes. */
#define POULSBACK_HDMI_DIP_DWORDS 8u

static inline bool poulsback_hdmi_dip_pack(const uint8_t *frame, unsigned int len,
					   uint32_t words[POULSBACK_HDMI_DIP_DWORDS])
{
	unsigned int i;

	if (len < 4 || len > 3 + 4 * (POULSBACK_HDMI_DIP_DWORDS - 1))
		return false;
	for (i = 0; i < POULSBACK_HDMI_DIP_DWORDS; i++)
		words[i] = 0;
	for (i = 0; i < 3; i++)
		words[0] |= (uint32_t)frame[i] << (8 * i);
	for (i = 3; i < len; i++)
		words[1 + (i - 3) / 4] |= (uint32_t)frame[i] << (8 * ((i - 3) % 4));
	return true;
}

/* AUD_CONFIG[19:16]: the N/CTS pixel clock code, the index of the mode's clock in this list
 * (HW-GMA600-014); 25.2 MHz (1) for any other clock. */
static inline uint32_t poulsback_hdmi_audio_clock(uint32_t clock_khz)
{
	static const uint32_t khz[] = {25175, 25200, 27000, 27027,  54000,
				       54054, 74176, 74250, 148352, 148500};
	uint32_t i;

	for (i = 0; i < sizeof(khz) / sizeof(khz[0]); i++)
		if (khz[i] == clock_khz)
			return i;
	return 1;
}

/* HCR[10:8] for audio by progressive mode (HW-GMA600-014, its stray low bits masked off); hz 0
 * matches any rate, and a mode not listed gets 0x400. */
#define POULSBACK_HDMI_HCR_AUDIO_MASK 0x700u

static inline uint32_t poulsback_hdmi_hcr_audio(uint32_t hdisplay, uint32_t vdisplay,
						uint32_t vrefresh)
{
	static const struct {
		uint16_t h, v, hz, hcr;
	} table[] = {
		{640, 480, 0, 0x000},	 /* HW-GMA600-014 */
		{720, 400, 0, 0x000},	 /* HW-GMA600-014 */
		{720, 480, 0, 0x000},	 /* HW-GMA600-014 */
		{720, 576, 0, 0x000},	 /* HW-GMA600-014 */
		{800, 600, 0, 0x100},	 /* HW-GMA600-014 */
		{1440, 480, 60, 0x200},	 /* HW-GMA600-014 */
		{1920, 1080, 30, 0x200}, /* HW-GMA600-014 */
		{1920, 1080, 60, 0x200}, /* HW-GMA600-014 */
		{1024, 768, 0, 0x300},	 /* HW-GMA600-014 */
		{1280, 720, 60, 0x400},	 /* HW-GMA600-014 */
		{1280, 1024, 60, 0x400}, /* HW-GMA600-014 */
		{1280, 1080, 60, 0x400}, /* HW-GMA600-014 */
		{1920, 1080, 50, 0x400}, /* HW-GMA600-014 */
		{1280, 720, 50, 0x600},	 /* HW-GMA600-014 */
		{1280, 960, 60, 0x600},	 /* HW-GMA600-014 */
		{1360, 768, 60, 0x600},	 /* HW-GMA600-014 */
		{1440, 900, 60, 0x600},	 /* HW-GMA600-014 */
		{1680, 1050, 60, 0x600}, /* HW-GMA600-014 */
		{1920, 1080, 24, 0x600}, /* HW-GMA600-014 */
		{1920, 1080, 25, 0x600}, /* HW-GMA600-014 */
	};
	uint32_t i;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (table[i].h == hdisplay && table[i].v == vdisplay &&
		    (!table[i].hz || table[i].hz == vrefresh))
			return table[i].hcr;
	return 0x400;
}

/* Fits an ELD into cap bytes (a multiple of 4) by dropping its last SADs; out is zero-padded to
 * cap. Returns the fitted length, or 0 when eld is not valid or no SAD fits. In the ELD, byte 2 is
 * the baseline length in dwords, byte 4 [4:0] the monitor name length and byte 5 [7:4] the SAD
 * count; the SADs follow 16 fixed baseline bytes and the name. */
#define POULSBACK_HDMI_ELD_MAX 48u

static inline uint32_t poulsback_hdmi_eld_fit(const uint8_t *eld, uint32_t len, uint32_t cap,
					      uint8_t *out)
{
	uint32_t size, keep, sads, i;

	if (cap > POULSBACK_HDMI_ELD_MAX)
		return 0;
	for (i = 0; i < cap; i++)
		out[i] = 0;
	if (len < 20)
		return 0;
	size = 4 + 4 * (uint32_t)eld[2];
	keep = 20 + (eld[4] & 0x1fu);
	sads = eld[5] >> 4;
	if (size > len || keep + 3 * sads > size || !sads)
		return 0;
	if (size <= cap) {
		for (i = 0; i < size; i++)
			out[i] = eld[i];
		return size;
	}
	if (keep + 3 > cap)
		return 0;
	if (sads > (cap - keep) / 3)
		sads = (cap - keep) / 3;
	for (i = 0; i < keep + 3 * sads; i++)
		out[i] = eld[i];
	size = (keep + 3 * sads + 3) / 4 * 4;
	out[2] = (uint8_t)((size - 4) / 4);
	out[5] = (uint8_t)((eld[5] & 0x0fu) | sads << 4);
	return size;
}

#endif
