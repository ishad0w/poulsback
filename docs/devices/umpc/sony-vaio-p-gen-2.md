# Sony VAIO P (Gen 2)

The second-generation Sony VAIO P (`VPCP11x` series) is a fanless Poulsbo (Intel GMA 500)
pocket laptop with a 1600×768 ultra-wide LVDS panel. For the `VGN-P` series, see
[Sony VAIO P (Gen 1)](sony-vaio-p-gen-1.md).

## Identity

| Field | Value |
| --- | --- |
| Vendor | Sony |
| Model | VAIO P (Gen 2, `VPCP11x`) |
| Also sold as | Sony VAIO P Series (`VPCP115JC`, `VPCP118KX` and regional `VPCP11*` SKUs) |
| Platform | Poulsbo (GMA 500; US15W / US15X depending on SKU) |
| CPU | Intel Atom Z530 (1.60 GHz) or Z550 (2.00 GHz) |
| GPU PCI ID | `8086:8108` (SGX core `0x01130000` / rev `0x00010201`, BAR0 offset `0x40000`) |
| Subsystem ID | Vendor Sony (`104d:xxxx`, varies by SKU) |
| Memory | 2 GiB DDR2 (top of memory at 2 GiB) |
| Panel and outputs | 1600×768 LVDS (8-inch); dongle VGA (untested) |
| Storage | SCH PATA (60 GB SSD on `VPCP115JC`) |
| Radios and peripherals | Wi-Fi, Bluetooth, optional 3G/WiMAX/GPS depending on SKU, accelerometer, pointstick |
| Firmware | Legacy BIOS (leaves `IA32_MISC_ENABLE` fast strings off and external PROCHOT# on) |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `VPCP115JC` | Atom Z530 (1.60 GHz) | 2 GiB | 60 GB PATA SSD | Wi-Fi, Bluetooth | Legacy BIOS | The machine the measurements on this page were made on |
| `VPCP118KX` | Atom Z550 (2.00 GHz) | 2 GiB | SSD | Wi-Fi, Bluetooth | Legacy BIOS | Community testing device ([DoubleDensity](https://github.com/DoubleDensity)) |

## Boot and setup

- No model-specific kernel command-line parameters are required for normal operation.
- For CPU-bound workloads affected by chassis thermal throttling (`BD PROCHOT#`), see the optional
  opt-in controls in [CPU power controls](../../hardware/cpu-power.md) and
  [Sleep and power](#sleep-and-power).

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | 1600×768 LVDS |
| External outputs | Untested | Dongle VGA not yet exercised |
| Backlight | Works | LVDS backlight works; lid close leaves panel powered (see [Quirks](#quirks)) |
| 2D and 3D | Works | Xorg/XLibre DDX, Wayland, OpenGL 2.1, OpenGL ES 2.0 |
| Video decode (VA-API) | Works | MPEG-2, H.264, MPEG-4 Part 2, VC-1 |
| Sleep (S3) | Works | Suspend to RAM verified (12/12 cycles) |
| Hibernation (S4) | Works | Restored in the same session, display, 2D, 3D and video checked after each cycle |
| CPU power controls | Works | `external_prochot` and P-state voltage controls verified on `VPCP115JC` (with the controls switched on) |

## Display

- **Poulsbo display FIFO:** Under `gma500`'s default FIFO split, a scaled overlay with the primary
  plane off underran under memory load (`PIPEBSTAT` bit 31 set, `DOVSTA` stalled). Poulsback's
  `DSPARB` and `G_DEBUG` configuration eliminated the underrun
  ([Poulsbo display FIFO](../../hardware/display.md#poulsbo-display-fifo)).
- **Lid close:** Closing the lid turns off the backlight in hardware while leaving the panel
  powered (see [Quirks](#quirks)).

## Graphics

`VPCP11x` SKUs built with the Intel US15X chipset support running SGX535 at 266 MHz instead of
200 MHz; any measurements taken at 266 MHz must set `gpu-clock=266MHz` in `Conditions`.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.mesa.texsubimage-l8-720p` | `VPCP115JC` | `9.2` | ms | Debian 12 (Xorg) | `fast-strings=off` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.texsubimage-l8-1080p` | `VPCP115JC` | `18.3` | ms | Debian 12 (Xorg) | `fast-strings=off` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.draw-20k-rebase` | `VPCP115JC` | `1.3` | ms | Debian 12 (Xorg) | `fast-strings=off` | `0.20261217.39941` | 20,000 triangles, rebased indices |

## Video

- **BIOS fast strings off:** Because firmware leaves `IA32_MISC_ENABLE` bit 0 clear, CPU reads from
  write-combined memory and software string copies are markedly slower than on other Z5xx boards
  (73 MB/s SSE2, 6 MB/s `rep movsb`). Staged 2D readback and hardware decode provide a large gain
  (on Alpine, 720p30 GStreamer rises from 7.0 fps in software to 16.8 fps at 37 % CPU busy).
- **VC-1 skipped pictures:** A VC-1 skipped picture copies the forward surface WC-to-WC (about
  47 ms for 1080p with glibc, 145 ms with musl on `VPCP115JC`).
- **VC-1 decode error (`HW-MSVDX-010`):** On `VPCP115JC` at 1.6 GHz with deep CPU idle states
  enabled, occasional valid VC-1 pictures fail with `MSVDX CMD_FAILED` (roughly 1 in 600 to 1 in
  7,000 pictures; far more in a window beside 3D; cause open, see
  [VC-1: a failed picture beside 3D](../../internals/video/va-driver.md#vc-1-a-failed-picture-beside-3d)).
- **MTX clock:** Event-poll sampling during H.264 and MPEG-2 decode puts the MSVDX MTX clock at
  about 200 MHz (281 ns per `.Lev_poll` pass;
  [Slice engine](../../hardware/video-firmware.md#slice-engine)).

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `video.wc-read.sse2` | `VPCP115JC` | `73` | MB/s | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.glibc-memcpy` | `VPCP115JC` | `71` | MB/s | Debian 12 | `fast-strings=off` | `0.20261217.39941` | glibc 2.36, median of 7 |
| `video.wc-read.rep-movsl` | `VPCP115JC` | `23` | MB/s | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.rep-movsb` | `VPCP115JC` | `6` | MB/s | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 7 runs |
| `video.readback.2d-720p` | `VPCP115JC` | `2.65` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.2d-1080p` | `VPCP115JC` | `5.56` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-720p` | `VPCP115JC` | `18.92` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-1080p` | `VPCP115JC` | `42.50` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-720p` | `VPCP115JC` | `4.47` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-1080p` | `VPCP115JC` | `9.90` | ms | Debian 12 | `fast-strings=off` | `0.20261217.39941` | Median of 15 runs |
| `video.gst-x11.720p-va-fps` | `VPCP115JC` | `16.8` | fps | Alpine (Xorg, GStreamer 1.28) | `fast-strings=off` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `VPCP115JC` | `37` | % | Alpine (Xorg, GStreamer 1.28) | `fast-strings=off` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `VPCP115JC` | `7.0` | fps | Alpine (Xorg, GStreamer 1.28) | `fast-strings=off` | `—` | Software decode |
| `video.gst-x11.1080p-va-fps` | `VPCP115JC` | `12.4` | fps | Alpine (Xorg, GStreamer 1.28) | `fast-strings=off` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `VPCP115JC` | `3.1` | s | Alpine (FFmpeg 9.1) | `fast-strings=off` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `VPCP115JC` | `7.9` | s | Alpine (FFmpeg 9.1) | `fast-strings=off` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `VPCP115JC` | `6.5` | s | Alpine (mpv) | `fast-strings=off` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.msvdx.mtx-clock` | `VPCP115JC` | `200` | MHz | Debian 12 | `fast-strings=off` | `—` | Estimated from `.Lev_poll` cycle count |
| `video.msvdx.ev-poll` | `VPCP115JC` | `281` | ns | Debian 12 | `fast-strings=off` | `—` | 24 instructions + `INTERRUPT_STATUS` read (55–57 cycles) |

## Sleep and power

- **Hibernation:** 5/5 cycles restored in the same session (reboot mode), with display, 2D, 3D and
  video checked after each; 5/5 suspend-to-RAM cycles with the same checks.

The fanless chassis asserts external PROCHOT# through its embedded controller once its board sensor
reaches about 53 °C, throttling the CPU to 800 MHz well below the CPU's own thermal limit. Both
`external_prochot` and P-state voltage controls are present (with the controls switched on) and
verified on `VPCP115JC`, including CPU offline/online restore
([CPU power controls](../../hardware/cpu-power.md)).

### BIOS P-state table (`VPCP115JC`, Atom Z530)

| Frequency (MHz) | BIOS voltage (mV) |
| --- | --- |
| 1600 | 1100.0 |
| 1333 | 1025.0 |
| 1066 | 937.5 |
| 800 | 850.0 |

### Observed PROCHOT# and voltage steps (`VPCP115JC`)

Under sustained `stress-ng` with the `performance` governor (0.25 s sampling, `HW-CPU-001`):

| Phase | PROCHOT# | Duration (s) | Slowed samples | Mean clock | Peak temp |
| --- | --- | --- | --- | --- | --- |
| 1 | Obeyed | 90 | 41 of 361 | 1510 MHz | — |
| 2 | Ignored | 100 | 0 of 400 | 1600 MHz | 63 °C CPU (53–54 °C board) |
| 3 | Obeyed again | 90 | 148 of 360 | 1270 MHz | — |

Under a verifying load at 1600 MHz (~106 s per step, `HW-CPU-004`):

| Voltage (mV) | Errors | PROCHOT# samples | Mean clock | CPU temp |
| --- | --- | --- | --- | --- |
| 1100.0 (BIOS) | 0 | 6 of 71 | 1546 MHz | 60.1 °C |
| 1050.0 | 0 | 6 of 68 | 1507 MHz | 58.8 °C |
| 1000.0 | 0 | 4 of 73 | 1537 MHz | 58.8 °C |
| 950.0 | 0 | 2 of 70 | 1573 MHz | 57.2 °C |
| 937.5 | 0 | 0 of 72 | 1600 MHz | 56.9 °C |

The steps ran in one order only and PROCHOT# arrives in irregular bursts, so the falling PROCHOT#
count is a hint rather than a proven reduction. Every chip differs; test stability before keeping
any voltage setting.

## Quirks

- **Fast strings disabled by BIOS:** `IA32_MISC_ENABLE` bit 0 is left clear on both CPUs, cutting
  write-back `rep movsb` speed in half and lowering WC read throughput relative to other Atom Z5xx
  machines.
- **Aggressive external PROCHOT# throttling:** See [Sleep and power](#sleep-and-power).
- **Lid close leaves panel powered:** Closing the lid turns off the backlight in hardware while
  leaving the panel powered (`CLID` in the DSDT is never updated by firmware).

## Verification

- **Operating systems exercised:** Debian 12, Alpine Linux.
- **Hardware claims linked to this board:** `HW-CPU-001`, `HW-CPU-002`, `HW-CPU-003`,
  `HW-CPU-004`, `HW-MSVDX-007`, `HW-MSVDX-010` (see
  [Hardware provenance register](../../re/register.md)).
