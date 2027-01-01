// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_overlay_regs.h"

#ifdef __KERNEL__
#include <linux/math64.h>
#include <linux/string.h>
/* 32-bit kernels have no 64-bit division operator. */
#define OVL_DIV(n, d) div64_s64((n), (d))
#define OVL_UDIV(n, d) div64_u64((n), (d))
#else
#include <string.h>
#define OVL_DIV(n, d) ((n) / (d))
#define OVL_UDIV(n, d) ((n) / (d))
#endif

/* OCMD source formats (HW-OVL-002). */
#define OCMD_YUV422 0x2000u
#define OCMD_UYVY 0x8000u
#define OCMD_NV12 0x2c00u
#define OCMD_YUV420 0x3000u
#define OCMD_RGB8888 0x400u /* HW-OVL-006 */
#define OCONFIG_THREE_LINES 0x1u
#define OCONFIG_CSC_BYPASS 0x10u
/* The converter's BT.709 matrix: Medfield's OVL_OCONFIG_CSC_MODE on the same register layout as Oak
 * Trail's, i915's OCONF_CSC_MODE_BT709 (set only on gen 4); measured on Poulsbo, Oak Trail
 * (HW-OVL-005) and Tunnel Creek (HW-TNC-016). */
#define OCONFIG_CSC_BT709 0x20u
/* Unity contrast and saturation, no offset. */
#define OCLRC0_RGB 0x01000000u
#define OCLRC1_RGB 0x80u
/* Oak Trail's 8-bit colour output and IEP bypass. On Cedarview both bits are reserved. */
#define OCONFIG_OAKTRAIL ((1u << 3) | (1u << 27))
/* Bit 31 enables the compare, set low bits are ignored. */
#define DCLRKM_ENABLE 0x80000000u
#define DCLRKM_ANY 0x00ffffffu
/* Tunnel Creek's picture addresses are split at a page (HW-TNC-016). */
#define OSTART_MASK 0xfffff000u

static void put(struct poulsback_overlay_image *image, u32 offset, u32 value)
{
	image->word[offset / 4] = value;
}

/* Oak Trail and Cedarview: always two line buffers, with the scales, phases, tables and colours that
 * go with them. */
static bool two_lines(enum poulsback_overlay_chip chip)
{
	return chip == POULSBACK_OVERLAY_OAKTRAIL || chip == POULSBACK_OVERLAY_CEDARVIEW;
}

static bool packed(enum poulsback_overlay_format format)
{
	return format == POULSBACK_OVERLAY_YUYV || format == POULSBACK_OVERLAY_UYVY;
}

static bool single(enum poulsback_overlay_format format)
{
	return packed(format) || poulsback_overlay_rgb(format);
}

static u32 bytes_per_pixel(enum poulsback_overlay_format format)
{
	return poulsback_overlay_rgb(format) ? 4 : packed(format) ? 2 : 1;
}

/* 4:2:2 halves the width, 4:2:0 both axes; RGB neither (EMGD runs the chroma path at the luma's
 * size). */
static u32 chroma_shift_x(enum poulsback_overlay_format format)
{
	return poulsback_overlay_rgb(format) ? 0 : 1;
}

static u32 chroma_shift_y(enum poulsback_overlay_format format)
{
	return single(format) ? 0 : 1;
}

/* Poulsbo and Tunnel Creek: three line buffers up to 1024 planar, 1280 packed or 640 RGB pixels
 * wide and 1080 lines, else two up to 1920x1088 (960x1080 RGB; EMGD's table). */
static bool three_lines(enum poulsback_overlay_chip chip, const struct poulsback_overlay_source *s)
{
	u32 max = packed(s->format) ? 1280u : 1024u; /* HW-OVL-002 */

	if (poulsback_overlay_rgb(s->format))
		max = 640u; /* HW-OVL-006 */
	return !two_lines(chip) && s->height <= 1080 && s->width <= max;
}

