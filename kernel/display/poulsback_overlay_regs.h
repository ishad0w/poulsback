/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The display overlay's register image (docs/internals/kernel/overlay.md, HW-OVL-001..005): the
 * 0x700 bytes one update loads at the bound pipe's vblank. Poulsbo takes EMGD's PLB overlay values
 * but for the colour defaults, Oak Trail psb_video's, Tunnel Creek Poulsbo's with its own picture
 * addresses, fetch counts, key mask and vertical tables (HW-TNC-016), Cedarview Oak Trail's but for
 * OCONFIG. No device access. */
#ifndef POULSBACK_OVERLAY_REGS_H
#define POULSBACK_OVERLAY_REGS_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef int32_t s32;
typedef long long s64;
#endif

/* The plane's largest source (HW-OVL-003, -006). POULSBACK_OVERLAY_MAX_* and POULSBACK_PBS1_MAX_*
 * in src/xorg carry the YUV pair and must stay equal. */
#define POULSBACK_OVL_SRC_MAX_W 1920u
#define POULSBACK_OVL_SRC_MAX_H 1088u
#define POULSBACK_OVL_SRC_MAX_W_RGB 960u
#define POULSBACK_OVL_SRC_MAX_H_RGB 1080u

/* Byte offsets in the image (HW-OVL-002). */
#define POULSBACK_OVL_OBUF_0Y 0x00
#define POULSBACK_OVL_OBUF_1Y 0x04
#define POULSBACK_OVL_OBUF_0U 0x08
#define POULSBACK_OVL_OBUF_0V 0x0c
#define POULSBACK_OVL_OBUF_1U 0x10
#define POULSBACK_OVL_OBUF_1V 0x14
#define POULSBACK_OVL_OSTRIDE 0x18
#define POULSBACK_OVL_YRGB_VPH 0x1c
#define POULSBACK_OVL_UV_VPH 0x20
#define POULSBACK_OVL_HORZ_PH 0x24
#define POULSBACK_OVL_INIT_PHS 0x28
#define POULSBACK_OVL_DWINPOS 0x2c
#define POULSBACK_OVL_DWINSZ 0x30
#define POULSBACK_OVL_SWIDTH 0x34
#define POULSBACK_OVL_SWIDTHSW 0x38
#define POULSBACK_OVL_SHEIGHT 0x3c
#define POULSBACK_OVL_YRGBSCALE 0x40
#define POULSBACK_OVL_UVSCALE 0x44
#define POULSBACK_OVL_OCLRC0 0x48
#define POULSBACK_OVL_OCLRC1 0x4c
#define POULSBACK_OVL_DCLRKV 0x50
#define POULSBACK_OVL_DCLRKM 0x54
#define POULSBACK_OVL_SCLRKVH 0x58
#define POULSBACK_OVL_SCLRKVL 0x5c
#define POULSBACK_OVL_SCLRKM 0x60
#define POULSBACK_OVL_OCONFIG 0x64
#define POULSBACK_OVL_OCMD 0x68
/* Tunnel Creek: each picture's page; OBUF_* then holds the bytes from there (HW-TNC-016). In the
 * order of OBUF_0Y..1V. */
#define POULSBACK_OVL_OSTART_0Y 0x70
#define POULSBACK_OVL_OSTART_0U 0x78
#define POULSBACK_OVL_UVSCALEV 0xa4
#define POULSBACK_OVL_Y_VCOEFS 0x200
#define POULSBACK_OVL_Y_HCOEFS 0x300
#define POULSBACK_OVL_UV_VCOEFS 0x500 /* HW-OVL-002 */
#define POULSBACK_OVL_UV_HCOEFS 0x600
#define POULSBACK_OVL_IMAGE_BYTES 0x700

#define POULSBACK_OVL_OCMD_ENABLE 0x1u
#define POULSBACK_OVL_OCMD_BUFFER1 0x4u
#define POULSBACK_OVL_OCONFIG_PIPE_B (1u << 18)
#define POULSBACK_OVL_PHASES 17u

enum poulsback_overlay_chip {
	POULSBACK_OVERLAY_NONE, /* no overlay plane */
	POULSBACK_OVERLAY_POULSBO,
	POULSBACK_OVERLAY_OAKTRAIL,
	POULSBACK_OVERLAY_TUNNEL_CREEK,
	POULSBACK_OVERLAY_CEDARVIEW,
};

/* Memory layouts: NV12's plane 1 interleaves CbCr; YUV420's planes 1 and 2 are Cb and Cr, YVU420's
 * Cr and Cb. */
enum poulsback_overlay_format {
	POULSBACK_OVERLAY_NV12,
	POULSBACK_OVERLAY_YUYV,
	POULSBACK_OVERLAY_UYVY,
	POULSBACK_OVERLAY_YUV420,
	POULSBACK_OVERLAY_YVU420,
	/* B, G, R, X bytes: EMGD programs it (OCMD 0x400, the converter bypassed) though its
	 * admission list is YUV only (HW-OVL-006). */
	POULSBACK_OVERLAY_XRGB8888,
};

