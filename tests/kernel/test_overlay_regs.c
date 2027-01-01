// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The overlay register image (poulsback_overlay_regs.c): golden words per chip
 * for the frames of docs/internals/kernel/overlay.md (EMGD's PLB
 * arithmetic on Poulsbo, psb_video's on Oak Trail, Poulsbo's rules with its own
 * addresses, counts and colour defaults on Tunnel Creek, Oak Trail's but for OCONFIG on
 * Cedarview), the admission limits, the fetch counts,
 * the pipe bit, and every filter table: each phase sums to 1.0 exactly, fits its
 * encoding and stays within its rounding budget of a double-precision
 * Hann-windowed sinc; the centred phase is symmetric. */
#include "../../kernel/display/poulsback_overlay_regs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OVL_TEST_PI 3.14159265358979323846

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "overlay-regs check %u line %d: %s\n", checks, __LINE__, #x);          \
        }                                                                                          \
    } while (0)
#define WORD(image, name) poulsback_overlay_word(&(image), POULSBACK_OVL_##name)

#define BASE 0x02000000u

static struct poulsback_overlay_source nv12(uint32_t w, uint32_t h, uint32_t pitch,
                                            uint32_t aligned_h)
{
    struct poulsback_overlay_source s = {POULSBACK_OVERLAY_NV12,
                                         {BASE, BASE + pitch * aligned_h},
                                         {pitch, pitch},
                                         0,
                                         0,
                                         w,
                                         h,
                                         false};
    return s;
}

static struct poulsback_overlay_dest dest(uint32_t w, uint32_t h, uint32_t pipe)
{
    struct poulsback_overlay_dest d = {0, 0, w, h, pipe};
    return d;
}

/* Decoded coefficient, in units of 2^-20. */
static int64_t decode(uint16_t c)
{
    uint32_t e = (c >> 12) & 3, mantissa = c & 0xfff;
    int64_t value = (int64_t)mantissa << (21 - e - 12);
    return c & 0x8000 ? -value : value;
}

/* A double-precision table of the same filter: the encoded coefficients
 * against it, one mantissa step of the tap's exponent allowed. */
static double reference(uint32_t taps, double cutoff, uint32_t p, uint32_t t)
{
    double sum = 0, value = 0;
    uint32_t n = taps * 16, j;

    for (j = 0; j < taps; j++) {
        int at = (int)(p + 32 * j) - (int)n;
        double x = OVL_TEST_PI * at / (32.0 * cutoff);
        double h = (at ? sin(x) / x : 1.0) * (0.5 - 0.5 * cos(OVL_TEST_PI * (p + 32 * j) / n));
        sum += h;
        if (j == t)
            value = h;
    }
    return value / sum;
}

static uint32_t sw(uint32_t offset, uint32_t bytes)
{
    return ((((offset + bytes + 63) >> 6) - (offset >> 6)) * 2 - 1) << 2;
}