/* 90 % of the display clock; a code that is not known counts as the slowest. */
u32 poulsback_overlay_max_clock(u32 display_clock)
{
	static const u16 mhz[] = {160, 200, 267, 320, 356, 400};
	u32 code = (display_clock >> 4) & 0xf;

	return mhz[code < sizeof(mhz) / sizeof(mhz[0]) ? code : 0] * 900u;
}

enum poulsback_overlay_refusal poulsback_overlay_check(const struct poulsback_overlay_source *s,
						       const struct poulsback_overlay_dest *d,
						       u32 mode_width, u32 mode_height,
						       u32 clock_khz)
{
	u32 i, planes = s->format == POULSBACK_OVERLAY_NV12 ? 2 : single(s->format) ? 1 : 3;
	bool rgb = poulsback_overlay_rgb(s->format);

	if (clock_khz >= 340000)
		return POULSBACK_OVERLAY_CLOCK;
	if (s->width < 4 || s->height < 4 ||
	    s->width > (rgb ? POULSBACK_OVL_SRC_MAX_W_RGB : POULSBACK_OVL_SRC_MAX_W) ||
	    s->height > (rgb ? POULSBACK_OVL_SRC_MAX_H_RGB : POULSBACK_OVL_SRC_MAX_H))
		return POULSBACK_OVERLAY_SOURCE_SIZE;
	if ((s->x & 1) || (!single(s->format) && (s->y & 1)))
		return POULSBACK_OVERLAY_SOURCE_ALIGN;
	for (i = 0; i < (planes > 1 ? 2u : 1u); i++)
		if (!s->pitch[i] || s->pitch[i] % 64 || s->pitch[i] > 8192)
			return POULSBACK_OVERLAY_SOURCE_ALIGN;
	if ((d->x | d->y | d->width | d->height) & 1 || d->width < 2 || d->height < 2 ||
	    d->x + d->width > mode_width || d->y + d->height > mode_height)
		return POULSBACK_OVERLAY_DEST;
	if (s->width >= 4 * d->width || s->height >= 4 * d->height)
		return POULSBACK_OVERLAY_DOWNSCALE;
	return POULSBACK_OVERLAY_OK;
}

/* 64-byte units touched, as twice that less one, in the field's units of four (HW-OVL-002); Tunnel
 * Creek takes twice that whole (HW-TNC-016). A line's last bytes count as a unit (720 bytes:
 * 12 units). */
static u32 swords(enum poulsback_overlay_chip chip, u32 offset, u32 bytes)
{
	u32 units = ((offset + bytes + 63) >> 6) - (offset >> 6);

	return (units * 2 - (chip == POULSBACK_OVERLAY_TUNNEL_CREEK ? 0 : 1)) << 2;
}

struct scales {
	u32 x, y, x_uv, y_uv; /* 4.12 source pixels per destination pixel */
};

/* Oak Trail and Cedarview: (src - 1) << 12 / dst unless both axes are unscaled, which keeps the last
 * pixel shown inside the source. The luma step is exactly twice a halved chroma step, so that the two
 * stay together up to the right edge. */
static struct scales scales(enum poulsback_overlay_chip chip,
			    const struct poulsback_overlay_source *s,
			    const struct poulsback_overlay_dest *d)
{
	u32 shift_y = chroma_shift_y(s->format);
	struct scales c;

	if (!two_lines(chip)) {
		c.x = (s->width << 12) / d->width;
		c.y = (s->height << 12) / d->height;
	} else if (s->width == d->width && s->height == d->height) {
		c.x = c.y = 1u << 12;
	} else {
		c.x = ((s->width - 1) << 12) / d->width;
		c.y = ((s->height - 1) << 12) / d->height;
	}
	c.x_uv = c.x >> chroma_shift_x(s->format);
	c.y_uv = c.y >> shift_y;
	if (two_lines(chip)) {
		c.x = c.x_uv << chroma_shift_x(s->format);
		c.y = c.y_uv << shift_y;
	}
	return c;
}

