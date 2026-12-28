# Dell Inspiron 1210

The Dell Inspiron 1210 (also sold as the Dell Inspiron Mini 12) is a Poulsbo (Intel GMA 500)
netbook built around the Intel Atom Z520 and a 1280×800 LVDS panel.

## Identity

| Field | Value |
| --- | --- |
| Vendor | Dell |
| Model | Inspiron 1210 |
| Also sold as | Dell Inspiron Mini 12 |
| Platform | Poulsbo (GMA 500) |
| CPU | Intel Atom Z520 (1.33 GHz, 1 core / 2 threads) |
| GPU PCI ID | `8086:8108` (PCI rev `06`, SGX core `0x01130000` / rev `0x00010201`, BAR0 offset `0x40000`) |
| Subsystem ID | `1028:02b1` |
| Memory | 1 GiB DDR2 (single channel) |
| Panel and outputs | 1280×800 LVDS (pipe B); external VGA connector (not exercised) |
| Storage | SCH PATA (1.8-inch PATA / SSD) |
| Radios and peripherals | Realtek RTL8102e Ethernet (`r8169`), Wi-Fi, Bluetooth |
| Firmware | Legacy BIOS |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `Inspiron-1210-Z520` | Atom Z520 | 1 GiB | PATA SSD | RTL8102e Ethernet, Wi-Fi | Legacy BIOS | Board `0X605H` |

## Boot and setup