static void golden_poulsbo(void)
{
    struct poulsback_overlay_image im;
    struct poulsback_overlay_source s = nv12(1280, 720, 2048, 736);
    struct poulsback_overlay_dest d = dest(1366, 768, 1);

    CHECK(poulsback_overlay_check(&s, &d, 1366, 768, 76000) == POULSBACK_OVERLAY_OK);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OBUF_0Y) == BASE && WORD(im, OBUF_1Y) == BASE);
    CHECK(WORD(im, OBUF_0U) == BASE + 0x170000 && WORD(im, OBUF_1U) == BASE + 0x170000);
    CHECK(WORD(im, OCMD) == 0x2c01);
    CHECK(WORD(im, OCONFIG) == 0x00040000);
    CHECK(WORD(im, SWIDTH) == 0x02800500);
    CHECK(WORD(im, SWIDTHSW) == 0x004c009c);
    CHECK(WORD(im, SHEIGHT) == 0x016802d0);
    CHECK(WORD(im, OSTRIDE) == 0x08000800);
    CHECK(WORD(im, DWINPOS) == 0 && WORD(im, DWINSZ) == 0x03000556);
    CHECK(WORD(im, YRGBSCALE) == 0xf00077f0);
    CHECK(WORD(im, UVSCALE) == 0x78003bf8);
    CHECK(WORD(im, UVSCALEV) == 0);
    CHECK(WORD(im, YRGB_VPH) == 0x80008000 && WORD(im, UV_VPH) == 0xc0004000);
    CHECK(WORD(im, INIT_PHS) == 0x00010000 && WORD(im, HORZ_PH) == 0);
    CHECK(WORD(im, OCLRC0) == 0x010c00fb && WORD(im, OCLRC1) == 0x91);
    CHECK(WORD(im, DCLRKV) == 0 && WORD(im, DCLRKM) == 0x80ffffff);
    CHECK(WORD(im, SCLRKM) == 0);

    /* 1080p down to the LOOX's 1024x600: two line buffers, vertical step 1.8 */
    s = nv12(1920, 1080, 2048, 1088);
    d = dest(1024, 600, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, true);
    poulsback_overlay_set_key(&im, 0x0101fe, 24);
    CHECK(WORD(im, OBUF_0U) == BASE + 0x220000);
    CHECK(WORD(im, SWIDTH) == 0x03c00780 && WORD(im, SWIDTHSW) == 0x007400ec);
    CHECK(WORD(im, SHEIGHT) == 0x021c0438);
    CHECK(WORD(im, YRGBSCALE) == 0xccc17000);
    CHECK(WORD(im, UVSCALE) == 0xe6607800);
    CHECK(WORD(im, UVSCALEV) == 0x00010000);
    CHECK(WORD(im, OCMD) == 0x2c05);
    CHECK(WORD(im, DCLRKV) == 0x0101fe && WORD(im, DCLRKM) == 0x80000000);

    /* 1024x600 at 1:1: three line buffers, 4:2:0 chroma a quarter line up */
    s = nv12(1024, 600, 1024, 608);
    d = dest(1024, 600, 0);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x00000001);
    CHECK(WORD(im, YRGBSCALE) == 0x00010000 && WORD(im, UVSCALE) == 0x80004000);
    CHECK(WORD(im, UVSCALEV) == 0x00010000);
    CHECK(WORD(im, SWIDTHSW) == 0x003c007c);
    CHECK(WORD(im, YRGB_VPH) == 0 && WORD(im, UV_VPH) == 0x4000c000);
    CHECK(WORD(im, INIT_PHS) == 0x00010f00);

    /* YUY2 1280x720 up to 1280x800: three line buffers, no chroma pointer */
    s = (struct poulsback_overlay_source){
        POULSBACK_OVERLAY_YUYV, {BASE}, {2560}, 0, 0, 1280, 720, false};
    d = dest(1280, 800, 0);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCMD) == 0x2001 && WORD(im, OBUF_0U) == 0);
    CHECK(WORD(im, OSTRIDE) == 0x00000a00);
    CHECK(WORD(im, SWIDTHSW) == 0x009c013c);
    CHECK(WORD(im, SHEIGHT) == 0x02d002d0);
    CHECK(WORD(im, OCONFIG) == 0x00000001);
    CHECK(WORD(im, YRGBSCALE) == 0xe6610000 && WORD(im, UVSCALE) == 0xe6604000);
    CHECK(WORD(im, YRGB_VPH) == 0 && WORD(im, UV_VPH) == 0);
    /* UYVY: the same with the Y byte-order swap */
    s.format = POULSBACK_OVERLAY_UYVY;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCMD) == 0xa001);
    /* 1920 wide packed: two line buffers, half-line phases */
    s = (struct poulsback_overlay_source){
        POULSBACK_OVERLAY_YUYV, {BASE}, {3840}, 0, 0, 1920, 1080, false};
    d = dest(1920, 1080, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x00040000);
    CHECK(WORD(im, YRGB_VPH) == 0x80008000 && WORD(im, UV_VPH) == 0x80008000);
    CHECK(WORD(im, SWIDTHSW) == 0x00ec01dc);
    s.bt709 = true;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x00040020);
}

static void golden_oaktrail(void)
{
    struct poulsback_overlay_image im;
    struct poulsback_overlay_source s = nv12(1280, 720, 1280, 736);
    struct poulsback_overlay_dest d = dest(1280, 800, 0);

    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OBUF_0U) == BASE + 0xe6000);
    CHECK(WORD(im, OSTRIDE) == 0x05000500);
    CHECK(WORD(im, OCONFIG) == 0x08000008);
    CHECK(WORD(im, YRGBSCALE) == 0xe6007fe0 && WORD(im, UVSCALE) == 0x73003ff0);
    CHECK(WORD(im, UVSCALEV) == 0);
    CHECK(WORD(im, YRGB_VPH) == 0 && WORD(im, UV_VPH) == 0 && WORD(im, INIT_PHS) == 0);
    CHECK(WORD(im, OCLRC0) == 0x01000000 && WORD(im, OCLRC1) == 0x80);
    /* HDMI on pipe B: 720p up to 1080p, then 1080p at 1:1 */
    d = dest(1920, 1080, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x08040008);
    CHECK(WORD(im, YRGBSCALE) == 0xaa605540 && WORD(im, UVSCALE) == 0x55302aa0);
    s = nv12(1920, 1080, 2048, 1088);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, YRGBSCALE) == 0x00010000 && WORD(im, UVSCALE) == 0x80004000);
    CHECK(WORD(im, UVSCALEV) == 0x00010000);
    /* The BT.709 matrix: OCONFIG bit 5, nothing else changed. */
    s.bt709 = true;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x08040028 && WORD(im, OCLRC0) == 0x01000000 &&
          WORD(im, OCLRC1) == 0x80);
    /* two line buffers even at 1024 wide */
    s = nv12(1024, 600, 1024, 608);
    d = dest(1280, 800, 0);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x08000008);
    CHECK(WORD(im, YRGBSCALE) == 0xbfa06640 && WORD(im, UVSCALE) == 0x5fd03320);
}