static u32 scale_word(u32 x, u32 y)
{
	return (y & 0xfff) << 20 | ((x >> 12) & 0x3) << 16 | (x & 0xfff) << 3;
}

/* Poulsbo's and Tunnel Creek's initial phases for an even origin: 4:2:0 chroma sits a quarter line
 * off its luma; two line buffers start half a line in. Oak Trail and Cedarview start every
 * plane at zero. */
static void phases(struct poulsback_overlay_image *image, enum poulsback_overlay_chip chip,
		   const struct poulsback_overlay_source *s, bool three)
{
	/* RGB: EMGD's phase update has no RGB case; all zero. */
	if (two_lines(chip) || poulsback_overlay_rgb(s->format))
		return;
	if (packed(s->format)) {
		if (!three) {
			put(image, POULSBACK_OVL_YRGB_VPH, 0x80008000);
			put(image, POULSBACK_OVL_UV_VPH, 0x80008000);
		}
		return;
	}
	if (three) {
		/* luma field 1 +1 line; chroma field 0 -1 + 0.75, field 1 +0.25 lines */
		put(image, POULSBACK_OVL_INIT_PHS, 0x00010f00);
		put(image, POULSBACK_OVL_UV_VPH, 0x4000c000);
	} else {
		/* luma 0.5 and 1.5; chroma 0.25 and 0.75 */
		put(image, POULSBACK_OVL_INIT_PHS, 0x00010000);
		put(image, POULSBACK_OVL_YRGB_VPH, 0x80008000);
		put(image, POULSBACK_OVL_UV_VPH, 0xc0004000);
	}
}

static void clear_words(struct poulsback_overlay_image *image, enum poulsback_overlay_chip chip,
			u32 pipe)
{
	memset(image, 0, POULSBACK_OVL_Y_VCOEFS);
	put(image, POULSBACK_OVL_OCONFIG,
	    (pipe ? POULSBACK_OVL_OCONFIG_PIPE_B : 0) |
		    (chip == POULSBACK_OVERLAY_OAKTRAIL ? OCONFIG_OAKTRAIL : 0));
}

void poulsback_overlay_build_off(struct poulsback_overlay_image *image,
				 enum poulsback_overlay_chip chip, u32 pipe)
{
	memset(image, 0, sizeof(*image));
	clear_words(image, chip, pipe);
}

void poulsback_overlay_default_colour(enum poulsback_overlay_chip chip,
				      struct poulsback_overlay_colour *colour)
{
	if (two_lines(chip))
		/* psb_video's unity: brightness 0, contrast 0x40, saturation 0x80 */
		*colour = (struct poulsback_overlay_colour){0, 0x40, 0x80};
	else if (chip == POULSBACK_OVERLAY_TUNNEL_CREEK)
		/* Luma 16..235 to 0..255, which the converter does not do (HW-TNC-016) */
		*colour = (struct poulsback_overlay_colour){-19, 0x4b, 0x91};
	else
		/* EMGD's YUV midpoints: brightness -5, contrast 0x43, saturation 0x91 */
		*colour = (struct poulsback_overlay_colour){-5, 0x43, 0x91};
}

void poulsback_overlay_set_colour(struct poulsback_overlay_image *image,
				  const struct poulsback_overlay_colour *colour)
{
	s32 brightness = colour->brightness;
	u32 contrast = colour->contrast, saturation = colour->saturation;

	brightness = brightness < POULSBACK_OVL_BRIGHTNESS_MIN	 ? POULSBACK_OVL_BRIGHTNESS_MIN
		     : brightness > POULSBACK_OVL_BRIGHTNESS_MAX ? POULSBACK_OVL_BRIGHTNESS_MAX
								 : brightness;
	contrast = contrast > POULSBACK_OVL_CONTRAST_MAX ? POULSBACK_OVL_CONTRAST_MAX : contrast;
	saturation = saturation > POULSBACK_OVL_SATURATION_MAX ? POULSBACK_OVL_SATURATION_MAX
							       : saturation;
	put(image, POULSBACK_OVL_OCLRC0, contrast << 18 | ((u32)brightness & 0xff));
	put(image, POULSBACK_OVL_OCLRC1, saturation);
}

