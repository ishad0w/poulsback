# Sony VAIO P (Gen 1)

The first-generation Sony VAIO P (`VGN-P` series) is a pocket laptop with a 1600×768 LVDS
panel. The results here cover the `VGN-P698E`. For the `VPCP11x` series, see
[Sony VAIO P (Gen 2)](sony-vaio-p-gen-2.md).

## Identity

| Field | Value |
| --- | --- |
| Vendor | Sony |
| Model | VAIO P (Gen 1, `VGN-P`) |
| Also sold as | Sony VAIO P Series |
| Platform | Poulsbo (GMA 500) |
| CPU | Intel Atom Z530 (1.60 GHz) |
| GPU PCI ID | `8086:8108` (rev 06) |
| Subsystem ID | `104d:9039` |
| Memory | 2 GiB DDR2 |
| Panel and outputs | 1600×768 LVDS, VGA untested |
| Storage | 128 GB Samsung SSD on SCH PATA |
| Radios and peripherals | Atheros AR928X Wi-Fi, Bluetooth |
| Firmware | Insyde BIOS `R2073U3` |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `VGN-P698E` | Atom Z530 | 2 GiB | 128 GB SSD | Wi-Fi, Bluetooth | `R2073U3` | Debian 12 i386 |

## Boot and setup

