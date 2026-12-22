# Fujitsu LOOX U/C50N

The Fujitsu FMV-BIBLO LOOX U/C50N (sold internationally as the Fujitsu LifeBook U2010 in
EMEA/APAC and Fujitsu LifeBook U820 in North America) is a Poulsbo (Intel GMA 500) convertible
UMPC with an Intel Atom Z550 and a 1280×800 LVDS touchscreen.

## Identity

| Field | Value |
| --- | --- |
| Vendor | Fujitsu |
| Model | FMV-BIBLO LOOX U/C50N |
| Also sold as | Fujitsu LifeBook U2010 (EMEA/APAC), Fujitsu LifeBook U820 (North America) |
| Platform | Poulsbo (GMA 500) |
| CPU | Intel Atom Z550 (2.00 GHz, 1 core / 2 threads) |
| GPU PCI ID | `8086:8108` (PCI rev `06`, SGX core `0x01130000` / rev `0x00010201`, BAR0 offset `0x40000`) |
| Subsystem ID | `10cf:14bc` |
| Memory | 1 GiB DDR2 |
| Panel and outputs | 1280×800 LVDS (5.6-inch); external VGA output (SDVO, exercised) |
| Storage | SCH PATA (1.8-inch ZIF PATA; tested with ZIF-to-mSATA SSD bridge) |
| Radios and peripherals | Realtek RTL8139 Ethernet (`8139too`), Wi-Fi, Bluetooth, resistive touchscreen |
| Firmware | Phoenix BIOS 1.21 (2009-04-15), legacy BIOS boot, board `FJNB1EE` |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `FMVLUC50N-Z550` | Atom Z550 | 1 GiB | mSATA SSD on ZIF bridge | RTL8139 Ethernet, Wi-Fi, touch | Phoenix 1.21 | Board `FJNB1EE` |

## Boot and setup

- `intel_idle.max_cstate=1` can be added on the kernel command line if deep-idle stalls are
  observed on Poulsbo.