void poulsback_overlay_set_key(struct poulsback_overlay_image *image, u32 pixel, u32 depth)
{
	u32 key = pixel & 0xffffff, ignored = 0;

	/* The plane compares 24 bits: a C8 index in each byte, a 16-bit pixel's fields at the top
	 * of theirs (HW-OVL-004). */
	if (depth == 8) {
		key = (pixel & 0xff) * 0x010101;
	} else if (depth == 15) {
		key = (pixel & 0x7c00) << 9 | (pixel & 0x3e0) << 6 | (pixel & 0x1f) << 3;
		ignored = 0x070707;
	} else if (depth == 16) {
		key = (pixel & 0xf800) << 8 | (pixel & 0x7e0) << 5 | (pixel & 0x1f) << 3;
		ignored = 0x070307;
	}
	put(image, POULSBACK_OVL_DCLRKV, key);
	put(image, POULSBACK_OVL_DCLRKM, DCLRKM_ENABLE | ignored);
}

void poulsback_overlay_build(struct poulsback_overlay_image *image,
			     enum poulsback_overlay_chip chip,
			     const struct poulsback_overlay_source *s,
			     const struct poulsback_overlay_dest *d, bool buffer1)
{
	struct poulsback_overlay_colour colour;
	static const u32 ocmd[] = {
		[POULSBACK_OVERLAY_NV12] = OCMD_NV12,
		[POULSBACK_OVERLAY_YUYV] = OCMD_YUV422,
		[POULSBACK_OVERLAY_UYVY] = OCMD_YUV422 | OCMD_UYVY,
		[POULSBACK_OVERLAY_YUV420] = OCMD_YUV420,
		[POULSBACK_OVERLAY_YVU420] = OCMD_YUV420,
		[POULSBACK_OVERLAY_XRGB8888] = OCMD_RGB8888,
	};
	bool three = three_lines(chip, s), pack = single(s->format),
	     rgb = poulsback_overlay_rgb(s->format);
	u32 shift_y = chroma_shift_y(s->format), uv_width = s->width >> chroma_shift_x(s->format);
	u32 bpp = bytes_per_pixel(s->format), y = s->base[0] + s->y * s->pitch[0] + s->x * bpp;
	u32 u = 0, v = 0, uv_line = (s->y >> shift_y) * s->pitch[1];
	struct scales c = scales(chip, s, d);
	u32 config, i;

	/* YVU420 is shown as YUV420 with its chroma planes exchanged, so no byte order bit is
	 * relied on. */
	if (s->format == POULSBACK_OVERLAY_NV12) {
		u = v = s->base[1] + uv_line + s->x;
	} else if (!pack) {
		u32 cb = s->format == POULSBACK_OVERLAY_YUV420 ? 1 : 2;

		u = s->base[cb] + uv_line + s->x / 2;
		v = s->base[3 - cb] + uv_line + s->x / 2;
	} else if (rgb) {
		/* No chroma plane: its pointers name the pixels, so any fetch stays inside the
		 * framebuffer. */
		u = v = y;
	}
	clear_words(image, chip, d->pipe);
	/* OBUF_0Y, 1Y, 0U, 0V, 1U, 1V. */
	for (i = 0; i < 6; i++) {
		u32 at = i < 2 ? y : (i % 2 ? v : u);

		if (chip == POULSBACK_OVERLAY_TUNNEL_CREEK) {
			put(image, POULSBACK_OVL_OSTART_0Y + 4 * i, at & OSTART_MASK);
			at &= ~OSTART_MASK;
		}
		put(image, POULSBACK_OVL_OBUF_0Y + 4 * i, at);
	}
	put(image, POULSBACK_OVL_OSTRIDE, s->pitch[0] | (pack ? 0 : s->pitch[1] << 16));
	phases(image, chip, s, three);
	put(image, POULSBACK_OVL_DWINPOS, d->y << 16 | d->x);
	put(image, POULSBACK_OVL_DWINSZ, d->height << 16 | d->width);
	put(image, POULSBACK_OVL_SWIDTH, uv_width << 16 | s->width);
	/* NV12's interleaved chroma line counts its Cb samples' bytes, half the
	 * line (EMGD, psb_video); packed pixels have two bytes each, RGB four
	 * (EMGD counts both fields at the source's bytes per pixel). */
	put(image, POULSBACK_OVL_SWIDTHSW,
	    swords(chip, u, uv_width * (pack ? bpp : 1)) << 16 | swords(chip, y, s->width * bpp));
	put(image, POULSBACK_OVL_SHEIGHT, (s->height >> shift_y) << 16 | s->height);
	put(image, POULSBACK_OVL_YRGBSCALE, scale_word(c.x, c.y));
	put(image, POULSBACK_OVL_UVSCALE, scale_word(c.x_uv, c.y_uv));
	put(image, POULSBACK_OVL_UVSCALEV, (c.y >> 12) << 16 | (c.y_uv >> 12));
	if (rgb) {
		/* The converter is bypassed; EMGD writes the neutral words. */
		put(image, POULSBACK_OVL_OCLRC0, OCLRC0_RGB);
		put(image, POULSBACK_OVL_OCLRC1, OCLRC1_RGB);
	} else {
		poulsback_overlay_default_colour(chip, &colour);
		poulsback_overlay_set_colour(image, &colour);
	}
	put(image, POULSBACK_OVL_DCLRKV, 0);
	/* Tunnel Creek: no compare at all without a key (HW-TNC-016). */
	if (chip != POULSBACK_OVERLAY_TUNNEL_CREEK)
		put(image, POULSBACK_OVL_DCLRKM, DCLRKM_ENABLE | DCLRKM_ANY);
	config = poulsback_overlay_word(image, POULSBACK_OVL_OCONFIG);
	if (three)
		config |= OCONFIG_THREE_LINES;
	if (rgb)
		config |= OCONFIG_CSC_BYPASS;
	else if (s->bt709)
		config |= OCONFIG_CSC_BT709;
	put(image, POULSBACK_OVL_OCONFIG, config);
	put(image, POULSBACK_OVL_OCMD,
	    POULSBACK_OVL_OCMD_ENABLE | ocmd[s->format] |
		    (buffer1 ? POULSBACK_OVL_OCMD_BUFFER1 : 0));
}

