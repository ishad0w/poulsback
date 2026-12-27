# Wayland integration

<a id="wayland-desktop"></a>

This page describes what a compositor sees of the hardware overlay plane, how Weston turns a
client's video buffer into a plane framebuffer, and how a VA (video acceleration) client finds
the DRM device under Wayland. Terms such as [buffer object](../../reference/glossary.md#buffer-object)
(BO), [CRTC](../../reference/glossary.md#other-terms) and [PRIME](../../reference/glossary.md#other-terms)
are explained in the glossary.

## Shared screen and verification

Wayland and Xwayland use the shared Gallium screen and the paths described in
[desktop sessions](../../using/desktops.md). When you examine a session, identify the client
library, the compositor's renderer, the negotiated formats and the synchronization.

GPU completion, texture visibility, compositor release and display release are separate
observations. Follow the [Wayland verification procedure](../../development/tests.md#wayland-verification).

## The overlay plane as a compositor sees it

The overlay plane ([display](../kernel/overlay.md#overlay-plane)) is what a compositor sees as a
`DRM_PLANE_TYPE_OVERLAY` plane on either CRTC.

| Property | Value |
| --- | --- |
| `IN_FORMATS` | NV12, YUYV, UYVY, YUV420, YVU420 and, but for Tunnel Creek, XRGB8888 (from a SCANOUT or a CPU_WC buffer) |
| Modifier | LINEAR only |
| `zpos` | 1, immutable |
| `COLORKEY` | 0 (the default): the plane shows over its whole destination, above the primary inside that rectangle |

The stacking with `COLORKEY` 0 is the one Weston's DRM backend assumes for overlays.

A client buffer reaches the plane only as a dma-buf of a CPU_WC poulsback BO with 64-byte pitches
(and, for YUV, 64-byte plane offsets), in one of the YUV formats or XRGB8888 at offset
0. Tunnel Creek's plane takes YUV only, so there the RGB windows below are composited:

- VA surfaces (NV12, CPU_WC, stride and chroma offset multiples of 64) qualify.
- A Wayland EGL window's image without alpha (XRGB8888, CPU_WC at any size,
  [Mesa](index.md#wayland-egl-back-buffers)) qualifies: a fullscreen game that renders below the
  mode and asks `wp_viewport` to stretch it (SDL2's emulated fullscreen modes) is
  scaled by the overlay's scaler, with no composite pass.
- So does an X11 game's DRI3 back buffer under Xwayland 23.1 or later (XRGB8888, CPU_WC at any size
  but the mode's, [Mesa](index.md#wayland-egl-back-buffers)): Xwayland's emulated fullscreen mode (an
  SDL 1.2 or SDL2 X11 game at 640x480) hands the compositor that buffer with a viewport when its
  Present flips the window instead of copying it. The source is at most 960x1080 and a
  downscale stays below 4:1 ([overlay](../kernel/overlay.md#overlay-plane)).
- wl_shm buffers never do.

The primary plane itself shows only a SCANOUT buffer at the mode's size, unscaled: a mode-sized
window image is one, so a compositor can scan it out directly. On Poulsbo a scaled XRGB8888 image
on it is shown by the overlay
([a primary plane's scaled image](../kernel/overlay.md#a-primary-planes-scaled-image)).

The overlay has no rotation property, so under the KMS contract it shows a buffer unrotated. A
compositor must not place a buffer there that needs a turn, such as a window on a
panel rotated by 180 degrees. Inferred: Weston checks the combined transform and composites
such a window. A client that pre-rotates its buffer can still use the plane.

TEST_ONLY commits check the plane without mapping anything.

Compositors differ in whether they use the plane:

- wlroots 0.15 (Debian 12's sway and labwc) ignores overlay planes.
- Weston 10 offloads dma-buf views to them. VA video under Weston shows there on Poulsbo and Oak Trail
  ([zero-copy on Wayland](../video/va-driver.md#zero-copy-playback-on-wayland)).
- Weston 16 can also show a scaled fullscreen EGL window through the overlay on Poulsbo: on the
  primary plane scaled, which the overlay shows ([a primary plane's scaled
  image](../kernel/overlay.md#a-primary-planes-scaled-image)), or on the overlay plane where the
  primary refuses the scale.

    On Oak Trail, which lends no primary, only the overlay plane applies (inferred, not
    measured): a window image at most 960x1080, on the panel's pipe A only while pipe B is off.
    On Tunnel Creek neither applies, and Weston composites the window (inferred, too).

    Weston 16 scans out a mode-sized window image on the primary (on every board): it gets the
    KMS handle it asks for. Its scanout tranche makes the client reallocate with `SCANOUT`,
    which keeps a window image write-combined ([Mesa](index.md#wayland-egl-back-buffers)), so
    the buffer stays eligible.

- wlroots (labwc, sway) scans out only the primary. Before 0.19 it composites a scaled window on
  the GPU; 0.19 and later put it on the primary scaled, which on Poulsbo the overlay shows
  ([a primary plane's scaled image](../kernel/overlay.md#a-primary-planes-scaled-image)). Its
  scanout tranche also keeps the window image write-combined.

## Plane framebuffers from client dma-bufs

Weston makes such a framebuffer in two steps: it imports the client's dma-buf into GBM on its KMS
fd, then asks for each plane's KMS handle.

A video plane, or a write-combined window image (one plane), imported on a primary node answers with
its BO PRIME-imported into that node's file at the first request. A video plane's pitch, offset and
modifier need no handle: any node answers them from the stored layout.

A write-back image (another client's GBM or X11 buffer) is refused, quietly: Weston composites it.

Both planes of one BO (NV12 as a VA surface exports it) give the same handle, which the kernel's
ADDFB2 requires for a YUV framebuffer.

This is the one exception to the rule that the winsys never PRIME-imports into the caller's
namespace (`poulsback_image.c`).

### Handle lifetime

Every import of that dma-buf into the screen is one refcounted image. GBM's import and the GL
renderer's EGL import count alike, since EGL on a GBM device uses GBM's screen. The handle is
closed when the last of them is released.

A GEM handle belongs to the file, not to an import. A caller that PRIME-imports the same dma-buf
into that file itself, or a second screen on the same file, would therefore get the same handle
and lose it at our close. The current users avoid this:

- Weston 10 does neither (no PRIME import of its own; one GBM device).
- wlroots imports client buffers on its own file and never asks GBM for handles.
- The DDX uses no GBM.

## VA clients and `wl_drm`

A VA client finds the DRM device through the compositor's `wl_drm` global, the only Wayland
backend libva 2.17 has. Without it `vaInitialize` fails.

- Mesa is built with `-Dlegacy-wayland=bind-wayland-display`
  ([building](../../development/building.md#mesa)), so a compositor's EGL display offers
  `EGL_WL_bind_wayland_display`, and Weston creates `wl_drm`, naming the render node.
- wlroots creates its own `wl_drm`.
- Mesa's Wayland EGL client uses `wl_drm` only when the compositor sends no default dma-buf
  feedback.