/* Tunnel Creek (HW-TNC-016): Poulsbo's rules, with each picture address split at a page, whole
 * fetch counts, colour defaults of its own and no key compare unless a key is set. */
static void golden_tunnel_creek(void)
{
    struct poulsback_overlay_image im, psb;
    struct poulsback_overlay_source s = nv12(1920, 1080, 2048, 1088);
    struct poulsback_overlay_dest d = dest(1920, 1080, 1);
    uint32_t i, differ = 0;

    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 148500) == POULSBACK_OVERLAY_OK);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d, false);
    for (i = 0; i < 6; i++) {
        CHECK(im.word[POULSBACK_OVL_OBUF_0Y / 4 + i] == 0);
        CHECK(im.word[POULSBACK_OVL_OSTART_0Y / 4 + i] == (i < 2 ? BASE : BASE + 0x220000));
    }
    CHECK(WORD(im, OSTRIDE) == 0x08000800);
    CHECK(WORD(im, YRGB_VPH) == 0x80008000 && WORD(im, UV_VPH) == 0xc0004000);
    CHECK(WORD(im, HORZ_PH) == 0 && WORD(im, INIT_PHS) == 0x00010000);
    CHECK(WORD(im, DWINPOS) == 0 && WORD(im, DWINSZ) == 0x04380780);
    CHECK(WORD(im, SWIDTH) == 0x03c00780 && WORD(im, SWIDTHSW) == 0x007800f0);
    CHECK(WORD(im, SHEIGHT) == 0x021c0438);
    CHECK(WORD(im, YRGBSCALE) == 0x00010000 && WORD(im, UVSCALE) == 0x80004000);
    CHECK(WORD(im, UVSCALEV) == 0x00010000);
    CHECK(WORD(im, OCLRC0) == 0x012c00ed && WORD(im, OCLRC1) == 0x91);
    CHECK(WORD(im, DCLRKV) == 0 && WORD(im, DCLRKM) == 0);
    CHECK(WORD(im, OCONFIG) == 0x00040000 && WORD(im, OCMD) == 0x2c01);
    /* The tile offsets stay zero. */
    for (i = 0x88 / 4; i < 0xa0 / 4; i++)
        CHECK(im.word[i] == 0);

    /* Two line buffers: 2-tap vertical tables, the sinc one radian wide on each side, to the
     * nearest 64th. */
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d));
    for (i = 0; i < 17; i++) {
        const uint16_t *y = (const uint16_t *)&im.word[POULSBACK_OVL_Y_VCOEFS / 4] + 2 * i;
        const uint16_t *uv = (const uint16_t *)&im.word[POULSBACK_OVL_UV_VCOEFS / 4] + 2 * i;
        double weight = reference(2, OVL_TEST_PI, i, 0) * 1048576;

        CHECK(decode(y[0]) + decode(y[1]) == 1 << 20 && decode(uv[0]) + decode(uv[1]) == 1 << 20);
        CHECK(fabs((double)decode(y[0]) - weight) <= 1 << 13);
        CHECK(fabs((double)decode(uv[0]) - weight) <= 1 << 13);
    }

    /* The key; the other buffer. */
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d, true);
    poulsback_overlay_set_key(&im, 0x0101fe, 24);
    CHECK(WORD(im, DCLRKV) == 0x0101fe && WORD(im, DCLRKM) == 0x80000000);
    CHECK(WORD(im, OCMD) == 0x2c05);
    /* The property's enable bit is no part of it. */
    poulsback_overlay_set_key(&im, 0x1fe01fe, 32);
    CHECK(WORD(im, DCLRKV) == 0xfe01fe && WORD(im, DCLRKM) == 0x80000000);
    /* A pixel of fewer bits: an index in each byte, each field at the top of its byte and the bits
     * below it ignored. One field at a time. */
    static const uint32_t narrow[][4] = {
        {8, 0x5a, 0x5a5a5a, 0},          {8, 0xff5b, 0x5b5b5b, 0},
        {16, 0xf800, 0xf80000, 0x70307}, {16, 0x07e0, 0x00fc00, 0x70307},
        {16, 0x001f, 0x0000f8, 0x70307}, {16, 0x118c, 0x103060, 0x70307},
        {15, 0x7c00, 0xf80000, 0x70707}, {15, 0x03e0, 0x00f800, 0x70707},
        {15, 0x801f, 0x0000f8, 0x70707}};
    for (i = 0; i < sizeof(narrow) / sizeof(narrow[0]); i++) {
        poulsback_overlay_set_key(&im, 1u << 24 | narrow[i][1], narrow[i][0]);
        CHECK(WORD(im, DCLRKV) == narrow[i][2] && WORD(im, DCLRKM) == (0x80000000 | narrow[i][3]));
    }

    /* A crop: the row and column go into the page's remainder and, from there, into the start. */
    s = nv12(640, 360, 1024, 368);
    s.x = 6, s.y = 10;
    d = dest(640, 360, 0);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d, false);
    CHECK(WORD(im, OSTART_0Y) == BASE + 0x2000 && WORD(im, OBUF_0Y) == 0x806);
    CHECK(WORD(im, OSTART_0U) == BASE + 1024 * 368 + 0x1000 && WORD(im, OBUF_0U) == 0x406);
    CHECK(WORD(im, SWIDTHSW) == (6u * 8 << 16 | 11u * 8));

    /* Three line buffers: every word but the addresses, the counts, the colour and the mask is
     * Poulsbo's. */
    s = nv12(1024, 600, 1024, 608);
    d = dest(1920, 1080, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d, false);
    poulsback_overlay_build(&psb, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, &s, &d));
    CHECK(poulsback_overlay_build_coefficients(&psb, POULSBACK_OVERLAY_POULSBO, &s, &d));
    CHECK(WORD(im, OCONFIG) == 0x00040001 && WORD(im, SWIDTHSW) == 0x00400080);
    for (i = 0; i < POULSBACK_OVL_IMAGE_BYTES / 4; i++)
        differ += im.word[i] != psb.word[i];
    CHECK(differ == 6 + 6 + 1 + 1 + 1);

    /* Off: the pipe bit alone. */
    poulsback_overlay_build_off(&im, POULSBACK_OVERLAY_TUNNEL_CREEK, 1);
    CHECK(WORD(im, OCONFIG) == POULSBACK_OVL_OCONFIG_PIPE_B && WORD(im, OCMD) == 0);
    CHECK(WORD(im, OSTART_0Y) == 0);
}

