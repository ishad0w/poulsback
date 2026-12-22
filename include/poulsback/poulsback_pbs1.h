// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* PBS1: a decoded VA surface shown on the overlay plane without a copy (docs/internals/mesa/x-rendering.md#xv).
 * The VA driver (src/va) imports the surface's BO once as a DRI3 pixmap and puts frames through
 * the Xv overlay adaptor (poulsback_xv_overlay.c) as this private image. The wire format is
 * frozen: a change is a new fourcc. No X, xcb or libva headers. */
#ifndef POULSBACK_PBS1_H
#define POULSBACK_PBS1_H

#include <stdint.h>

/* The Xv image id, 'P' 'B' 'S' '1' in memory order (as FOURCC ids are): XvYUV, XvPlanar, one
 * plane, 12 bits per pixel nominal, GUID the four bytes then zeros. The overlay adaptor lists it;
 * the textured adaptor does not. */
#define POULSBACK_PBS1_FOURCC 0x31534250u

/* The pixmap that carries the surface's BO (DRI3 PixmapFromBuffer, one fd): depth 24, bpp 32 (the
 * one bpp DRI3 imports take, drv.c), stride = the NV12 pitch, width = pitch / 4, height = the BO's
 * size / pitch, so that the pixmap covers the whole BO; X takes it as an opaque container. */
#define POULSBACK_PBS1_DEPTH 24

/* XvPutImage of PBS1: width and height are the surface's display size (even; at most the plane's
 * source maximum, POULSBACK_PBS1_MAX_WIDTH x POULSBACK_PBS1_MAX_HEIGHT, which QueryImageAttributes
 * caps at, so the server answers BadValue for a larger one), src_* its crop and drw_*
 * the destination in the window, as for any image. The request's data is this payload, in the
 * client's byte order (a byte-swapped magic is refused: the DDX sees no client). */
#define POULSBACK_PBS1_MAX_WIDTH 1920u  /* HW-OVL-003 */
#define POULSBACK_PBS1_MAX_HEIGHT 1088u /* HW-OVL-003 */
struct poulsback_pbs1 {
    uint32_t magic;         /* POULSBACK_PBS1_FOURCC */
    uint32_t pixmap;        /* the DRI3 pixmap over the surface's BO */
    uint32_t pitch;         /* luma and chroma pitch in bytes */
    uint32_t chroma_offset; /* the interleaved CbCr plane's offset from the BO's start */
    uint32_t flags;         /* POULSBACK_PBS1_* below; other bits zero */
    uint32_t reserved[3];   /* zero */
};
#define POULSBACK_PBS1_SIZE 32u
_Static_assert(sizeof(struct poulsback_pbs1) == POULSBACK_PBS1_SIZE, "PBS1's payload is 32 bytes");
/* The source is BT.709: the plane converts it so where the kernel offers BT.709 (its
 * COLOR_ENCODING), otherwise as BT.601 like every other frame; limited range either way. */
#define POULSBACK_PBS1_BT709 (1u << 0)
#define POULSBACK_PBS1_FLAGS POULSBACK_PBS1_BT709

/* The plane shows where the window holds the colour key, which the DDX paints when the plane
 * first shows in a window or clip and again after the plane was off. A sender that draws another
 * frame into the window (its own GPU path) stops the port first (XvStopVideo); otherwise the key
 * is gone and the plane stays hidden until the clip changes.
 *
 * The checked XvPutImage's answer, the X error code (the same numbers in Xlib and xcb):
 * - SHOWN: on the plane, or nothing to show (the server answers so without asking the driver
 *   when the window is clipped away or X is off its VT);
 * - NOT_NOW (BadAlloc): this frame cannot go on the plane now (the window straddles CRTCs or
 *   shows in clone, an unusable or DPMS-off CRTC, a destination under the plane's minimum or
 *   downscaled four times, a kernel refusal); draw it another way, try again later;
 * - NEVER (BadMatch): never for this surface or display (a bad payload, a pixmap that is not a
 *   CPU_WC import of a poulsback BO, a framebuffer the kernel refuses, the overlay held); the
 *   server also answers BadMatch, before the driver, for a window
 *   that is not depth 24 (the adaptor's one format): never for that window only;
 * - GRABBED (BadAccess): reserved for "another client holds the port"; neither the server nor
 *   the DDX answers it: the server drops a put on a port another client grabbed with
 *   Success (and an XvBusy VideoNotify), so VA learns of a grab from GrabPort's status;
 * - BAD_RECT (BadValue): the source rectangle is outside the image (this frame), or, from the
 *   server before the driver, the image is over the plane's source maximum (never for that
 *   surface). */
#define POULSBACK_PBS1_SHOWN 0
#define POULSBACK_PBS1_BAD_RECT 2
#define POULSBACK_PBS1_NEVER 8
#define POULSBACK_PBS1_GRABBED 10
#define POULSBACK_PBS1_NOT_NOW 11

#endif
