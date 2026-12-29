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
| 2D and 3D | Works | X11 copies and scrolling, windowed GLX gears and Poulscube |
| Video decode (VA-API) | Partial | Four codecs decoded in hardware, early frame drops in [mpv](#video) |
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
and a texture creation error. Playback continued to the end of each clip.

## Verification

Debian 12 i386 with Poulsback `0.20261222.1832`, Linux 6.1.193, Xorg 21.1.7 and Mesa 26.3.1.
The desktop checks used IceWM 3.3.1 and JWM 2.4.3 on the internal panel. The measurements
used JWM, AC power, stock clocks and `debug=0`, with the `schedutil` governor and background
polling active.