The `VGN-P698E` boots the [Debian 12 i386 packages](../../using/install.md) without
model-specific kernel parameters. Xorg selects the Poulsback driver automatically.

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | Native 1600×768 on LVDS |
| External outputs | Untested | VGA disconnected |
| Backlight | Works | Visible dimming and brightening through `acpi_video0` |
| 2D and 3D | Works | X11 copies, scrolling and GLX gears, [Poulscube on X11 and Wayland](#desktop-comparison) |
| Video decode (VA-API) | Partial | Four codecs decoded in hardware, [dropped frames with Xfce compositing](#desktop-comparison) |
| Sleep (S3) | Works | 5/5 suspend-to-RAM cycles with RTC wake |
| Hibernation (S4) | Works | 5/5 image restores in reboot mode, platform power-off untested |
| CPU power controls | Untested | Optional controls disabled |

## Display

Writing 8 → 6 → 3 → 6 → 8 to `acpi_video0/brightness` changed the panel brightness at
each step. Both the visible changes and `actual_brightness` agreed with the requested levels.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `display.panel.refresh` | `VGN-P698E` | `59.89` | Hz | Debian 12 (Xorg) | `governor=schedutil, polling=on` | `0.20261222.1832` | Active LVDS timing, 82.00 MHz pixel clock and 1760×778 totals |

## Graphics

Xorg reports EXA and DRI3. With IceWM, `x11perf` completed window copies and scrolling,
and `glxgears` ran in a window. Both IceWM and JWM report the accelerated Intel GMA 500
(PowerVR SGX535) Poulsback renderer in `glxinfo -B` with OpenGL 2.1 and OpenGL ES 2.0.

The [benchmark collection](../../../benchmark/README.md) ran under JWM without a compositor.
Each median covers three runs after one warm-up. Both GLX cases used a 640×640 window and
swap interval 0.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.2d.x11-copy` | `VGN-P698E` | `249` | ops/s | Debian 12 (Xorg) | `governor=schedutil, operation=copywinwin500, polling=on` | `0.20261222.1832` | 500×500 window copies, 249–250 |
| `gfx.2d.x11-copy` | `VGN-P698E` | `367` | ops/s | Debian 12 (Xorg) | `governor=schedutil, operation=scroll500, polling=on` | `0.20261222.1832` | 500×500 scrolls, 349–369 |
| `gfx.3d.gears-metrics` | `VGN-P698E` | `101.748` | fps | Debian 12 (Xorg) | `governor=schedutil, polling=on` | `0.20261222.1832` | 10 s, 98.102–102.098 |
| `gfx.3d.poulscube-timed` | `VGN-P698E` | `109.116` | fps | Debian 12 (Xorg) | `governor=schedutil, polling=on` | `0.20261222.1832` | 24 s, 108.242–110.138 |

### Desktop comparison

Each pair shows the beta `0.20261222.1832` → development build `0.20261229.7848`.
Both used the same panel mode, benchmark binaries and H.264 clips. Weston and Sway ran
native Wayland clients on the SGX535. The other sessions used Xorg.

| Desktop | Poulscube (fps) | p99 frame time (ms) | 720p drops | 1080p drops |
| --- | ---: | ---: | ---: | ---: |
| JWM | 110.2 → 109.4 | 12.6 → 13.6 | 1 → 5 | 3 → 5 |
| Xfce, compositing off | 110.1 → 112.2 | 20.6 → 17.7 | 1 → 5 | 5 → 3 |
| Xfce, compositing on | 54.1 → 53.1 | 39.4 → 73.2 | 133 → 133 | 162 → 163 |
| LXQt with Openbox | 109.8 → 114.4 | 19.6 → 14.4 | 3 → 2 | 12 → 4 |
| Weston | 189.1 → 272.1 | 16.1 → 11.9 | 6 → 5 | 4 → 8 |
| Sway | 146.3 → 180.2 | 20.1 → 14.6 | 6 → 8 | 7 → 4 |

Poulscube ran three times for 6 s at 640×640 with swap interval 0, separately from the
24 s [graphics benchmark](#graphics). The table gives the median swap rate and median of
the three 99th-percentile frame times. The panel refreshes at 59.89 Hz.

Weston showed the largest change in swap rate, though the two sets of runs overlapped
and median system CPU use rose from 67% to 76%. All three Sway runs on the development
build exceeded the fastest beta run. The same desktops showed smaller changes in
glmark2 ES 2.0 (2023.01). The rates below are medians of three 3 s runs at 640×480.

| Desktop | Build, VBO (fps) | Texture, nearest (fps) | Shading, Gouraud (fps) |
| --- | ---: | ---: | ---: |
| JWM | 111 → 111 | 123 → 122 | 80 → 81 |
| Xfce, compositing off | 104 → 104 | 118 → 122 | 83 → 83 |
| Xfce, compositing on | 53 → 53 | 68 → 69 | 52 → 52 |
| LXQt with Openbox | 116 → 118 | 127 → 136 | 86 → 86 |
| Weston | 155 → 159 | 178 → 181 | 92 → 92 |
| Sway | 115 → 119 | 131 → 129 | 78 → 81 |

mpv played each 300-frame H.264 clip once per session with the
[fullscreen settings](#video). Every clip reached the end with VA-API active and
zero decoder drops. With xfwm4 compositing enabled, mpv dropped over half the frames
at 1080p on both builds. With it disabled, mpv dropped at most five frames per clip.

The composited Xfce tests started 72 s after a fresh login. Each build had only one
such session, so the increase in p99 frame time needs a repeat across boots.

In a separate IceWM 3.3.1 test, `x11perf -scroll500` gave 23.6 scrolls/s on stock
Debian 12, 376 and 375 on the beta, and 372 and 376 on the development build. Each
pass combined three 1 s trials. With vblank disabled, 300×300 `glxgears` medians
over three 5 s samples were 45.0 fps on stock Mesa 22.3.6 (llvmpipe), 178.3 and
149.7 fps on the beta, and 212.6 and 217.8 fps on the development build.

## Video

FFmpeg 5.1.9 decoded H.264 High, MPEG-2 and MPEG-4 Part 2 at 720p30 and 1080p30 through
the Poulsback MSVDX driver. The test clips used 300 frames of `testsrc2` each. The VC-1
Advanced check used the 30-frame, 720×480 [FFmpeg FATE sample](https://fate-suite.ffmpeg.org/vc1/SA10091.vc1).
After VA-API download and conversion to YUV420P, the first 30 frame checksums matched
software decoding for both H.264 clips and the entire VC-1 sample. MPEG-2 and MPEG-4
Part 2 differed from software decoding. Across those first 30 frames the lowest per-frame
PSNR was 71.93 dB for MPEG-2 and 59.97 dB for MPEG-4 Part 2.

mpv 0.35.1 with `--no-config --no-audio --fullscreen --hwdec=vaapi --hwdec-codecs=all`
reported `vaapi[nv12]` for all seven clips, including the two MPEG-4 Simple Profile
streams in Matroska. H.264 dropped 7 frames at 720p and 8 at 1080p on the first run.
Repeating the tests gave 1 and 5 drops respectively. The counts stayed constant from the
first sample after one second to the end of each clip. The initial runs exceeded the
[playback limit](../../development/tests.md#visible-playback-and-performance).

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `video.ffmpeg.hwdownload-720p-cpu` | `VGN-P698E` | `3.608` | s | Debian 12 (FFmpeg 5.1.9) | `governor=schedutil, polling=on` | `0.20261222.1832` | H.264 to NV12, user + system CPU time, 3 warm runs, 3.587–3.657 |
| `video.ffmpeg.hwdownload-1080p-wall` | `VGN-P698E` | `8.357` | s | Debian 12 (FFmpeg 5.1.9) | `governor=schedutil, polling=on` | `0.20261222.1832` | H.264 to NV12, wall time, 3 warm runs, 8.098–8.943 |

## Sleep and power

All five deep suspend-to-RAM cycles resumed on the RTC alarm. The kernel logged
`hpet: Lost 5802 RTC interrupts` on the first wake only. All five hibernation cycles
restored the saved image in reboot mode. Platform power-off remains untested.

All ten cycles preserved the Xorg and JWM session at 1600×768. After each restore,
X11 window copies, scrolling and GLX gears ran on the accelerated desktop. VA-API
decoding of the first 30 frames of the 720p H.264 clip matched the software reference
each time.

Immediately after the third hibernation, `x11perf -scroll500` reported 10.5 scrolls/s
over ten repetitions. The same probe reached 367 and 362 scrolls/s after the last two
restores. Five follow-up runs gave a median of 369 scrolls/s.

Optional CPU power controls remained disabled.

## Quirks

During video output setup, mpv logged an OpenGL framebuffer completeness error (36061)
and a texture creation error. Error 36061 appeared twice per H.264 clip on both builds,
including runs with few dropped frames.

Weston 10.0.1 rejected the Firefox ESR 153.9 fullscreen window on both builds with an
`xdg_surface` geometry error (1×1 against a 0×0 fullscreen size). Windowed mode worked.

## Verification

Both builds ran on Debian 12 i386 with Xorg 21.1.7, AC power, stock clocks, `debug=0`,
the `schedutil` governor and background polling active.

- `0.20261222.1832` (Linux 6.1.193, Mesa 26.3.1) was used for the JWM 2.4.3
  benchmark collection, backlight, codec checksums and sleep cycles.
- `0.20261229.7848` (Linux 6.1.196, Mesa 26.3.3) was tested alongside the beta
  in the desktop comparison only.