#define Q30 (1ll << 30)
#define Q20 (1ll << 20)
#define PI_Q30 3373259426ll
/* Pi in 16.16: the sinc's angle is then one radian at the ends of a 2-tap table. */
#define TWO_TAP_CUTOFF 0x3243fu

static s64 mul30(s64 a, s64 b)
{
	return (a * b) / Q30;
}

static s64 div_round(s64 n, s64 d)
{
	return n < 0 ? -OVL_DIV(-n + d / 2, d) : OVL_DIV(n + d / 2, d);
}

/* sin(pi * n / d) in Q30, d > 0: a Taylor series to x^15 on [0, pi/2] (error below 1e-9 there). */
static s64 sin_pi(s64 n, s64 d)
{
	/* 2^30 / ((2k)(2k + 1)) for k = 1..7 */
	static const s64 inverse[] = {178956971, 53687091, 25565281, 14913081,
				      9761289,	 6882844,  5113170};
	bool negative = false;
	s64 r = n - OVL_DIV(n, 2 * d) * 2 * d, x, x2, term, sum;
	u32 k;

	if (r < 0)
		r += 2 * d;
	if (r >= d) {
		negative = true;
		r -= d;
	}
	if (2 * r > d)
		r = d - r;
	x = OVL_DIV(PI_Q30 * r, d);
	x2 = mul30(x, x);
	term = sum = x;
	for (k = 0; k < sizeof(inverse) / sizeof(inverse[0]); k++) {
		term = -mul30(mul30(term, x2), inverse[k]);
		sum += term;
	}
	return negative ? -sum : sum;
}

