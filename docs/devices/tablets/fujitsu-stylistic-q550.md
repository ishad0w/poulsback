# Fujitsu STYLISTIC Q550

The Fujitsu STYLISTIC Q550 (tested as the `Q550/C` slate) is an Oak Trail (Intel GMA 600) tablet
powered by the Intel Atom Z670 with a 1280×800 LVDS touchscreen, HDMI output and 32-bit UEFI
firmware.

## Identity

| Field | Value |
| --- | --- |
| Vendor | Fujitsu |
| Model | STYLISTIC Q550 |
| Also sold as | Fujitsu STYLISTIC Q550/C |
| Platform | Oak Trail (GMA 600) |
| CPU | Intel Atom Z670 (1.50 GHz, 1 core / 2 threads) |
| GPU PCI ID | `8086:4102` (PCI rev `04`, SGX core `0x01130000` / rev `0x00010201`, BAR0 1 MiB, SGX offset `0x80000`, aperture 256 MiB); 400 MHz, inferred, not read: the same full-screen pass takes 31.6 ns per output pixel here and 62.5 ns on a 200 MHz GMA 500 |
| Subsystem ID | `10cf:16b5` (host bridge `8086:4110`, HDMI function `01:01.0` `8086:080d`) |
| Memory | 2 GiB DDR2-800 (single 32-bit channel) |
| Panel and outputs | 1280×800 LVDS (58 Hz, pipe A) and HDMI (`8086:080d`, pipe B, with audio) |
| Storage | Internal SSD |
| Radios and peripherals | Wi-Fi, Bluetooth, capacitive touch and N-trig pen (no built-in Ethernet, no VGA, no lid) |
| Firmware | Phoenix SecureCore Tiano 1.25 (32-bit UEFI only, board `FJNB230`, fuse word `0x02b20000` / 200 MHz display core clock) |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `Q550-C` | Atom Z670 | 2 GiB | Internal SSD | Wi-Fi, touch/pen | Phoenix 1.25 (32-bit UEFI) | Qualified Oak Trail board (`FMVNQ4LE`, `FJNB230`) |

## Boot and setup