/* Cedarview: Oak Trail's words, tables and colours for every format, size and pipe, without the two
 * bits of OCONFIG that it reserves. */
static void golden_cedarview(void)
{
    static const struct {
        uint32_t w, h, dw, dh;
    } sizes[] = {{1280, 800, 1280, 800},
                 {640, 360, 1280, 800},
                 {1920, 1080, 1280, 800},
                 {1920, 1080, 960, 540},
                 {1024, 600, 1280, 800}};
    static const enum poulsback_overlay_format formats[] = {
        POULSBACK_OVERLAY_NV12, POULSBACK_OVERLAY_YUYV, POULSBACK_OVERLAY_UYVY,
        POULSBACK_OVERLAY_YUV420, POULSBACK_OVERLAY_YVU420};
    struct poulsback_overlay_image im, mrst;
    struct poulsback_overlay_source s;
    struct poulsback_overlay_dest d;
    struct poulsback_overlay_colour c;

    for (unsigned i = 0; i < 2 * 5 * 5; i++) {
        s = nv12(sizes[i % 5].w, sizes[i % 5].h, 3840, 1088);
        s.format = formats[i / 5 % 5];
        s.base[2] = s.base[1] + 0x200000;
        s.pitch[1] = 1920;
        s.bt709 = i & 1;
        d = dest(sizes[i % 5].dw, sizes[i % 5].dh, i / 25);
        poulsback_overlay_build(&im, POULSBACK_OVERLAY_CEDARVIEW, &s, &d, i & 1);
        poulsback_overlay_build(&mrst, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, i & 1);
        CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_CEDARVIEW, &s, &d));
        CHECK(poulsback_overlay_build_coefficients(&mrst, POULSBACK_OVERLAY_OAKTRAIL, &s, &d));
        CHECK(WORD(im, OCONFIG) == (i / 25 << 18 | (i & 1) << 5));
        mrst.word[POULSBACK_OVL_OCONFIG / 4] &= ~0x08000008u;
        CHECK(!memcmp(&im, &mrst, sizeof(im)));
    }

    /* The panel on pipe B at 1:1. */
    s = nv12(1280, 800, 1280, 800);
    d = dest(1280, 800, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_CEDARVIEW, &s, &d, false);
    CHECK(WORD(im, OBUF_0Y) == BASE && WORD(im, OBUF_0U) == BASE + 0xfa000);
    CHECK(WORD(im, OCONFIG) == 0x00040000 && WORD(im, OCMD) == 0x2c01);
    CHECK(WORD(im, YRGBSCALE) == 0x00010000 && WORD(im, UVSCALE) == 0x80004000);
    CHECK(WORD(im, SWIDTH) == 0x02800500 && WORD(im, SWIDTHSW) == 0x004c009c);
    CHECK(WORD(im, SHEIGHT) == 0x01900320 && WORD(im, DWINSZ) == 0x03200500);
    CHECK(WORD(im, OCLRC0) == 0x01000000 && WORD(im, OCLRC1) == 0x80);
    CHECK(WORD(im, DCLRKM) == 0x80ffffff);

    /* 90 % of the display clock, in kHz; an unknown code is the slowest. */
    static const uint32_t khz[] = {144000, 180000, 240300, 288000, 320400, 360000, 144000};
    for (unsigned i = 0; i < 7; i++)
        CHECK(poulsback_overlay_max_clock(0xffffff0f | i << 4) == khz[i]);
    CHECK(poulsback_overlay_max_clock(0xff) == 144000);

    /* Off: the pipe bit alone. */
    poulsback_overlay_build_off(&im, POULSBACK_OVERLAY_CEDARVIEW, 1);
    CHECK(WORD(im, OCONFIG) == POULSBACK_OVL_OCONFIG_PIPE_B && WORD(im, OCMD) == 0);
    poulsback_overlay_default_colour(POULSBACK_OVERLAY_CEDARVIEW, &c);
    CHECK(c.brightness == 0 && c.contrast == 0x40 && c.saturation == 0x80);
}