- Add `intel_idle.max_cstate=1` to the kernel command line to avoid the platform's 300-second
  idle HPET broadcast stall (see [Quirks](#quirks) and
  [Poulsbo timing](../../hardware/platforms.md#poulsbo-timing)).
- The stock `poulsback-vaapi` `gstreamer-va` session environment set is recommended
  ([Session environment](../../using/environment.md)).

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | 1280×800 LVDS on pipe B |
| External outputs | Untested | VGA connector has not been exercised |
| Backlight | Works | LVDS panel backlight |
| 2D and 3D | Works | Xorg/XLibre DDX, Wayland (Sway, Weston, labwc), OpenGL 2.1, OpenGL ES 2.0 / 1.1 |
| Video decode (VA-API) | Works | MPEG-2, H.264, MPEG-4 Part 2, VC-1; see 1080p30 note under [Video](#video) |
| Sleep (S3) | Works | Suspend to RAM |
| Hibernation (S4) | Works | Restored in the same session, display, 2D, 3D and video checked after each cycle |
| CPU power controls | Partial | BIOS leaves external PROCHOT# off; P-state table passes voltage-control checks (with the controls switched on; untested on board) |

## Display

- **Panel timing:** The board's raw firmware panel descriptor specifies 68,900 kHz with 1440×823
  totals (58.14 Hz); an alternate timing template gives 70,100 kHz with 1419×823 totals (60.03 Hz,
  20.24 µs line time). See [Display hardware](../../hardware/display.md#panel-timing).
- **Pipe ownership:** The internal LVDS panel runs on pipe B. Reading frame-counter or plane
  registers for disabled pipe A can hang the machine; the driver's status and capture files
  read them only on an active pipe.
- **Scanout BO:** The 1280×800 scanout buffer occupies 4,096,000 write-combined bytes (stride
  5,120 bytes, 1,000 display GTT pages).

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `display.panel.refresh` | `Inspiron-1210-Z520` | `58.14` | Hz | Debian 12 | `baseline` | `—` | Raw firmware descriptor (1440×823); alternate template 60.03 Hz |

## Graphics

- Integration checks cover `glxgears` (300×300, 640×640, fullscreen), `poulscube` and `glxheads`
  with two GLX contexts through DRI3 and Present, plus OpenGL ES-CM 1.1 context creation.
- **Compositor note:** Sway scans out eligible fullscreen buffers directly (about 1 dropped frame
  in 12 s at 720p30 and 1080p30); `labwc` 0.5.3 composites every frame (see [Video](#video)).

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.mesa.texsubimage-l8-720p` | `Inspiron-1210-Z520` | `6.4` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.texsubimage-l8-1080p` | `Inspiron-1210-Z520` | `12.4` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 2 runs of 30 frames |
| `gfx.mesa.draw-20k-rebase` | `Inspiron-1210-Z520` | `1.1` | ms | Debian 12 (Xorg) | `baseline` | `0.20261217.39941` | 20,000 triangles, rebased indices |
| `gfx.x11.gtk3-frame-uncomp` | `Inspiron-1210-Z520` | `9.0` | ms | Debian 12 (Xorg) | `baseline` | `—` | 1024×675 GTK 3 browser frame, no compositor |
| `gfx.sgx.usse-inst-rate` | `Inspiron-1210-Z520` | `478.1` | Minst/s | Debian 12 | `baseline` | `—` | Measured USSE throughput |
| `gfx.sgx.vertex-loop-rate` | `Inspiron-1210-Z520` | `148.7` | Minst/s | Debian 12 | `baseline` | `—` | 84 instructions, 4096 vertices |
| `gfx.sgx.loop-occupancy-alu` | `Inspiron-1210-Z520` | `2.01` | x | Debian 12 | `baseline` | `—` | 16 instances against full occupancy |
| `gfx.sgx.loop-occupancy-tex` | `Inspiron-1210-Z520` | `1.84` | x | Debian 12 | `baseline` | `—` | 16 instances against full occupancy |
| `gfx.mk.poll-iter` | `Inspiron-1210-Z520` | `576.5` | ns | Debian 12 | `baseline` | `—` | Idle USSE register poll iteration |

## Video

- **1080p30 zero-copy limit:** Converting and scaling each decoded 1080p30 picture through the 3D
  core takes about 33.5 ms on the Atom Z520, slightly above the 33.3 ms frame period. Plain `mpv`
  playback drops 0–1 frames in 12 s (up to 4 in some runs); 720p30 plays with no drops.
- **labwc 0.5.3 fullscreen drops:** Because labwc 0.5.3 has no direct scanout, fullscreen video
  drops about 50 of 360 frames at 720p30 and 115 of 360 at 1080p30 in 12 s (compositor limit, not
  a decoder limit).
- **X11 GStreamer (`xvimagesink`):** With `gstreamer-va` enabled on Void (glibc), 720p30 H.264
  plays at about 16.4 fps at 31 % CPU busy (against 17.5 fps at 87 % CPU in software) and 1080p30
  at 13.9 fps. For zero-copy playback use Weston with `waylandsink` (30 fps at 720p and 1080p) or
  X11 `vaapisink`.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `video.wc-read.sse2` | `Inspiron-1210-Z520` | `98` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.glibc-memcpy` | `Inspiron-1210-Z520` | `95` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | glibc 2.36, median of 7 |
| `video.wc-read.rep-movsl` | `Inspiron-1210-Z520` | `35` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.rep-movsb` | `Inspiron-1210-Z520` | `9` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.readback.2d-720p` | `Inspiron-1210-Z520` | `2.92` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.2d-1080p` | `Inspiron-1210-Z520` | `6.23` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-720p` | `Inspiron-1210-Z520` | `14.08` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-1080p` | `Inspiron-1210-Z520` | `31.68` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-720p` | `Inspiron-1210-Z520` | `2.76` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-1080p` | `Inspiron-1210-Z520` | `6.01` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.gst-x11.720p-va-fps` | `Inspiron-1210-Z520` | `16.4` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `Inspiron-1210-Z520` | `31` | % | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `Inspiron-1210-Z520` | `17.5` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `—` | Software decode (87 % CPU) |
| `video.gst-x11.1080p-va-fps` | `Inspiron-1210-Z520` | `13.9` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `Inspiron-1210-Z520` | `3.3` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `Inspiron-1210-Z520` | `9.5` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `Inspiron-1210-Z520` | `6.1` | s | Void (mpv) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.msvdx.bit26-resubmit` | `Inspiron-1210-Z520` | `35` | ms | Debian 12 | `baseline` | `—` | Median recovery time under load |

## Sleep and power

- **Hibernation:** 5/5 cycles restored in the same session (reboot and shutdown modes), with display,
  2D, 3D and video checked after each; 5/5 suspend-to-RAM cycles with the same checks.
- **BIOS CPU power controls:** The BIOS leaves external PROCHOT# disabled, so `external_prochot`
  does not appear in `/sys/devices/system/cpu/poulsback_cpu_power_control/` (with the controls
  switched on).
- **BIOS P-state table (Atom Z520):** 3 states from 1333 MHz to 800 MHz, BIOS voltages from 1100 mV
  down to 812.5 mV (lowest factory voltage 812.5 mV). The table passes the driver's voltage-control
  checks ([CPU power controls](../../hardware/cpu-power.md#limits)); live writes have not yet been
  tested on this machine.
- **Fast strings:** `IA32_MISC_ENABLE` bit 0 (fast strings) is enabled on both logical CPUs.

## Quirks

- **300-second idle stall (deep C-states / HPET broadcast):** The Atom Z520 lacks ARAT and its TSC
  stops below C2; missed 32-bit HPET broadcast wakes stall the machine for about 300 s even without
  Poulsback loaded. Booting with `intel_idle.max_cstate=1` avoids the stall
  ([Poulsbo timing](../../hardware/platforms.md#poulsbo-timing)).
- **Codec switches:** Without a firmware reload the first MPEG-4 picture after an H.264 MBAFF
  picture could fail on this machine; the driver reloads the firmware there
  ([Codec switches](../../internals/video/va-driver.md#codec-switches)).
- **1 GiB page placement:** With 1 GiB installed, the driver matches this exact firmware board
  identity (`Dell Inc.`, `Inspiron 1210` followed by three spaces, board `0X605H`) and places GPU
  and display pages by physical-address bit A28, and the DPM pool by A29 as well when more than
  512 MiB of low memory is managed: these bits were measured on this model.

    Other boards and missing identities use the chipset's documented bank-bit rule
    ([page placement](../../internals/kernel/memory.md#sch-dram-placement)).

## Verification

- **Operating systems exercised:** Debian 12, Void Linux, Alpine Linux.
- **Hardware claims linked to this board:** `HW-BOOT-001`, `HW-IRQ-003`, `HW-IRQ-H001`,
  `HW-BUS-002`, `HW-CPU-001`, `HW-CPU-002`, `HW-CPU-003`, `HW-DISP-001`, `HW-DISP-002`,
  `HW-DISP-004`, `HW-DISP-005` (see [Hardware provenance register](../../re/register.md)).
