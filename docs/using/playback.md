# Video playback

For HD video, use **mpv** with VA-API: decoded frames reach the screen without a copy by the CPU.

| Distribution | Which mpv |
| --- | --- |
| Debian 12 | The distribution's own mpv 0.35. It draws a frame in one pass and needs no change. |
| Debian 13, Void, Alpine, Gentoo | The optional `poulsback-mpv` package ([install command](https://repo.poulsback.in/)). It draws in one pass too and turns VA-API on by itself. |

With `poulsback-mpv`, just play the file:

```sh
mpv /path/to/clip.mp4
```

With the distribution's mpv, turn VA-API on:

```sh
mpv --hwdec=vaapi /path/to/clip.mp4
```

To keep that setting, write `hwdec=vaapi` into `~/.config/mpv/mpv.conf`. Outside Debian 12, a
distribution's mpv also needs `profile=fast` ([why](#stock-mpv-defaults)).

On the tested machines in [Devices](../devices/index.md), Debian 12's mpv plays H.264 clips, and
with `--hwdec-codecs=all` MPEG-2 clips, up to 1080p at 30 fps at full rate, fullscreen on X11
without a compositor; the slowest Atoms can drop an occasional frame at 1080p.

mpv decodes MPEG-2 in software by default; add `--hwdec-codecs=all` to decode it in hardware.

On Tunnel Creek 1080p on a full 1920x1080 screen reaches 30 fps only through the overlay plane; drawn by
the 3D engine it stays below.

MPEG-4 Part 2 has its own [limit under mpv](#mpeg-4-part-2-under-mpv).

GStreamer players work as well, but on X11 the `va` plugin copies each frame and stays below 30 fps
at 1080p ([GStreamer](#gstreamer-with-the-va-plugin)).

## Least processor time on X11: the overlay straight from mpv

From mpv 0.36 on, `--vo=vaapi` hands each decoded picture to the overlay plane, without a copy by the
processor and without the 3D engine:

```sh
mpv --vo=vaapi --hwdec=vaapi /path/to/clip.mp4
```

Debian 12's mpv 0.35 has this output but never finds a decoder for it, as it lacks one line that 0.36
has; its `--vo=gpu` above is the way there. On an i386 tablet with a GMA 3600, with that line put into
mpv 0.35, 30 pictures a second took of one processor thread, player and X server together:

| Way | 1280x720 | 1920x1080 |
| --- | --- | --- |
| `--vo=vaapi --hwdec=vaapi` | 25 % | 26 % |
| `--vo=xv --hwdec=vaapi-copy --sws-allow-zimg=no` | 98 % | not measured |
| `--vo=xv --hwdec=vaapi-copy` | 200 % | not measured |

No picture was dropped while it played, in a window that was moved, covered, resized, paused and made
full screen. With `--vo=xv` the processor reads each picture out of the GPU's memory and converts it;
half of the time goes into mpv's conversion with zimg, which the option turns off. On Cedar Trail a
film made smaller than half its size is drawn by the 3D engine, as the overlay there cannot shrink it
so far; on GMA 500 and GMA 600 that begins at a quarter.

## Check decode first

Use `vainfo` on the same display or render node as the player. Look for the stream's codec
profile with the VLD entry point. The built-in firmware
decodes the same profiles on every board; [Cedar Trail](limits.md#cedar-trail) says what was
tested there.

A completed decode produces an NV12 surface. Importing that surface as a dma-buf avoids
CPU readback when the renderer or compositor accepts its plane layout. A compositor can
still draw the image into a composed frame or put it directly on an eligible display plane.

The
[video guide](../internals/video/va-driver.md#reported-codecs-and-observed-output) distinguishes the
reported
profiles from the streams whose output has been checked.

## What plays in hardware, and known limits

The decoder plays MPEG-2, MPEG-4 Part 2 (Simple and Advanced Simple), H.264 up to High profile and
VC-1 (Simple, Main and Advanced; Windows Media Video 9 is Simple and Main) in hardware. `vainfo`
lists the profiles (see [check decode first](#check-decode-first)).

These limits are known; none of them hangs the player or the desktop:

| Limit | What you see | Workaround |
| --- | --- | --- |
| H.264 narrower than 80 pixels, such as a thumbnail | The driver refuses the stream, and the player decodes it in software. | None needed in a player with a fallback, such as mpv; otherwise decode it in software. |
| H.264 vector far above the picture | Rare, mostly 720p and larger: a small patch of pixels a few levels off, for under half a second. | None needed; for an exact decode, `mpv --hwdec=no FILE`. |
| VC-1 Main profile (WMV9) with B pictures | Most pictures exact or off by 1 or 2 levels; up to one in four has a block wrong for one frame, a brief flicker. | None needed; software decoding keeps up only at 360p. |
| MPEG-4 global motion with zoom or rotation (Xvid `-gmc`) | The driver refuses the stream, and the player decodes it in software. | `ffmpeg -hwaccel vaapi` has no fallback: leave out `-hwaccel` for these files. |
| MPEG-4 with video packets (resync markers), Advanced Simple profile | The driver refuses the stream at its first such picture, and the player decodes it in software. Simple-profile files play in hardware. | `ffmpeg -hwaccel vaapi` has no fallback: leave out `-hwaccel` for these files. |
| Interlaced MPEG-4 with B pictures, as in some old Xvid and DivX television recordings | Moving parts tear and flicker in most pictures. Without B pictures, and in progressive files, all is right. | Decode the file in software: `mpv --hwdec=no FILE`, or `ffmpeg` without `-hwaccel`. |
| Very many slices per picture | Nothing for H.264, VC-1 and MPEG-2. An MPEG-4 picture whose video packets do not fit one submission (at most 1024, fewer when their commands fill its 512 KiB) plays in software or is dropped. | Decode such an MPEG-4 file in software. |

The [video guide](../internals/video/va-driver.md#known-decode-limits) explains each limit: when it
happens, why the hardware does it, how it was measured, and why the driver cannot fix it.

## How pictures reach the screen

The player chooses how decoded pictures reach the screen. On X11, a player using VA-API's
`vaPutSurface` can present an eligible picture directly on the overlay. Pictures that miss
overlay eligibility can take the 3D draw path. On Wayland, the compositor decides whether a
shared video buffer goes to a display plane or into its composition.

### X11 desktops

In a user's first session xfwm4 4.18 composites without vsync (`No vsync support in compositor`)
and its output may tear: it starts the compositor as it writes its default settings, before it reads
its `vblank_mode`. In later sessions it presents through the X Present extension. Logging in again,
or turning its compositing off and on, ends the first session's case.
See the [presentation limits](../internals/video/va-driver.md#known-presentation-limits).

Stock xfwm4 4.18 and 4.20 keeps fullscreen windows composited even when they ask to bypass
the compositor. The opt-in `poulsback-xfwm4` package unredirects them, and the opt-in
`poulsback-mpv` package renders mpv's default vo=gpu output in one pass on this GPU. See
[patched mpv, xfwm4 and labwc](../development/building.md#patched-mpv-xfwm4-and-labwc-opt-in).

### Wayland compositors

In the tested wlroots 0.15 configurations, Sway can use direct scanout on the primary
plane, while labwc 0.5.3 composites every frame. To investigate drops, check the decode
path the player selected and whether decode completed or returned an error. Compare that
with the compositor's composition or plane choice, presentation timing and dropped-frame
counts.

See also [Wayland playback](../internals/video/va-driver.md#zero-copy-playback-on-wayland) and
[presentation limits](../internals/video/va-driver.md#known-presentation-limits).

### Interlaced video

For interlaced input, query the active VA video-processing capabilities before selecting
Bob deinterlacing. The [video-processing guide](../internals/video/va-driver.md#video-processing-deinterlacing)
describes the required draw path and accepted surfaces.

## Stock mpv defaults

From mpv 0.37 on, the default `--vo=gpu` pipeline runs two passes at the video size, which is too
heavy for GLSL 1.20: stock mpv showed about 7 to 9 fps at 1080p30. Debian 12's mpv 0.35 renders in
one pass and needs no change. Otherwise use `--profile=fast` (29.9 to 30 fps shown at 1080p30,
windowed under labwc and Weston), or install the opt-in `poulsback-mpv` package, which has light
defaults and the Wayland fullscreen geometry fix.

Stock mpv 0.41 and 0.42 with `--vo=dmabuf-wayland` fullscreen on Weston 15 or 16 can be
disconnected by the compositor because its window is larger than the fullscreen configuration.
`poulsback-mpv` fixes this; windowed playback works.

## When the player copies

A player can read decoded surfaces back into system memory when its rendering path cannot
import the video planes. With mpv on the documented OpenGL ES 2.0 path, select
`--hwdec=vaapi-copy`. Where its desktop OpenGL renderer can import the planes,
`--hwdec=vaapi` can avoid CPU readback. Compare the selected rendering path, resolution and
timing before attributing dropped frames to MSVDX.

On OpenGL ES 2.0, stock mpv before 0.42 needs `hwdec=auto-safe` and never `--opengl-es=yes`:
mpv's ES 2.0 format table has no red-green texture, so its zero-copy path there shows wrong colours.
`auto-safe` takes zero-copy on desktop OpenGL and falls back to `vaapi-copy`. mpv 0.40 and later
import the planes on desktop OpenGL only through GL_EXT_EGL_image_storage; `mpv -v` then logs
`Using EGL dmabuf interop`. See the
[hardware decode and player notes](../internals/video/va-driver.md#hardware-decode-path).

A picture the decoder fails, such as an H.264 picture that
[MSVDX bit 26](../hardware/memory-bus.md#msvdx-bit-26-mtx-command-timeout) ends, also fails its
copy-back: mpv with `vaapi-copy` then decodes the rest of the file in software.

## MPEG-4 Part 2 under mpv

With FFmpeg 5.1 (Debian 12), mpv's `--hwdec=vaapi` decodes MPEG-4 Part 2 (Simple and
Advanced Simple) in software. The FFmpeg decoder asks for its hardware format before it
knows the picture size, so the hardware frame setup sees a 0×0 picture and refuses it, and
mpv falls back to software decoding. The `ffmpeg` command-line tool with `-hwaccel vaapi`
and GStreamer's VA decoder decode the same streams in hardware.

## Weston and mpv

Weston does not move a window to a display plane after its first composited frame. With
`--vo=gpu` fullscreen, Weston composites every frame (about 11 to 12 repaints per second). On
Weston use `--vo=dmabuf-wayland`, which reaches the overlay plane at 30 fps.

## GStreamer with the va plugin

The `va` plugin in gst-plugins-bad accepts only VA drivers it knows by name, so without
`GST_VA_ALL_DRIVERS=1` it lists no features and playbin falls back to software decoding, which
on these machines takes most of the processor (see
[Dell Inspiron 1210 video](../devices/netbooks/dell-inspiron-1210.md#video) and
[below](#gstreamer-slower-with-gstreamer-va)).

GStreamer 1.22 (Debian 12) also gives the plugin's decoders no rank, so players keep choosing the
software `avdec_h264` even when `vah264dec` is there; newer versions rank it first.

The `poulsback-vaapi` package sets `GST_VA_ALL_DRIVERS=1` and
`GST_PLUGIN_FEATURE_RANK=vah264dec:MAX` for every new session through its `gstreamer-va`
[environment set](environment.md), on by default. It changes the decoder of every GStreamer
application.

To try one player with it while the set is off:

```sh
GST_VA_ALL_DRIVERS=1 GST_PLUGIN_FEATURE_RANK=vah264dec:MAX gst-play-1.0 /path/to/clip.mp4
```

To turn it off for your new sessions:

```sh
poulsback-env disable --user gstreamer-va
```

To turn it off for everyone:

```sh
sudo poulsback-env disable gstreamer-va
```

Measured with GStreamer 1.28 (1.26 on one board) and H.264 clips at 30 fps, on a GMA 500 netbook
and a GMA 500 UMPC; the `playbin` row covers every machine in [Devices](../devices/index.md) with
such a number:

| Output | Result |
| --- | --- |
| Weston with `waylandsink`, fullscreen | 30 fps at 720p and 1080p, zero-copy on the overlay plane |
| `playbin` on X11 (`xvimagesink`) | frames are copied; 16 to 27 fps at 720p and 12 to 22 fps at 1080p depending on board (see [Devices](../devices/index.md)) |
| `glimagesink` on X11 | 3 to 11 fps at 720p, under 2 fps at 1080p |
| `glimagesink` under labwc | 10 to 11 fps at 720p, under 4 fps at 1080p; 30 fps on GStreamer 1.26 |
| `waylandsink` under labwc | does not start ("no common format") |

With the `va` plugin, the best output on GMA 500 is therefore Weston with `waylandsink`. The older
gstreamer-vaapi plugin (1.26 and earlier) presents through its own `vaapisink` instead
([on X11](#gstreamer-vaapi-on-x11), [on Wayland](#gstreamer-vaapi-on-wayland)).

### GStreamer slower with `gstreamer-va`

On X11 GStreamer's `va` plugin copies each decoded frame out of the GPU's memory with the
processor before `xvimagesink` shows it; Wayland compositors show the frames without that copy.
The driver makes that copy fast
([reading decoded surfaces](../internals/video/va-driver.md#reading-decoded-surfaces)). On the
tested boards `gstreamer-va` is about as fast as software decoding or faster, at lower CPU load.

Per-device GStreamer 720p and 1080p numbers (`video.gst-x11.*`) are recorded in each board's
**Video** section under [Devices](../devices/index.md) (see [Device metrics](../development/device-metrics.md)).

A player can still be slower with the set, for example one that converts each frame itself. To
tell: the video stutters and `top` shows the player's thread near one full core. Compare with the
set off for one run:

```sh
sink="fpsdisplaysink video-sink=xvimagesink text-overlay=false"
gst-launch-1.0 -v playbin uri=file:///path/to/video.mp4 video-sink="$sink" | grep last-message
env -u GST_VA_ALL_DRIVERS -u GST_PLUGIN_FEATURE_RANK gst-launch-1.0 -v playbin uri=file:///path/to/video.mp4 \
    video-sink="$sink" | grep last-message
```

Each prints its frame rate as it plays (`average:`). If the second is faster, turn the set off for
yourself, then log out and in again:

```sh
poulsback-env disable --user gstreamer-va
```

### gstreamer-vaapi on X11

For GStreamer with the gstreamer-vaapi plugin on Debian 12, select its VA sink explicitly.
The environment setting below lets the plugin use the Poulsback driver.

```sh
GST_VAAPI_ALL_DRIVERS=1 gst-play-1.0 --videosink=vaapisink /path/to/clip.mp4
```

Replace the clip path with a file whose codec the driver reports. For a hand-written pipeline,
put a queue between the decoder and the video sink so decoding can proceed while the sink
waits to present. Clipping, window visibility and the surface format affect whether the
overlay is eligible. The [X11 presentation contract](../internals/video/va-driver.md#zero-copy-playback-on-x11)
lists the conditions and the available alternatives.

On a GMA 3600 a 720p film at 30 fps took 17 % of one processor thread this way, on the overlay and with
no picture dropped.

Two limits of this way:

- Playback can end with `could not render surface` when the window is made smaller while the film plays.
- The driver's video processing does not scale. `vaapipostproc`, which `vaapidecodebin` contains, asks
  for square pixels and stops at the first picture of a film with others. Use
  `vaapih264dec ! vaapisink`, or name `vaapipostproc`'s `width` and `height` as the film's own.

### gstreamer-vaapi on Wayland

Use the VA sink in the compositor session. The compositor owns plane assignment even when
decode is accelerated. Weston 10's DRM backend showed eligible VA dma-bufs on the overlay
on Poulsbo and Oak Trail; this was not tried on Tunnel Creek.

Start Weston, and run the `vaapisink` example [above](#gstreamer-vaapi-on-x11) in that session:

```sh
weston --backend=drm-backend.so --shell=kiosk-shell.so
```

In gstreamer-vaapi 1.22, setting the sink's `fullscreen=true` can crash because it requests
fullscreen before the xdg-shell toplevel exists. Let the shell make the window fullscreen.