/* One coefficient in the register's 16-bit float: sign, a 2-bit exponent e (weight 2^(1-e): 3 below
 * 0.25 ... 0 below 2.0) and a mantissa left-justified in [11:0]. *value (Q20) becomes the encoded
 * value. */
static bool encode(s64 *value, u32 bits, u16 *out)
{
	u64 magnitude = (u64)(*value < 0 ? -*value : *value);
	u32 e;

	for (e = 4; e-- > 0;) {
		u64 mantissa = ((magnitude << (e + bits)) + (1u << 20)) >> 21;

		if (mantissa < (1u << bits)) {
			s64 got = (s64)(mantissa << (21 - e - bits));

			*value = *value < 0 ? -got : got;
			*out = (u16)((*value < 0 ? 0x8000u : 0) | e << 12 |
				     mantissa << (12 - bits));
			return true;
		}
	}
	return false;
}

/* The filter follows the method of AOSP psb_video's psb_overlay.c, in fixed point.
 * Sample i of 2n: a Hann window times sinc(x / cutoff), x = (i - n) / 32 pixels. */
static s64 sample(u32 i, u32 n, u32 cutoff_q16)
{
	s64 at = (s64)i - n, window = Q30 / 2 - sin_pi((s64)n - 2 * i, 2 * n) / 2, sinc = Q30;

	if (at) {
		s64 angle = OVL_DIV(PI_Q30 * at * 65536, 32ll * cutoff_q16);

		sinc = OVL_DIV(sin_pi(at * 65536, 32ll * cutoff_q16) * Q30, angle);
	}
	return mul30(sinc, window);
}

bool poulsback_overlay_coefficients(u16 *table, u32 taps, u32 cutoff_q16, u32 mantissa_bits,
				    u32 centre_bits)
{
	u32 n = taps * 16, centre = (taps - 1) / 2, i, p, t, j;
	s64 raw[5], c[5];
	int side;

	/* Phase p's tap t sits at sample p + 32 t. */
	for (p = 0; p < POULSBACK_OVL_PHASES; p++) {
		s64 sum = 0, error;

		for (t = 0; t < taps; t++) {
			raw[t] = sample(p + 32 * t, n, cutoff_q16);
			sum += raw[t];
		}
		for (t = 0; t < taps; t++) {
			c[t] = div_round(raw[t] * Q20, sum);
			if (!encode(&c[t], t == centre ? centre_bits : mantissa_bits,
				    &table[p * taps + t]))
				return false;
		}
		/* The rounding error goes to the centre tap, then outwards in pairs, until the
		 * encoded phase sums to exactly 1.0. */
		for (j = 0; j < taps; j++) {
			side = j % 2 ? -(int)(j + 1) / 2 : (int)j / 2;
			t = (u32)((int)centre + side);
			for (error = Q20, i = 0; i < taps; i++)
				error -= c[i];
			if (!error)
				break;
			c[t] += error;
			if (!encode(&c[t], t == centre ? centre_bits : mantissa_bits,
				    &table[p * taps + t]))
				return false;
		}
		for (error = Q20, i = 0; i < taps; i++)
			error -= c[i];
		if (error)
			return false;
	}
	return true;
}

/* q20 to Q16, at least 1.0. */
static u32 cutoff(u64 q20)
{
	return q20 < Q20 ? 0x10000u : (u32)((q20 + 8) >> 4);
}