/* XRGB8888 (HW-OVL-006): one plane at four bytes a pixel, chroma fields at
 * the luma's size, the converter bypassed (OCONFIG bit 4), neutral colour
 * words whatever the controls, no phases, line buffers by EMGD's RGB widths
 * (three up to 640, two up to 960, nothing wider). */
static void rgb(void)
{
    struct poulsback_overlay_image im;
    struct poulsback_overlay_source s = {
        POULSBACK_OVERLAY_XRGB8888, {BASE, 0, 0}, {3840, 0}, 0, 0, 960, 540, false};
    struct poulsback_overlay_dest d = dest(1920, 1080, 1);

    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 148500) == POULSBACK_OVERLAY_OK);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCMD) == 0x401 && WORD(im, OCONFIG) == 0x00040010);
    /* The bypassed converter has no matrix to choose. */
    s.bt709 = true;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x00040010);
    s.bt709 = false;
    CHECK(WORD(im, OBUF_0Y) == BASE && WORD(im, OBUF_0U) == BASE && WORD(im, OBUF_1V) == BASE);
    CHECK(WORD(im, OSTRIDE) == 3840);
    CHECK(WORD(im, SWIDTH) == 0x03c003c0 && WORD(im, SWIDTHSW) == 0x01dc01dc);
    CHECK(WORD(im, SHEIGHT) == 0x021c021c);
    CHECK(WORD(im, YRGBSCALE) == 0x80004000 && WORD(im, UVSCALE) == 0x80004000);
    CHECK(WORD(im, UVSCALEV) == 0);
    CHECK(WORD(im, YRGB_VPH) == 0 && WORD(im, UV_VPH) == 0 && WORD(im, INIT_PHS) == 0 &&
          WORD(im, HORZ_PH) == 0);
    CHECK(WORD(im, OCLRC0) == 0x01000000 && WORD(im, OCLRC1) == 0x80);
    CHECK(WORD(im, DWINSZ) == 0x04380780);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    /* An origin inside the frame: four bytes a pixel; odd rows allowed. */
    s.x = 2, s.y = 3, s.width = 640, s.height = 360;
    d = dest(1280, 720, 0);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_OK);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OBUF_0Y) == BASE + 3 * 3840 + 8);
    CHECK(WORD(im, OCONFIG) == 0x00000011); /* three line buffers at 640 */
    CHECK(WORD(im, SWIDTHSW) ==
          (sw(BASE + 3 * 3840 + 8, 2560) << 16 | sw(BASE + 3 * 3840 + 8, 2560)));
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    s.width = 642;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x00000010);
    /* Limits: 960 wide, 1080 high. */
    s.x = s.y = 0, s.width = 962, s.height = 540;
    d = dest(1920, 1080, 0);
    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 148500) == POULSBACK_OVERLAY_SOURCE_SIZE);
    s.width = 960, s.height = 1082;
    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 148500) == POULSBACK_OVERLAY_SOURCE_SIZE);
    s.height = 1080;
    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 148500) == POULSBACK_OVERLAY_OK);
    /* Oak Trail: psb_video's scale rounding, two line buffers, the bypass bit. */
    s.height = 540;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OCONFIG) == 0x08000018 && WORD(im, OCMD) == 0x401);
    CHECK(WORD(im, YRGBSCALE) == 0x7fc03fe8 && WORD(im, UVSCALE) == 0x7fc03fe8);
    CHECK(WORD(im, OCLRC0) == 0x01000000 && WORD(im, OCLRC1) == 0x80);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d));
}

