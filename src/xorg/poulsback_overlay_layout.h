// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The geometry of the Xv overlay adaptor: a frame's buffer object, the copy of a client's image
 * into it, and where the plane shows a PutImage or why it cannot. */
#ifndef POULSBACK_OVERLAY_LAYOUT_H
#define POULSBACK_OVERLAY_LAYOUT_H

#include "../../include/poulsback/poulsback_pbs1.h"
#include "poulsback_video_layout.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum poulsback_overlay_image {
    POULSBACK_OVERLAY_YV12 = POULSBACK_VIDEO_YV12,
    POULSBACK_OVERLAY_I420 = POULSBACK_VIDEO_I420,
    POULSBACK_OVERLAY_YUY2 = POULSBACK_VIDEO_YUY2,
    POULSBACK_OVERLAY_UYVY = POULSBACK_VIDEO_UYVY,
    POULSBACK_OVERLAY_NV12 = POULSBACK_VIDEO_NV12
};

/* The plane's source limit. */
#define POULSBACK_OVERLAY_MAX_WIDTH 1920u  /* HW-OVL-003 */
#define POULSBACK_OVERLAY_MAX_HEIGHT 1088u /* HW-OVL-003 */
/* Its largest downscale in 16.16 fixed point, as the kernel checks it
 * (docs/internals/kernel/overlay.md#formats): below 4.0, beside an SGX545 exactly 2.0. */
#define POULSBACK_OVERLAY_DOWNSCALE ((4u << 16) - 1)
#define POULSBACK_OVERLAY_DOWNSCALE_SGX545 (2u << 16)

/* A client's image, as QueryImageAttributes answers. NV12 has a luma plane and an interleaved
 * chroma plane of half its rows, both rows of the even width padded to four bytes. */
struct poulsback_overlay_client {
    unsigned width, height, planes;
    int pitch[3], offset[3], size;
};
void poulsback_overlay_client(enum poulsback_overlay_image, unsigned width, unsigned height,
                              struct poulsback_overlay_client *out);

/* QueryImageAttributes' answer: rounds the size in place, fills PITCHES and OFFSETS where given and
 * returns the data's size. */
int poulsback_overlay_answer(enum poulsback_overlay_image, unsigned short *width,
                             unsigned short *height, int *pitches, int *offsets);

/* A frame's buffer object: pitches and plane offsets are multiples of 64, the planes in the
 * client's order (YV12 is DRM's YVU420), the size in whole pages. */
struct poulsback_overlay_frame {
    uint32_t fourcc;
    unsigned width, height, planes;
    uint32_t pitch[3], offset[3];
    size_t size;
};
void poulsback_overlay_frame(enum poulsback_overlay_image, unsigned width, unsigned height,
                             struct poulsback_overlay_frame *out);

/* Copies the client's DATA into DST; both layouts are of the same image and size. */
void poulsback_overlay_copy(const struct poulsback_overlay_client *client,
                            const struct poulsback_overlay_frame *frame, const unsigned char *data,
                            unsigned char *dst);
/* The reverse, for a frame of the ring that the textured adaptor draws. */
void poulsback_overlay_uncopy(const struct poulsback_overlay_client *client,
                              const struct poulsback_overlay_frame *frame, const unsigned char *src,
                              unsigned char *data);

/* A CRTC's rectangle on the screen, and whether the overlay may show there: enabled, outputs on, no
 * rotation or transform, and possible for the plane. */
struct poulsback_overlay_crtc {
    int x, y, width, height;
    bool usable;
};

/* The CRTC's index, the destination in its coordinates and the source in the image, in 16.16 fixed
 * point as SetPlane takes it. */
struct poulsback_overlay_place {
    unsigned crtc;
    int dst_x, dst_y, dst_w, dst_h;
    uint32_t src_x, src_y, src_w, src_h;
};

/* Why the plane does not show a PutImage. */
enum poulsback_overlay_fallback {
    POULSBACK_OVERLAY_PLACED,
    /* No CRTC shows the destination, or the pinned one does not. */
    POULSBACK_OVERLAY_OFFSCREEN,
    /* Unpinned, and the destination reaches two CRTCs (clone mode, a window across outputs). */
    POULSBACK_OVERLAY_STRADDLE,
    /* Its CRTC is off, rotated or transformed. */
    POULSBACK_OVERLAY_UNUSABLE,
    /* The source is over the plane's limit. */
    POULSBACK_OVERLAY_TOO_LARGE,
    /* The visible part is under the plane's minimum or over its downscale. */
    POULSBACK_OVERLAY_SCALE,
};

/* Places PUT of an image of IMAGE_W x IMAGE_H: on the one CRTC the destination reaches (PIN < 0),
 * or on CRTC PIN (XV_PIPE) whatever else it reaches. The destination is clipped to the CRTC and the
 * source cut in proportion. DOWNSCALE is the plane's largest. */
enum poulsback_overlay_fallback poulsback_overlay_place(const struct poulsback_video_put *put,
                                                        unsigned image_w, unsigned image_h,
                                                        const struct poulsback_overlay_crtc *crtcs,
                                                        unsigned n, int pin, uint32_t downscale,
                                                        struct poulsback_overlay_place *out);

/* QueryImageAttributes' answer for PBS1, a VA surface in place (poulsback_pbs1.h): the size is the
 * surface's, even and capped, but the data is the payload. */
int poulsback_overlay_pbs1_answer(unsigned short *width, unsigned short *height, int *pitches,
                                  int *offsets);
/* Reads a PBS1 payload. False when its magic, flags or reserved words are not the format's. The
 * caller checks the layout (poulsback_overlay_pbs1_fits). */
bool poulsback_overlay_pbs1_parse(const unsigned char *data, struct poulsback_pbs1 *out);
/* The NV12 frame of SURFACE in its BO; size is the bytes the frame reaches. */
void poulsback_overlay_pbs1_frame(const struct poulsback_pbs1 *surface, unsigned width,
                                  unsigned height, struct poulsback_overlay_frame *out);
/* The answer to a PBS1 frame the plane does not show for WHY. A source over the plane's limit is
 * the stream's, so "never"; every other reason is the window's or the screen's, so "not now". */
int poulsback_overlay_pbs1_refusal(enum poulsback_overlay_fallback why);
/* Whether the kernel would take FRAME from a BO of BO_SIZE bytes. Checked before AddFB2, so that a
 * client's bad layout costs no kernel call and no log line. */
bool poulsback_overlay_pbs1_fits(const struct poulsback_overlay_frame *frame, uint64_t bo_size);

#endif
