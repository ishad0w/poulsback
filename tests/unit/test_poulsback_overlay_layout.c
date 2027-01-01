// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The geometry of the DDX's Xv overlay adaptor (src/xorg/poulsback_overlay_layout.c): the
 * client layout per image (the textured adaptor's four, and NV12 with an interleaved chroma
 * plane), the buffer object a frame goes to (pitches and offsets on 64 bytes, as the kernel's
 * YUV framebuffer admits, size in pages), the copy between them, and the placement of a
 * PutImage: the one CRTC its destination reaches or the pinned one, clipped to that CRTC with
 * the source cut in proportion (16.16), and each fallback to the textured adaptor (offscreen,
 * across two CRTCs or a clone, an unusable CRTC, a source over 1920x1088, a visible part under
 * the plane's minimum or downscaled four times); and PBS1's attributes answer, payload check,
 * NV12 frame and refusal answers. Expected values are written out by hand.
 * CPU only. */
#include "poulsback_overlay_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define FOURCC(a, b, c, d)                                                                         \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

static void test_client(void)
{
    struct poulsback_overlay_client c;
    /* NV12 721x481: rounded to 722x482, rows of 724, chroma after 482 luma rows. */
    poulsback_overlay_client(POULSBACK_OVERLAY_NV12, 721, 481, &c);
    CHECK(c.width == 722 && c.height == 482 && c.planes == 2);
    CHECK(c.pitch[0] == 724 && c.pitch[1] == 724 && c.offset[0] == 0 && c.offset[1] == 724 * 482);
    CHECK(c.size == 724 * 482 + 724 * 241);
    /* The textured layout for the others: I420 720x480 has Y 720, chroma 360 rows of 240. */
    poulsback_overlay_client(POULSBACK_OVERLAY_I420, 720, 480, &c);
    CHECK(c.planes == 3 && c.pitch[0] == 720 && c.pitch[1] == 360 && c.pitch[2] == 360);
    CHECK(c.offset[1] == 720 * 480 && c.offset[2] == 720 * 480 + 360 * 240);
    CHECK(c.size == 720 * 480 + 2 * 360 * 240);
    poulsback_overlay_client(POULSBACK_OVERLAY_UYVY, 640, 360, &c);
    CHECK(c.planes == 1 && c.pitch[0] == 1280 && c.size == 1280 * 360);
    /* QueryImageAttributes: the size rounded in place, only the image's planes written. */
    unsigned short w = 721, h = 481;
    int pitches[3] = {-1, -1, -1}, offsets[3] = {-1, -1, -1};
    CHECK(poulsback_overlay_answer(POULSBACK_OVERLAY_NV12, &w, &h, pitches, offsets) ==
          724 * 482 + 724 * 241);
    CHECK(w == 722 && h == 482 && pitches[0] == 724 && pitches[1] == 724 && pitches[2] == -1);
    CHECK(offsets[0] == 0 && offsets[1] == 724 * 482 && offsets[2] == -1);
    w = 640, h = 360;
    CHECK(poulsback_overlay_answer(POULSBACK_OVERLAY_YUY2, &w, &h, NULL, NULL) == 1280 * 360);
}

static void test_frame(void)
{
    struct poulsback_overlay_frame f;
    /* NV12 1280x720: two planes of 1280-byte rows, chroma at 1280 * 720. */
    poulsback_overlay_frame(POULSBACK_OVERLAY_NV12, 1280, 720, &f);
    CHECK(f.fourcc == FOURCC('N', 'V', '1', '2') && f.planes == 2);
    CHECK(f.pitch[0] == 1280 && f.pitch[1] == 1280 && f.offset[0] == 0 &&
          f.offset[1] == 1280 * 720);
    CHECK(f.size == ((1280u * 720 * 3 / 2 + 4095) & ~4095u));
    /* YV12 722x482: Y rows of 768, then V and U rows of 384 (361 rounded up to 64), each plane
     * on 64 bytes, in the client's order (DRM's YVU420). */
    poulsback_overlay_frame(POULSBACK_OVERLAY_YV12, 722, 482, &f);
    CHECK(f.fourcc == FOURCC('Y', 'V', '1', '2') && f.planes == 3);
    CHECK(f.pitch[0] == 768 && f.pitch[1] == 384 && f.pitch[2] == 384);
    CHECK(f.offset[1] == 768 * 482 && f.offset[2] == 768 * 482 + 384 * 241);
    CHECK(f.offset[1] % 64 == 0 && f.offset[2] % 64 == 0);
    CHECK(f.size == ((768u * 482 + 2 * 384 * 241 + 4095) & ~4095u));
    poulsback_overlay_frame(POULSBACK_OVERLAY_I420, 720, 480, &f);
    CHECK(f.fourcc == FOURCC('Y', 'U', '1', '2') && f.pitch[0] == 768 && f.pitch[1] == 384);
    /* Packed 4:2:2: one plane of two bytes a pixel. */
    poulsback_overlay_frame(POULSBACK_OVERLAY_YUY2, 1366, 768, &f);
    CHECK(f.fourcc == FOURCC('Y', 'U', 'Y', 'V') && f.planes == 1 && f.pitch[0] == 2752);
    poulsback_overlay_frame(POULSBACK_OVERLAY_UYVY, 1920, 1088, &f);
    CHECK(f.fourcc == FOURCC('U', 'Y', 'V', 'Y') && f.pitch[0] == 3840 && f.size == 3840 * 1088);
}

/* Bytes of plane K's row in a frame. */
static unsigned row_bytes(const struct poulsback_overlay_frame *f, unsigned k)
{
    return f->planes == 1 ? 2 * f->width : (k && f->planes == 3) ? f->width / 2 : f->width;
}

static void test_copy(void)
{
    static const enum poulsback_overlay_image images[] = {
        POULSBACK_OVERLAY_YV12, POULSBACK_OVERLAY_I420, POULSBACK_OVERLAY_YUY2,
        POULSBACK_OVERLAY_UYVY, POULSBACK_OVERLAY_NV12};
    for (unsigned i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
        struct poulsback_overlay_client c;
        struct poulsback_overlay_frame f;
        poulsback_overlay_client(images[i], 34, 10, &c);
        poulsback_overlay_frame(images[i], c.width, c.height, &f);
        unsigned char *data = malloc((size_t)c.size), *dst = malloc(f.size);
        CHECK(data && dst);
        for (int b = 0; b < c.size; b++)
            data[b] = (unsigned char)(b * 7 + 3);
        memset(dst, 0xee, f.size);
        poulsback_overlay_copy(&c, &f, data, dst);
        /* Every byte of every row lands at the frame's plane offset and pitch; padding stays. */
        for (unsigned k = 0; k < f.planes; k++) {
            const unsigned rows = k ? f.height / 2 : f.height;
            const unsigned row = row_bytes(&f, k);
            for (unsigned y = 0; y < rows; y++) {
                CHECK(!memcmp(dst + f.offset[k] + y * f.pitch[k],
                              data + c.offset[k] + y * (unsigned)c.pitch[k], row));
                CHECK(dst[f.offset[k] + y * f.pitch[k] + row] == 0xee);
            }
        }
        /* And back: the client's bytes again. */
        unsigned char *back = calloc(1, (size_t)c.size);
        CHECK(back != NULL);
        poulsback_overlay_uncopy(&c, &f, dst, back);
        for (unsigned k = 0; k < f.planes; k++) {
            const unsigned rows = k ? f.height / 2 : f.height;
            const unsigned row = row_bytes(&f, k);
            for (unsigned y = 0; y < rows; y++)
                CHECK(!memcmp(back + c.offset[k] + y * (unsigned)c.pitch[k],
                              data + c.offset[k] + y * (unsigned)c.pitch[k], row));
        }
        free(back);
        free(data);
        free(dst);
    }
}

/* A 1280x800 panel at 0,0 and a 1920x1080 output to its right. */
static const struct poulsback_overlay_crtc two[] = {{0, 0, 1280, 800, true},
                                                    {1280, 0, 1920, 1080, true}};

static enum poulsback_overlay_fallback place(int sx, int sy, int sw, int sh, int dx, int dy, int dw,
                                             int dh, const struct poulsback_overlay_crtc *crtcs,
                                             unsigned n, int pin, struct poulsback_overlay_place *p)
{
    const struct poulsback_video_put put = {sx, sy, sw, sh, dx, dy, dw, dh};
    return poulsback_overlay_place(&put, 1920, 1088, crtcs, n, pin, POULSBACK_OVERLAY_DOWNSCALE, p);
}

/* The panel's plane beside an SGX545 takes exactly half and not a pixel less, per axis. */
static void test_downscale_sgx545(void)
{
    static const struct {
        int w, h;
        enum poulsback_overlay_fallback why;
    } of[] = {{640, 360, POULSBACK_OVERLAY_PLACED},
              {638, 360, POULSBACK_OVERLAY_SCALE},
              {640, 358, POULSBACK_OVERLAY_SCALE},
              /* An odd size rounds in with its source: 640x360 at a scale just under 2. */
              {641, 361, POULSBACK_OVERLAY_PLACED},
              {639, 360, POULSBACK_OVERLAY_SCALE},
              {1280, 720, POULSBACK_OVERLAY_PLACED}};
    struct poulsback_overlay_place p;
    for (unsigned i = 0; i < sizeof(of) / sizeof(of[0]); i++) {
        const struct poulsback_video_put put = {0, 0, 1280, 720, 0, 0, of[i].w, of[i].h};
        CHECK(poulsback_overlay_place(&put, 1280, 720, two, 1, -1,
                                      POULSBACK_OVERLAY_DOWNSCALE_SGX545, &p) == of[i].why);
        CHECK(of[i].why ||
              (p.src_w <= (uint32_t)p.dst_w << 17 && p.src_h <= (uint32_t)p.dst_h << 17));
        CHECK(place(0, 0, 1280, 720, 0, 0, of[i].w, of[i].h, two, 1, -1, &p) ==
              POULSBACK_OVERLAY_PLACED);
    }
}

static void test_place(void)
{
    struct poulsback_overlay_place p;
    /* 1280x720 shown at 100,40 1024x576 on the panel: placed unscaled in the panel's terms. */
    CHECK(place(0, 0, 1280, 720, 100, 40, 1024, 576, two, 2, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 0 && p.dst_x == 100 && p.dst_y == 40 && p.dst_w == 1024 && p.dst_h == 576);
    CHECK(p.src_x == 0 && p.src_y == 0 && p.src_w == 1280u << 16 && p.src_h == 720u << 16);
    /* Fullscreen on the second output: CRTC-relative destination. */
    CHECK(place(0, 0, 1920, 1080, 1280, 0, 1920, 1080, two, 2, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 1 && p.dst_x == 0 && p.dst_w == 1920 && p.src_w == 1920u << 16);
    /* Hanging off the panel's left and top: the visible 924x476 shows source from
     * 100 * 1280 / 1024 = 125 and 100 * 720 / 576 = 125 on. */
    CHECK(place(0, 0, 1280, 720, -100, -100, 1024, 576, two, 1, -1, &p) ==
          POULSBACK_OVERLAY_PLACED);
    CHECK(p.dst_x == 0 && p.dst_y == 0 && p.dst_w == 924 && p.dst_h == 476);
    CHECK(p.src_x == 125u << 16 && p.src_y == 125u << 16);
    CHECK(p.src_w == (uint32_t)(((int64_t)924 * 1280 << 16) / 1024) &&
          p.src_h == (uint32_t)(((int64_t)476 * 720 << 16) / 576));
    /* A crop's own origin adds: source from 16,8 in a 640x360 window cut 1:2 at the bottom. */
    CHECK(place(16, 8, 640, 360, 0, 700, 1280, 720, two, 1, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.dst_h == 100 && p.src_y == 8u << 16 && p.src_h == 50u << 16 && p.src_x == 16u << 16);
    /* Across both outputs: textured, unless pinned; pinned, clipped to the pinned CRTC. */
    CHECK(place(0, 0, 1280, 720, 1000, 0, 1280, 720, two, 2, -1, &p) == POULSBACK_OVERLAY_STRADDLE);
    CHECK(place(0, 0, 1280, 720, 1000, 0, 1280, 720, two, 2, 1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 1 && p.dst_x == 0 && p.dst_w == 1000 && p.src_x == 280u << 16 &&
          p.src_w == 1000u << 16);
    CHECK(place(0, 0, 1280, 720, 1000, 0, 1280, 720, two, 2, 0, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 0 && p.dst_x == 1000 && p.dst_w == 280 && p.src_w == 280u << 16);
    /* Clone mode: two CRTCs over the same screen area. */
    const struct poulsback_overlay_crtc clone[] = {{0, 0, 1280, 800, true},
                                                   {0, 0, 1024, 768, true}};
    CHECK(place(0, 0, 640, 480, 10, 10, 640, 480, clone, 2, -1, &p) == POULSBACK_OVERLAY_STRADDLE);
    CHECK(place(0, 0, 640, 480, 10, 10, 640, 480, clone, 2, 1, &p) == POULSBACK_OVERLAY_PLACED);
    /* Off every CRTC, or off the pinned one, or a pin past the CRTCs. */
    CHECK(place(0, 0, 640, 480, 3200, 0, 640, 480, two, 2, -1, &p) == POULSBACK_OVERLAY_OFFSCREEN);
    CHECK(place(0, 0, 640, 480, 10, 10, 640, 480, two, 2, 1, &p) == POULSBACK_OVERLAY_OFFSCREEN);
    CHECK(place(0, 0, 640, 480, 10, 10, 640, 480, two, 2, 5, &p) == POULSBACK_OVERLAY_OFFSCREEN);
    /* Rotated, transformed or off. */
    const struct poulsback_overlay_crtc rotated[] = {{0, 0, 1280, 800, false}};
    CHECK(place(0, 0, 640, 480, 10, 10, 640, 480, rotated, 1, -1, &p) ==
          POULSBACK_OVERLAY_UNUSABLE);
    /* Over the plane's source limit. */
    CHECK(place(0, 0, 1921, 1080, 0, 0, 1280, 800, two, 1, -1, &p) == POULSBACK_OVERLAY_TOO_LARGE);
    CHECK(place(0, 0, 1920, 1089, 0, 0, 1280, 800, two, 1, -1, &p) == POULSBACK_OVERLAY_TOO_LARGE);
    CHECK(place(0, 0, 1920, 1088, 0, 0, 1280, 800, two, 1, -1, &p) == POULSBACK_OVERLAY_PLACED);
    /* Exactly 4x on one axis alone is refused. */
    CHECK(place(0, 0, 1280, 720, 0, 0, 640, 180, two, 1, -1, &p) == POULSBACK_OVERLAY_SCALE);
    /* Downscale: 4x refused, just under accepted; a sliver under the minimum. */
    CHECK(place(0, 0, 1280, 720, 0, 0, 320, 400, two, 1, -1, &p) == POULSBACK_OVERLAY_SCALE);
    CHECK(place(0, 0, 1280, 720, 0, 0, 321, 181, two, 1, -1, &p) == POULSBACK_OVERLAY_PLACED);
    /* its far edges round in (below), the source with them: the same scale, 320x180 */
    CHECK(p.dst_w == 320 && p.dst_h == 180 && (p.src_w >> 16) == 1276 && (p.src_h >> 16) == 716);
    CHECK(place(0, 0, 640, 480, 1279, 0, 640, 480, two, 1, -1, &p) == POULSBACK_OVERLAY_SCALE);
    CHECK(place(0, 0, 640, 480, 0, 798, 640, 480, two, 1, -1, &p) == POULSBACK_OVERLAY_SCALE);
}

/* The kernel takes only even destination edges in CRTC terms (HW-OVL-003): an odd edge rounds
 * inward, the near edges up and the far edges down, so the plane stays inside the window, and the
 * source follows the rounded destination in proportion (the same scale). */
static void test_place_even(void)
{
    struct poulsback_overlay_place p;
    /* 1280x720 in a 641x361 window at 101,41 on the panel: 640x360 at 102,42, the source from
     * one destination pixel in, over 640 destination pixels' worth. */
    CHECK(place(0, 0, 1280, 720, 101, 41, 641, 361, two, 2, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 0 && p.dst_x == 102 && p.dst_y == 42 && p.dst_w == 640 && p.dst_h == 360);
    CHECK(p.src_x == (uint32_t)(((int64_t)1280 << 16) / 641) &&
          p.src_y == (uint32_t)(((int64_t)720 << 16) / 361));
    CHECK(p.src_w == (uint32_t)(((int64_t)640 * 1280 << 16) / 641) &&
          p.src_h == (uint32_t)(((int64_t)360 * 720 << 16) / 361));
    /* Even origin, odd extent: only the far edges move. */
    CHECK(place(0, 0, 1280, 720, 100, 40, 1025, 577, two, 2, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.dst_x == 100 && p.dst_y == 40 && p.dst_w == 1024 && p.dst_h == 576 && !p.src_x &&
          !p.src_y);
    /* On the second output, rounding is in its terms: screen x 1281 is its column 1, up to 2. */
    CHECK(place(0, 0, 640, 480, 1281, 3, 640, 480, two, 2, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.crtc == 1 && p.dst_x == 2 && p.dst_y == 4 && p.dst_w == 638 && p.dst_h == 478);
    /* Clipped at the CRTC's edge first, then rounded: hanging 99 px off the panel's left. */
    CHECK(place(0, 0, 1280, 720, -99, 0, 1025, 576, two, 1, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.dst_x == 0 && p.dst_w == 926 &&
          p.src_x == (uint32_t)(((int64_t)99 * 1280 << 16) / 1025));
    /* A CRTC of odd origin keeps its own even columns. */
    const struct poulsback_overlay_crtc odd[] = {{1, 1, 1366, 768, true}};
    CHECK(place(0, 0, 640, 480, 1, 1, 640, 480, odd, 1, -1, &p) == POULSBACK_OVERLAY_PLACED);
    CHECK(p.dst_x == 0 && p.dst_y == 0 && p.dst_w == 640 && p.dst_h == 480);
    /* Every placement is even. */
    for (int x = 0; x < 4; x++)
        for (int w = 300; w < 304; w++) {
            CHECK(place(0, 0, 640, 480, 10 + x, 7 + x, w, w, two, 2, -1, &p) ==
                  POULSBACK_OVERLAY_PLACED);
            CHECK(!((p.dst_x | p.dst_y | p.dst_w | p.dst_h) & 1));
            CHECK(p.dst_x >= 10 + x && p.dst_x + p.dst_w <= 10 + x + w);
        }
}

/* PBS1: QueryImageAttributes' answer (even, capped, the payload's 32 bytes), the payload check
 * (magic in this byte order only, the BT.709 flag, nothing else set), the NV12 frame in the
 * surface's BO, and the answers to placement refusals. */
static void test_pbs1(void)
{
    unsigned short w = 1279, h = 719;
    int pitch[3] = {0}, offset[3] = {7};
    struct poulsback_pbs1 in = {.magic = POULSBACK_PBS1_FOURCC,
                                .pixmap = 0x400001,
                                .pitch = 2048,
                                .chroma_offset = 2048 * 1088,
                                .flags = POULSBACK_PBS1_BT709},
                          out;
    struct poulsback_overlay_frame f;
    CHECK(POULSBACK_PBS1_FOURCC == ('P' | 'B' << 8 | 'S' << 16 | (uint32_t)'1' << 24));
    CHECK(poulsback_overlay_pbs1_answer(&w, &h, pitch, offset) == 32 && w == 1280 && h == 720);
    CHECK(pitch[0] == 32 && !offset[0]);
    w = 1920;
    h = 1088;
    CHECK(poulsback_overlay_pbs1_answer(&w, &h, NULL, NULL) == 32 && w == 1920 && h == 1088);
    w = 1921;
    h = 1089;
    CHECK(poulsback_overlay_pbs1_answer(&w, &h, NULL, NULL) == 32 && w == 1920 && h == 1088);
    w = 0;
    h = 1;
    CHECK(poulsback_overlay_pbs1_answer(&w, &h, NULL, NULL) == 32 && !w && h == 2);
    CHECK(poulsback_overlay_pbs1_parse((const unsigned char *)&in, &out));
    CHECK(!memcmp(&in, &out, sizeof(in)));
    struct poulsback_pbs1 bad = in;
    bad.magic = 0x50425331; /* the other byte order */
    CHECK(!poulsback_overlay_pbs1_parse((const unsigned char *)&bad, &out));
    for (unsigned bit = 1; bit < 32; bit++) {
        bad = in;
        bad.flags |= 1u << bit;
        CHECK(!poulsback_overlay_pbs1_parse((const unsigned char *)&bad, &out));
    }
    for (unsigned i = 0; i < 3; i++) {
        bad = in;
        bad.reserved[i] = 0x80000000u;
        CHECK(!poulsback_overlay_pbs1_parse((const unsigned char *)&bad, &out));
    }
    poulsback_overlay_pbs1_frame(&in, 1920, 1080, &f);
    CHECK(f.fourcc == ('N' | 'V' << 8 | '1' << 16 | (uint32_t)'2' << 24) && f.planes == 2);
    CHECK(f.width == 1920 && f.height == 1080 && f.pitch[0] == 2048 && f.pitch[1] == 2048);
    CHECK(!f.offset[0] && f.offset[1] == 2048 * 1088 && f.size == 2048u * 1088u + 2048u * 540u);
    /* The layout check before AddFB2: the BO of 1920x1088 in 2048-byte rows fits exactly. */
    const uint64_t bo = 2048u * 1088u * 3u / 2u;
    CHECK(poulsback_overlay_pbs1_fits(&f, bo) &&
          !poulsback_overlay_pbs1_fits(&f, bo - 2048u * 4u - 1u));
    poulsback_overlay_pbs1_frame(&in, 1920, 1088, &f);
    CHECK(poulsback_overlay_pbs1_fits(&f, bo) && !poulsback_overlay_pbs1_fits(&f, bo - 1));
    struct poulsback_overlay_frame g = f;
    g.width = 1919;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.height = 1087;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.width = g.height = 0;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.height = 0;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.pitch[0] = 100; /* not a multiple of 64 */
    g.width = 64;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.pitch[0] = 1856; /* a multiple of 64 under the width */
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g.width = 1856;
    CHECK(poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.offset[1] += 32;
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo + 64));
    g.offset[1] += 32;
    CHECK(poulsback_overlay_pbs1_fits(&g, bo + 64) && !poulsback_overlay_pbs1_fits(&g, bo + 63));
    g = f;
    g.offset[1] -= 64; /* chroma over the luma's last row */
    CHECK(!poulsback_overlay_pbs1_fits(&g, bo));
    g = f;
    g.pitch[0] = 0x100000u; /* a luma plane of 4 GiB: 0 in 32 bits */
    g.height = 4096;
    g.offset[1] = 0;
    CHECK(!poulsback_overlay_pbs1_fits(&g, UINT64_MAX / 2));
    CHECK(poulsback_overlay_pbs1_refusal(POULSBACK_OVERLAY_TOO_LARGE) == POULSBACK_PBS1_NEVER);
    for (int why = POULSBACK_OVERLAY_OFFSCREEN; why <= POULSBACK_OVERLAY_SCALE + 1; why++)
        CHECK(why == POULSBACK_OVERLAY_TOO_LARGE ||
              poulsback_overlay_pbs1_refusal((enum poulsback_overlay_fallback)why) ==
                  POULSBACK_PBS1_NOT_NOW);
}

int main(void)
{
    test_client();
    test_frame();
    test_copy();
    test_place();
    test_place_even();
    test_downscale_sgx545();
    test_pbs1();
    printf("overlay-layout: %lu checks, 0 failures\n", checks);
    return 0;
}