/* Cedarview: the display clock's code, in bits 7:4, and the highest dot clock in kHz that it allows. */
#define POULSBACK_OVL_DISPLAY_CLOCK 0x20c8
u32 poulsback_overlay_max_clock(u32 display_clock);

static inline bool poulsback_overlay_rgb(enum poulsback_overlay_format format)
{
	return format == POULSBACK_OVERLAY_XRGB8888;
}

/* base: each plane's first byte as a display GTT address; pitch[0] luma or packed, pitch[1]
 * chroma. */
struct poulsback_overlay_source {
	enum poulsback_overlay_format format;
	u32 base[3], pitch[2];
	u32 x, y, width, height;
	/* The converter's matrix for a YUV source; BT.601 when false. */
	bool bt709;
};

/* In the mode's pixels; pipe 0 is A. */
struct poulsback_overlay_dest {
	u32 x, y, width, height, pipe;
};

enum poulsback_overlay_refusal {
	POULSBACK_OVERLAY_OK,
	POULSBACK_OVERLAY_SOURCE_SIZE,	/* below 4x4 or above the plane's largest source */
	POULSBACK_OVERLAY_SOURCE_ALIGN, /* odd origin, unaligned plane or bad pitch */
	POULSBACK_OVERLAY_DEST,		/* odd, below 2x2 or outside the mode */
	POULSBACK_OVERLAY_DOWNSCALE,	/* 4x or more on an axis */
	POULSBACK_OVERLAY_CLOCK, /* a dot clock of 340 MHz or more, or above the chip's own limit */
};

/* The colour controls (HW-OVL-005): brightness is a signed offset, contrast 0x40 and saturation
 * 0x80 are 1.0. Hue (OCLRC1 bits 26..16) stays 0. */
#define POULSBACK_OVL_BRIGHTNESS_MIN (-128)
#define POULSBACK_OVL_BRIGHTNESS_MAX 127
#define POULSBACK_OVL_CONTRAST_MAX 0x1ffu
#define POULSBACK_OVL_SATURATION_MAX 0x3ffu
struct poulsback_overlay_colour {
	s32 brightness;
	u32 contrast, saturation;
};

struct poulsback_overlay_image {
	u32 word[POULSBACK_OVL_IMAGE_BYTES / 4];
};

/* The limits of HW-OVL-003. */
enum poulsback_overlay_refusal poulsback_overlay_check(const struct poulsback_overlay_source *,
						       const struct poulsback_overlay_dest *,
						       u32 mode_width, u32 mode_height,
						       u32 clock_khz);
/* The image of a checked frame; the coefficient tables stay as they are. Both buffer pointer sets
 * are equal and buffer1 selects the active one. The overlay covers its window until
 * poulsback_overlay_set_key. */
void poulsback_overlay_build(struct poulsback_overlay_image *, enum poulsback_overlay_chip,
			     const struct poulsback_overlay_source *,
			     const struct poulsback_overlay_dest *, bool buffer1);
/* On a built image: the overlay shows only where the primary, of this colour depth (8, 15, 16, else
 * 24), has the pixel value. */
void poulsback_overlay_set_key(struct poulsback_overlay_image *, u32 pixel, u32 depth);
/* After poulsback_overlay_build, whose scales it reads. False if a coefficient does not fit its
 * encoding. */
bool poulsback_overlay_build_coefficients(struct poulsback_overlay_image *,
					  enum poulsback_overlay_chip,
					  const struct poulsback_overlay_source *,
					  const struct poulsback_overlay_dest *);
void poulsback_overlay_default_colour(enum poulsback_overlay_chip,
				      struct poulsback_overlay_colour *);
/* For a built YUV image, each field clamped to its range; an RGB image keeps build's neutral
 * words. */
void poulsback_overlay_set_colour(struct poulsback_overlay_image *,
				  const struct poulsback_overlay_colour *);
/* The image of a disabled overlay (the park load). */
void poulsback_overlay_build_off(struct poulsback_overlay_image *, enum poulsback_overlay_chip,
				 u32 pipe);
/* One filter table: 17 phases of a Hann-windowed sinc at cutoff_q16 (1.0 = 0x10000, at least 1.0),
 * each phase's sum exactly 1.0 after encoding. mantissa_bits is for the outer taps, centre_bits for
 * the centre one. */
bool poulsback_overlay_coefficients(u16 *table, u32 taps, u32 cutoff_q16, u32 mantissa_bits,
				    u32 centre_bits);

static inline u32 poulsback_overlay_word(const struct poulsback_overlay_image *image, u32 offset)
{
	return image->word[offset / 4];
}
#endif