static void planar_and_crop(void)
{
    struct poulsback_overlay_image im;
    /* 640x360 I420 at pitch 640/320... pitches must be multiples of 64: 640 and 320 */
    struct poulsback_overlay_source s = {POULSBACK_OVERLAY_YUV420,
                                         {BASE, BASE + 640 * 368, BASE + 640 * 368 + 320 * 184},
                                         {640, 320},
                                         64,
                                         32,
                                         320,
                                         180,
                                         false};
    struct poulsback_overlay_dest d = {100, 50, 640, 360, 1};
    uint32_t u = BASE + 640 * 368 + 16 * 320 + 32, v = BASE + 640 * 368 + 320 * 184 + 16 * 320 + 32;

    CHECK(poulsback_overlay_check(&s, &d, 1024, 600, 50000) == POULSBACK_OVERLAY_OK);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OBUF_0Y) == BASE + 32 * 640 + 64);
    CHECK(WORD(im, OBUF_0U) == u && WORD(im, OBUF_0V) == v);
    CHECK(WORD(im, OSTRIDE) == (320u << 16 | 640));
    CHECK(WORD(im, OCMD) == 0x3001);
    CHECK(WORD(im, DWINPOS) == (50u << 16 | 100));
    CHECK(WORD(im, SWIDTHSW) == (sw(u, 160) << 16 | sw(BASE + 32 * 640 + 64, 320)));
    /* YV12: the same memory with Cr first is shown with the pointers exchanged */
    s.format = POULSBACK_OVERLAY_YVU420;
    s.base[1] = BASE + 640 * 368 + 320 * 184;
    s.base[2] = BASE + 640 * 368;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(WORD(im, OBUF_0U) == u && WORD(im, OBUF_0V) == v);
    CHECK(WORD(im, OCMD) == 0x3001);
    /* NV12 crop: chroma at half the row, same column */
    s = nv12(640, 360, 1024, 368);
    s.x = 6;
    s.y = 10;
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(WORD(im, OBUF_0Y) == BASE + 10 * 1024 + 6);
    CHECK(WORD(im, OBUF_0U) == BASE + 1024 * 368 + 5 * 1024 + 6);
}

static void limits(void)
{
    struct poulsback_overlay_source s = nv12(1920, 1080, 2048, 1088);
    struct poulsback_overlay_dest d = dest(1280, 800, 0);

    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_OK);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 340000) == POULSBACK_OVERLAY_CLOCK);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 799, 71000) == POULSBACK_OVERLAY_DEST);
    d.x = 1;
    CHECK(poulsback_overlay_check(&s, &d, 1920, 1080, 71000) == POULSBACK_OVERLAY_DEST);
    d = dest(480, 300, 0); /* exactly 4x horizontally */
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_DOWNSCALE);
    d = dest(482, 270, 0); /* under 4x across, exactly 4x down */
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_DOWNSCALE);
    d = dest(482, 272, 0);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_OK);
    d = dest(2, 2, 0);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_DOWNSCALE);
    d = dest(640, 400, 0);
    s.width = 2;
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_SIZE);
    s = nv12(1922, 1080, 2048, 1088);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_SIZE);
    s = nv12(1920, 1090, 2048, 1088);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_SIZE);
    s = nv12(640, 360, 2048 + 32, 368);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_ALIGN);
    s = nv12(640, 360, 8192 + 64, 368);
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_ALIGN);
    s = nv12(640, 360, 1024, 368);
    s.y = 1;
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_ALIGN);
    s.format = POULSBACK_OVERLAY_YUYV; /* 4:2:2 takes an odd row */
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_OK);
    s.x = 1;
    CHECK(poulsback_overlay_check(&s, &d, 1280, 800, 71000) == POULSBACK_OVERLAY_SOURCE_ALIGN);
}