- **32-bit UEFI (`efi=noruntime` required):** Linux hangs during the EFI runtime virtual-address
  switch on this firmware. Boot through `EFI/BOOT/BOOTIA32.EFI` with `efi=noruntime` on the kernel
  command line; EFI runtime variables are unavailable under Linux
  ([Firmware and power observations](../../hardware/platforms.md#firmware-and-power-observations)).
- **Warm reboots (`reboot=pci`):** Add `reboot=pci` on the kernel command line to avoid occasional
  firmware POST stalls during warm reboots.
- **Operating range:** Keep the stock `gma500` clock and operating range unless a measurement
  qualifies a change.

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | 1280×800 LVDS at ~58.02 Hz; supports 180° hardware plane rotation |
| External outputs | Works | HDMI up to 1920×1080@60 Hz, with HDMI audio |
| Backlight | Works | Firmware `_BCM` through `poulsback-acpi`, 12 levels (0 is dim, not dark); the Oak Trail PWM is not the panel's path |
| 2D and 3D | Works | Xorg/XLibre DDX, Sway 1.7, Weston 10.0.1, labwc, Xwayland, OpenGL 2.1, OpenGL ES 2.0 |
| Video decode (VA-API) | Works | MPEG-2, H.264, MPEG-4 Part 2, VC-1 (1280-wide surfaces use stride 2048) |
| Sleep (S3) | Works | Qualified Oak Trail S3 board (OSPM `0x1100`, APM `0x1180`) |
| Hibernation (S4) | Partial | Works with `HibernateMode=shutdown` or `reboot`; the default platform mode does not resume ([Sleep and power](#sleep-and-power)) |
| CPU power controls | Partial | BIOS leaves external PROCHOT# off; P-state table passes voltage-control checks (with the controls switched on; no lower voltage tried) |

## Display

- **Panel timing:** The descriptor specifies 68.94 MHz with 1408×816 totals (60.00 Hz nominal);
  actual dividers yield about 58.02 Hz (17,218–17,232 µs MSC interval).
- **180° rotation:** Plane A supports 180° rotation via `DSPCNTR` bit 15, `DSPLINOFF` and `DSPSURF`
  ([Oak Trail plane addressing](../../hardware/display.md#oak-trail-plane-addressing)).
- **Backlight:** `/sys/class/backlight/poulsback-acpi` (firmware `_BCM`, levels 0 to 11) dims the
  panel in visible steps; level 0 is dim but readable. The Oak Trail PWM stays at 100 % and does not
  dim it ([Q550/C backlight](../../hardware/display.md#q550c-backlight)).
- **HDMI and audio:** Separate PCI function `01:01.0` (`8086:080d`, 64 KiB BAR0, firmware IRQ reads
  255 before enable). Exercised at 1280×720@60 Hz with both pipes active and HDMI audio (16-DWORD
  ELD buffer, `HCR` `0x427` before the audio packets start, `AUD_CNTL_ST` `0x2023e180` with sound),
  with audio at 1920×1080@60 Hz, and under
  Weston 10.0.1 at 1920×1080@30 Hz
  ([Oak Trail HDMI](../../hardware/display.md#oak-trail-hdmi-discovery)).
- **Overlay plane with HDMI:** Oak Trail shows XRGB8888 on the overlay up to 960×1080 on the
  internal panel only while HDMI is off ([Overlay formats](../../internals/kernel/overlay.md#formats)).
  Oak Trail has no scaled primary plane.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `display.panel.refresh` | `Q550-C` | `58.02` | Hz | Debian 12 | `baseline` | `—` | Actual divider rate (descriptor nominal 60.00 Hz) |
| `display.panel.msc-interval` | `Q550-C` | `—` | us | Debian 12 | `baseline` | `—` | Measured range 17,218–17,232 µs (no median recorded) |

## Graphics

- Sway 1.7 runs with the Poulsback OpenGL ES 2.0 renderer on the 1280×800 internal panel.
- Weston 10.0.1 runs with Poulsback GL composition on HDMI at 1920×1080@30 Hz.
- Xwayland clients under Sway and labwc report direct rendering with the Poulsback OpenGL 2.1
  renderer.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.x11.gtk3-frame-uncomp` | `Q550-C` | `10.8` | ms | Debian 12 (Xorg) | `baseline` | `—` | 1024×675 GTK 3 browser frame, no compositor |

## Video

- **Direct WC reads:** On the Atom Z670, `rep movsb`, `rep movsl` and 16-byte SSE2 loads all read
  write-combined memory at 92–97 MB/s, so on GMA 600 the CPU fallback path maps the surface
  directly instead of taking an extra snapshot. Staged 2D readback still improves 1080p GStreamer,
  FFmpeg and mpv throughput and reduces CPU usage.
- **720p stride:** 720p H.264 decode requires a 2048-byte stride on MSVDX (verified on `Q550-C` with
  the code of release 0.20261217.39941, all 120 frames bit-exact against software).
- **Codec switches:** Without a firmware reload VC-1 Advanced could decode some intra blocks
  incorrectly right after MPEG-4; the driver reloads the firmware there
  ([Codec switches](../../internals/video/va-driver.md#codec-switches)).

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `video.wc-read.sse2` | `Q550-C` | `97` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.glibc-memcpy` | `Q550-C` | `91` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | glibc 2.36, median of 7 |
| `video.wc-read.rep-movsl` | `Q550-C` | `94` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.wc-read.rep-movsb` | `Q550-C` | `94` | MB/s | Debian 12 | `baseline` | `0.20261217.39941` | Median of 7 runs |
| `video.readback.2d-720p` | `Q550-C` | `2.28` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.2d-1080p` | `Q550-C` | `4.99` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-720p` | `Q550-C` | `14.34` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wc-1080p` | `Q550-C` | `32.12` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-720p` | `Q550-C` | `2.85` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.readback.wb-memcpy-1080p` | `Q550-C` | `6.12` | ms | Debian 12 | `baseline` | `0.20261217.39941` | Median of 15 runs |
| `video.gst-x11.720p-va-fps` | `Q550-C` | `26.0` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `Q550-C` | `43` | % | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `Q550-C` | `20.6` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `—` | Software decode (93 % CPU) |
| `video.gst-x11.1080p-va-fps` | `Q550-C` | `20.0` | fps | Void (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-fps` | `Q550-C` | `24.6` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.gst-x11.720p-va-cpu` | `Q550-C` | `61` | % | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Whole-system CPU busy |
| `video.gst-x11.720p-sw-fps` | `Q550-C` | `12.1` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `—` | Software decode |
| `video.gst-x11.1080p-va-fps` | `Q550-C` | `19.2` | fps | Alpine (Xorg, GStreamer 1.28) | `baseline` | `0.20261217.39941` | Warm run, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `Q550-C` | `2.8` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `Q550-C` | `8.2` | s | Void (FFmpeg) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-720p-cpu` | `Q550-C` | `3.1` | s | Alpine (FFmpeg 9.1) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.ffmpeg.hwdownload-1080p-wall` | `Q550-C` | `8.1` | s | Alpine (FFmpeg 9.1) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `Q550-C` | `5.3` | s | Void (mpv) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |
| `video.mpv.vaapi-copy-720p-wall` | `Q550-C` | `5.2` | s | Alpine (mpv) | `baseline` | `0.20261217.39941` | 300 frames, staged 2D readback |

## Sleep and power

- **S3 qualification:** PUnit exposes OSPM base `0x1100` and APM `0x1180` through the Lincroft host
  bridge (`8086:4110`). Console and X11 S3 cycles resume display, GLX, 3D and 2D in the same boot
  ([Oak Trail power and resume](../../hardware/platforms.md#oak-trail-power-and-resume)).
- **Hibernation:** set `HibernateMode=shutdown` under `[Sleep]` in `/etc/systemd/sleep.conf`. With it,
  4/4 cycles restored in the same session; reboot mode restored 11/11, one of them with SMT off. Each
  cycle checked display, 2D, 3D and video.

    The default platform mode writes the image, but the firmware's wake from S4 hands Linux another
    e820 memory map (a reserved range inside its EFI runtime area near `0x7ea4f000` is missing), and
    Linux refuses the image as inconsistent: the machine boots fresh and the session is lost (0/2).

    A plain power-on keeps the map. The firmware has also changed that range between ordinary boots
    on some days, so even shutdown mode can, in rare cases, boot fresh; files already written are
    never lost.

- **SMT off:** suspend to RAM and hibernation also pass with the second logical CPU offline (2/2 and
  1/1); the GPU then stays powered when idle ([limits](../../using/limits.md#sleep-and-hibernation)).
- **GPU idle power island:** Cutting the SGX power island at idle saves 238 mW on the board; waking
  the island takes about 5 ms ([Kernel GPU engine](../../internals/kernel/engine.md#idle-power-down)).
- **BIOS CPU power controls:** External PROCHOT# is disabled by firmware, so `external_prochot`
  does not appear under `/sys/devices/system/cpu/poulsback_cpu_power_control/` (with the controls
  switched on).
- **BIOS P-state table (Atom Z670):** 5 states from 1500 MHz to 600 MHz, BIOS voltages from
  1062.5 mV down to 825 mV (lowest factory voltage 825 mV). The table passes the driver's
  voltage-control checks ([CPU power controls](../../hardware/cpu-power.md#limits)). `reset` and
  suspend to RAM keep the BIOS table; no lower voltage has been tried on this machine.
- **Fast strings:** `IA32_MISC_ENABLE` bit 0 is enabled on both logical CPUs.

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `power.gpu.idle-save` | `Q550-C` | `238` | mW | Debian 12 | `baseline` | `—` | Whole-board idle savings with SGX island off |
| `power.gpu.island-wake` | `Q550-C` | `5` | ms | Debian 12 | `baseline` | `—` | Approximate bring-up time on next job |

## Quirks

- **32-bit UEFI runtime hang:** Requires `efi=noruntime` (see [Boot and setup](#boot-and-setup)).
- **IOCK NMI during S3 resume:** The board can report an IOCK NMI during kernel timekeeping resume
  and pause about 2 s before device resume; this also happens without Poulsback and with HPET
  disabled (it is the kernel's 2 s IOCK handler delay).
- **Firmware GCT uncached conflict in stock `gma500`:** Stock `gma500` mapped the GCT uncached at
  `0x7f579000` against firmware write-back ACPI memory.
- **No built-in keyboard or lid:** Firmware setup requires a USB keyboard.

## Verification

- **Operating systems exercised:** Debian 12, Void Linux, Alpine Linux.
- **Hardware claims linked to this board:** `HW-BOOT-001`, `HW-CPU-001`, `HW-CPU-002`, `HW-CPU-003`,
  `HW-GMA600-001` to `HW-GMA600-006`, `HW-GMA600-008`, `HW-GMA600-009`, `HW-GMA600-011`,
  `HW-GMA600-013` to `HW-GMA600-016`, `HW-MSVDX-009`, `HW-OVL-006` (see
  [Hardware provenance register](../../re/register.md)).