- On Alpine Linux, make the Poulsback kernel the default
  ([how](../../using/install.md#boot-and-check-the-stack)): the boot menu otherwise starts Alpine's
  stock kernel, which can hit an interrupt storm (see [Quirks](#quirks)).

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | 1280×800 LVDS |
| External outputs | Partial | VGA (SDVO, pipe A) worked in overlay captures (BT.709, XRGB8888); not tested with the display FIFO split the driver uses ([Display](#display)) |
| Backlight | Works | LVDS panel backlight |
| 2D and 3D | Works | Xorg/XLibre DDX, Wayland, OpenGL 2.1, OpenGL ES 2.0 / 1.1 |
| Video decode (VA-API) | Works | MPEG-2, H.264, MPEG-4 Part 2, VC-1; 720p and 1080p30 zero-copy without Dell's 33.5 ms limit |
| Sleep (S3) | Works | Suspend to RAM |
| Hibernation (S4) | Works | Restored in the same session, display, 2D, 3D and video checked after each cycle |
| CPU power controls | Works | `external_prochot` and P-state voltage controls verified on board (with the controls switched on) |

## Display

- **External VGA (SDVO):** Pipe A drives the VGA output; BT.709 75 % bar captures at 1280×720 and
  XRGB8888 overlay tests confirmed colour matrix and scanout behaviour
  ([Display hardware](../../hardware/display.md#overlay-colour-and-keying)).
- **Display FIFO:** Under Poulsbo's `DSPARB` split, pipe A (SDVO/VGA) receives 28 cachelines; VGA
  under this split: not measured
  ([Poulsbo display FIFO](../../hardware/display.md#poulsbo-display-fifo)).

## Graphics

OpenGL ES-CM 1.1 context creation and full OpenGL 2.1 / ES 2.0 paths are exercised.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.mesa.texsubimage-l8-720p` | `FMVLUC50N-Z550` | `4.7` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.texsubimage-l8-1080p` | `FMVLUC50N-Z550` | `8.8` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.draw-20k-rebase` | `FMVLUC50N-Z550` | `0.9` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 20,000 triangles, rebased indices |
| `gfx.x11.gtk3-frame-uncomp` | `FMVLUC50N-Z550` | `8.2` | ms | Debian 12 (Xorg) | `baseline` | `—` | 1024×675 GTK 3 browser frame, no compositor |
| `gfx.sgx.usse-inst-rate` | `FMVLUC50N-Z550` | `477.8` | Minst/s | Debian 12 | `baseline` | `—` | Measured USSE throughput |
| `gfx.sgx.loop-occupancy-alu` | `FMVLUC50N-Z550` | `2.01` | x | Debian 12 | `baseline` | `—` | 16 instances against full occupancy |
| `gfx.sgx.loop-occupancy-tex` | `FMVLUC50N-Z550` | `1.96` | x | Debian 12 | `baseline` | `—` | 16 instances against full occupancy |
| `gfx.mk.poll-iter` | `FMVLUC50N-Z550` | `576.5` | ns | Debian 12 | `baseline` | `—` | Idle USSE register poll iteration |

## Video

- **Zero-copy 1080p30:** Not affected by the Atom Z520's 33.5 ms 3D-scaling bottleneck seen on the
  [Dell Inspiron 1210](../netbooks/dell-inspiron-1210.md#video).
- **X11 GStreamer (`xvimagesink`):** With `gstreamer-va` and 2D-staged readback, 720p30 plays at
  26.9 fps (21 % CPU) on Void and 26.6 fps (23 % CPU) on Alpine; 1080p30 reaches 22.4 fps on both.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `video.wc-read.sse2` | `FMVLUC50N-Z550` | `99` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.glibc-memcpy` | `FMVLUC50N-Z550` | `95` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | glibc 2.36 (Void glibc 2.41 also 95 MB/s) |
| `video.wc-read.rep-movsl` | `FMVLUC50N-Z550` | `33` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.rep-movsb` | `FMVLUC50N-Z550` | `9` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.readback.2d-720p` | `FMVLUC50N-Z550` | `2.65` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.2d-1080p` | `FMVLUC50N-Z550` | `5.64` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-720p` | `FMVLUC50N-Z550` | `14.18` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-1080p` | `FMVLUC50N-Z550` | `31.83` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-720p` | `FMVLUC50N-Z550` | `2.10` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-1080p` | `FMVLUC50N-Z550` | `4.44` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.gst-x11.720p-va-fps` | `FMVLUC50N-Z550` | `26.9` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `FMVLUC50N-Z550` | `21` | % | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `FMVLUC50N-Z550` | `26.9` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `—` | Software decode (66 % CPU) |
| `video.gst-x11.1080p-va-fps` | `FMVLUC50N-Z550` | `22.4` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-fps` | `FMVLUC50N-Z550` | `26.6` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `FMVLUC50N-Z550` | `23` | % | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `FMVLUC50N-Z550` | `17.9` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `—` | Software decode (93 % CPU) |
| `video.gst-x11.1080p-va-fps` | `FMVLUC50N-Z550` | `22.4` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `FMVLUC50N-Z550` | `2.6` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `FMVLUC50N-Z550` | `7.3` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `FMVLUC50N-Z550` | `2.7` | s | Alpine (FFmpeg 9.1) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `FMVLUC50N-Z550` | `7.5` | s | Alpine (FFmpeg 9.1) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `FMVLUC50N-Z550` | `4.7` | s | Void (mpv) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `FMVLUC50N-Z550` | `4.6` | s | Alpine (mpv) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.msvdx.bit26-resubmit` | `FMVLUC50N-Z550` | `30` | ms | Debian 12 | `baseline` | `—` | Median recovery time under load |

## Sleep and power

- **Hibernation:** 5/5 cycles restored in the same session (reboot mode), with display, 2D, 3D and
  video checked after each; 5/5 suspend-to-RAM cycles with the same checks.
- **CPU power controls:** The BIOS leaves external PROCHOT# enabled on both logical CPUs, so both
  `external_prochot` and the P-state voltage controls appear (with the controls switched on) under
  `/sys/devices/system/cpu/poulsback_cpu_power_control/` and were verified on the board, including
  CPU hotplug offline/online restore ([CPU power controls](../../hardware/cpu-power.md)).
- **BIOS P-state table (Atom Z550):** 5 states from 2000 MHz to 800 MHz, BIOS voltages from 1100 mV
  down to 850 mV (lowest factory voltage 850 mV).
- **Fast strings:** `IA32_MISC_ENABLE` bit 0 (fast strings) is enabled on both logical CPUs.

## Quirks

- **ZIF-to-mSATA bridge stalls:** Aftermarket mSATA-to-ZIF PATA adapters can trigger occasional
  `ata` hard resets or READ DMA timeouts on this chassis; this is storage bridge hardware behaviour,
  not a graphics driver defect.
- **Alpine stock kernel ACPI GPE storm:** Booting Alpine's stock kernel can hit an ACPI GPE `0x0e`
  storm; use the Poulsback kernel package instead.
- **1 GiB page placement:** With 1 GiB installed, the driver matches this exact firmware board
  identity (`FUJITSU`, `FMVLUC50N`, board `FJNB1EE`) and places GPU and display pages by
  physical-address bit A28, and the DPM pool by A29 as well when more than 512 MiB of low memory is
  managed: these bits were measured on this model.

    Other boards and missing identities use the chipset's documented bank-bit rule
    ([page placement](../../internals/kernel/memory.md#sch-dram-placement)).

## Verification

- **Operating systems exercised:** Debian 12, antiX, Void Linux, Alpine Linux.
- **Hardware claims linked to this board:** `HW-BUS-002`, `HW-CPU-001`, `HW-CPU-002`, `HW-CPU-003`
  (see [Hardware provenance register](../../re/register.md)).