static void off_image(void)
{
    struct poulsback_overlay_image im;
    uint32_t i, nonzero = 0;

    poulsback_overlay_build_off(&im, POULSBACK_OVERLAY_POULSBO, 1);
    for (i = 0; i < POULSBACK_OVL_IMAGE_BYTES / 4; i++)
        nonzero += im.word[i] != 0;
    CHECK(nonzero == 1 && WORD(im, OCONFIG) == POULSBACK_OVL_OCONFIG_PIPE_B);
    CHECK(WORD(im, OCMD) == 0);
    poulsback_overlay_build_off(&im, POULSBACK_OVERLAY_OAKTRAIL, 0);
    CHECK(WORD(im, OCONFIG) == 0x08000008 && WORD(im, OCMD) == 0);
}

/* One step of a coefficient's encoding, in units of 2^-20. */
static int64_t step(uint16_t word, uint32_t bits)
{
    uint32_t e = (word >> 12) & 3;
    return (int64_t)1 << (21 - e - bits);
}

/* Colour controls: each chip's defaults are what build writes; set_colour
 * encodes brightness as a signed byte and clamps every field to its range,
 * touching nothing else. */
static void colour(void)
{
    struct poulsback_overlay_image im, before;
    struct poulsback_overlay_colour c;

    poulsback_overlay_default_colour(POULSBACK_OVERLAY_POULSBO, &c);
    CHECK(c.brightness == -5 && c.contrast == 0x43 && c.saturation == 0x91);
    /* Tunnel Creek's stretch video black and white to the ends of the range. */
    poulsback_overlay_default_colour(POULSBACK_OVERLAY_TUNNEL_CREEK, &c);
    CHECK(c.brightness == -19 && c.contrast == 0x4b && c.saturation == 0x91);
    CHECK((16 * (int)c.contrast + 32) / 0x40 + c.brightness == 0);
    CHECK((235 * (int)c.contrast + 32) / 0x40 + c.brightness >= 255);
    poulsback_overlay_default_colour(POULSBACK_OVERLAY_OAKTRAIL, &c);
    CHECK(c.brightness == 0 && c.contrast == 0x40 && c.saturation == 0x80);
    memset(&im, 0x5a, sizeof(im));
    before = im;
    poulsback_overlay_set_colour(&im, &(struct poulsback_overlay_colour){-1, 0x1ff, 0x3ff});
    CHECK(WORD(im, OCLRC0) == (0x1ffu << 18 | 0xff) && WORD(im, OCLRC1) == 0x3ff);
    poulsback_overlay_set_colour(&im, &(struct poulsback_overlay_colour){127, 0, 0});
    CHECK(WORD(im, OCLRC0) == 0x7f && WORD(im, OCLRC1) == 0);
    poulsback_overlay_set_colour(&im, &(struct poulsback_overlay_colour){-500, 0x800, 0x7fff});
    CHECK(WORD(im, OCLRC0) == (0x1ffu << 18 | 0x80) && WORD(im, OCLRC1) == 0x3ff);
    poulsback_overlay_set_colour(&im, &(struct poulsback_overlay_colour){500, 0x40, 0x80});
    CHECK(WORD(im, OCLRC0) == (0x40u << 18 | 0x7f) && WORD(im, OCLRC1) == 0x80);
    for (unsigned i = 0; i < POULSBACK_OVL_IMAGE_BYTES / 4; i++)
        if (i != POULSBACK_OVL_OCLRC0 / 4 && i != POULSBACK_OVL_OCLRC1 / 4)
            CHECK(im.word[i] == before.word[i]);
}

static void table(uint32_t taps, uint32_t cutoff_q16, uint32_t bits, uint32_t centre_bits)
{
    uint16_t c[17 * 5];
    uint32_t p, t, centre = (taps - 1) / 2;

    CHECK(poulsback_overlay_coefficients(c, taps, cutoff_q16, bits, centre_bits));
    for (p = 0; p < 17; p++) {
        int64_t sum = 0, budget = 0;

        /* Rounding moves at most one step of every tap into the phase's
         * error, which the correction places on one tap. */
        for (t = 0; t < taps; t++)
            budget += step(c[p * taps + t], t == centre ? centre_bits : bits);
        for (t = 0; t < taps; t++) {
            uint16_t word = c[p * taps + t];
            uint32_t b = t == centre ? centre_bits : bits;
            double want = reference(taps, cutoff_q16 / 65536.0, p, t) * 1048576.0;

            sum += decode(word);
            CHECK((word & 0x4000) == 0);                 /* bit 14 unused */
            CHECK((word & ((1u << (12 - b)) - 1)) == 0); /* mantissa left-justified */
            CHECK(fabs((double)decode(word) - want) <= (double)budget);
        }
        CHECK(sum == (1 << 20));
    }
    /* Phase 16 is centred: mirrored taps within the rounding budget. */
    for (t = 0; t < centre; t++)
        CHECK(llabs(decode(c[16 * taps + t]) - decode(c[16 * taps + taps - 1 - t])) <=
              2 * step(c[16 * taps + t], bits));
}