bool poulsback_overlay_build_coefficients(struct poulsback_overlay_image *image,
					  enum poulsback_overlay_chip chip,
					  const struct poulsback_overlay_source *s,
					  const struct poulsback_overlay_dest *d)
{
	u16 *y_h = (u16 *)&image->word[POULSBACK_OVL_Y_HCOEFS / 4];
	u16 *uv_h = (u16 *)&image->word[POULSBACK_OVL_UV_HCOEFS / 4];
	u16 *y_v = (u16 *)&image->word[POULSBACK_OVL_Y_VCOEFS / 4];
	u16 *uv_v = (u16 *)&image->word[POULSBACK_OVL_UV_VCOEFS / 4];
	u32 yrgb = poulsback_overlay_word(image, POULSBACK_OVL_YRGBSCALE);
	u32 uv = poulsback_overlay_word(image, POULSBACK_OVL_UVSCALE);
	u32 vert = poulsback_overlay_word(image, POULSBACK_OVL_UVSCALEV);
	u64 ratio_x = OVL_UDIV((u64)s->width << 20, d->width);
	u64 ratio_y = OVL_UDIV((u64)s->height << 20, d->height);
	u32 cut_y, cut_uv, xi = (yrgb >> 16) & 7, xi_uv = (uv >> 16) & 7;
	u32 yi = (vert >> 16) & 0x7ff, yi_uv = vert & 0x7ff;
	bool ok;

	memset(y_v, 0, POULSBACK_OVL_IMAGE_BYTES - POULSBACK_OVL_Y_VCOEFS);
	if (two_lines(chip)) {
		/* psb_video: the full horizontal ratio, clamped to 1.0..3.0;
		 * no vertical tables (two line buffers). */
		u32 x = ((yrgb >> 3) & 0xfff) | xi << 12, x_uv = ((uv >> 3) & 0xfff) | xi_uv << 12;

		cut_y = x << 4 < 0x10000 ? 0x10000 : x << 4 > 0x30000 ? 0x30000 : x << 4;
		cut_uv = x_uv << 4 < 0x10000 ? 0x10000 : x_uv << 4 > 0x30000 ? 0x30000 : x_uv << 4;
		return poulsback_overlay_coefficients(y_h, 5, cut_y, 7, 9) &&
		       poulsback_overlay_coefficients(uv_h, 3, cut_uv, 7, 9);
	}
	/* EMGD: the ratio over its integer step (1.0 when upscaling), chroma's
	 * by its subsampling; vertical tables only with three line buffers, on Tunnel Creek
	 * also with two, then of two taps and a fixed cut-off (HW-TNC-016). */
	ok = poulsback_overlay_coefficients(y_h, 5, cutoff(xi ? OVL_UDIV(ratio_x, xi) : 0), 7, 9) &&
	     poulsback_overlay_coefficients(
		     uv_h, 3,
		     cutoff(xi_uv ? OVL_UDIV(ratio_x, xi_uv) >> chroma_shift_x(s->format) : 0), 7,
		     9);
	if (!ok)
		return false;
	if (!(poulsback_overlay_word(image, POULSBACK_OVL_OCONFIG) & OCONFIG_THREE_LINES))
		return chip != POULSBACK_OVERLAY_TUNNEL_CREEK ||
		       (poulsback_overlay_coefficients(y_v, 2, TWO_TAP_CUTOFF, 6, 8) &&
			poulsback_overlay_coefficients(uv_v, 2, TWO_TAP_CUTOFF, 6, 6));
	cut_y = cutoff(yi ? OVL_UDIV(ratio_y, yi) : 0);
	cut_uv = cutoff(yi_uv ? OVL_UDIV(ratio_y, yi_uv) >> chroma_shift_y(s->format) : 0);
	return poulsback_overlay_coefficients(y_v, 3, cut_y, 6, 8) &&
	       poulsback_overlay_coefficients(uv_v, 3, cut_uv, 6, 6);
}