/* The image's table at OFFSET is the filter of this cut-off (16.16). */
static bool table_is(const struct poulsback_overlay_image *im, uint32_t offset, uint32_t taps,
                     uint32_t cutoff, uint32_t bits, uint32_t centre_bits)
{
    uint16_t want[17 * 5];

    return poulsback_overlay_coefficients(want, taps, cutoff, bits, centre_bits) &&
           !memcmp(&im->word[offset / 4], want, 17 * taps * sizeof(want[0]));
}

/* The cut-off follows the downscale, chroma's by its half-width samples: on Poulsbo the rest over
 * the integer step, on Oak Trail the register's whole ratio up to 3.0. */
static void cutoffs(void)
{
    struct poulsback_overlay_image im;
    struct poulsback_overlay_source s = nv12(1920, 1080, 2048, 1088);
    struct poulsback_overlay_dest d = dest(512, 288, 1);

    /* 3.75 is 3 * 1.25; chroma's 1.875 has step 1. */
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    CHECK(table_is(&im, POULSBACK_OVL_Y_HCOEFS, 5, 0x14000, 7, 9));
    CHECK(table_is(&im, POULSBACK_OVL_UV_HCOEFS, 3, 0x1e000, 7, 9));
    /* (1920 - 1) / 512 is over the limit; chroma is half of it in 12 fraction bits. */
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d));
    CHECK(table_is(&im, POULSBACK_OVL_Y_HCOEFS, 5, 0x30000, 7, 9));
    CHECK(table_is(&im, POULSBACK_OVL_UV_HCOEFS, 3, 0x1dfc0, 7, 9));
    /* The same ratios down the lines, with three line buffers. */
    s = nv12(1024, 600, 1024, 608);
    d = dest(1024, 160, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    CHECK(table_is(&im, POULSBACK_OVL_Y_VCOEFS, 3, 0x14000, 6, 8));
    CHECK(table_is(&im, POULSBACK_OVL_UV_VCOEFS, 3, 0x1e000, 6, 6));
    CHECK(table_is(&im, POULSBACK_OVL_Y_HCOEFS, 5, 0x10000, 7, 9));
}

static void coefficients(void)
{
    struct poulsback_overlay_image im;
    struct poulsback_overlay_source s = nv12(1920, 1080, 2048, 1088);
    struct poulsback_overlay_dest d = dest(1024, 600, 1);
    uint32_t cutoff, i, zero = 1;

    for (cutoff = 0x10000; cutoff <= 0x30000; cutoff += 0x1000) {
        table(5, cutoff, 7, 9);
        table(3, cutoff, 7, 9);
        table(3, cutoff, 6, 8);
        table(3, cutoff, 6, 6);
    }
    /* Unity cutoff: phase 16 is the identity (1.0 on the centre tap). */
    {
        uint16_t c[17 * 5];
        CHECK(poulsback_overlay_coefficients(c, 5, 0x10000, 7, 9));
        CHECK(decode(c[16 * 5 + 2]) == 1 << 20);
    }
    /* Two line buffers (1080p): no vertical tables; three (1024x600): all four. */
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    for (i = POULSBACK_OVL_Y_VCOEFS / 4; i < POULSBACK_OVL_Y_HCOEFS / 4; i++)
        zero &= im.word[i] == 0;
    for (i = POULSBACK_OVL_UV_VCOEFS / 4; i < POULSBACK_OVL_UV_HCOEFS / 4; i++)
        zero &= im.word[i] == 0;
    CHECK(zero);
    CHECK(WORD(im, Y_HCOEFS) != 0 && WORD(im, UV_HCOEFS) != 0);
    s = nv12(1024, 600, 1024, 608);
    d = dest(1280, 800, 1);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_POULSBO, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_POULSBO, &s, &d));
    CHECK(WORD(im, Y_VCOEFS) != 0 && WORD(im, UV_VCOEFS) != 0);
    poulsback_overlay_build(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d, false);
    CHECK(poulsback_overlay_build_coefficients(&im, POULSBACK_OVERLAY_OAKTRAIL, &s, &d));
    CHECK(WORD(im, Y_VCOEFS) == 0 && WORD(im, Y_HCOEFS) != 0);
}

int main(void)
{
    colour();
    rgb();
    golden_poulsbo();
    golden_oaktrail();
    golden_tunnel_creek();
    golden_cedarview();
    planar_and_crop();
    limits();
    off_image();
    coefficients();
    cutoffs();
    printf("overlay-regs: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
