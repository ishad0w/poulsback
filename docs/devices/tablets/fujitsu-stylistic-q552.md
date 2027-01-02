# Fujitsu STYLISTIC Q552

The Fujitsu STYLISTIC Q552 is a Cedar Trail (Intel GMA 3600) tablet with the Intel Atom N2600, a
1280×800 LVDS touchscreen and a 64-bit processor. Support is experimental. All results come from two
tablets in [poulsback-remote-lab](../index.md#remote-lab).

## Identity

| Field | Value |
| --- | --- |
| Vendor | Fujitsu |
| Model | STYLISTIC Q552 |
| Also sold as | — |
| Platform | Cedar Trail (GMA 3600) |
| CPU | Intel Atom N2600 (1.60 GHz, 2 cores / 4 threads, 64-bit) |
| GPU PCI ID | `8086:0be1` (PCI rev `09`, SGX545 revision 1.0.13, BAR0 1 MiB, SGX offset `0x80000`) |
| Subsystem ID | `10cf:1787` (host bridge `8086:0bf1`) |
| Memory | 2 GiB |
| Panel and outputs | 1280×800 LVDS (pipe B) and HDMI; Linux also lists VGA and DisplayPort |
| Storage | 64 GB SATA SSD |
| Radios and peripherals | Wi-Fi (RT3572, on USB), Bluetooth, N-trig touch and pen, two cameras (no built-in Ethernet, no lid) |
| Firmware | Phoenix 1.05 of June 2012 (UEFI and BIOS boot, board `FJNB24A`) |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `FMVNQ6RE` | Atom N2600 | 2 GiB | SATA SSD, or started from a USB stick | Wi-Fi, touch/pen | Phoenix 1.05 | Two tablets: one with Debian 12 amd64, one with Debian 12 i386 |

## Boot and setup

- **`efi=noruntime`:** a start through UEFI, Debian's installer included, needs it on the kernel
  command line. A start the BIOS way does not.
- **Packages:** on Debian 12 amd64 install the [experimental packages](../../using/install.md) for
  amd64, on i386 the ordinary ones. Keep another kernel in the boot menu.
- **Bluetooth:** its firmware file is not in Debian. Nothing of the driver needs it.

## Support status

[Cedar Trail](../../using/limits.md#cedar-trail) has what each of these results covers and what it does
not.

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Works | 1280×800 LVDS, page flips, cursor, screen off and on |
| External outputs | Untested | HDMI and VGA; DisplayPort does not work |
| Backlight | Works | Through the firmware (`acpi_video0`), levels 0 to 11 |
| 2D and 3D | Partial | OpenGL 2.1; no 2D core; [some draws are skipped](../../using/limits.md#what-opengl-skips-on-cedar-trail) |
| Video decode (VA-API) | Partial | H.264, VC-1, MPEG-4 and MPEG-2 on i386, in short clips; not tried on amd64 |
| Sleep (S3) | Unsupported | The driver [refuses it](../../using/limits.md#when-suspend-is-refused) on Cedar Trail |
| Hibernation (S4) | Unsupported | Refused like sleep |
| CPU power controls | Not present | The [controls](../../hardware/cpu-power.md) are for other processors |

## Display

- **Panel timing:** the panel's EDID asks for 69.30 MHz with 1408×822 totals (59.88 Hz).
- **Outputs:** nothing has been connected to them yet
  ([their limits](../../internals/kernel/display.md#outputs-and-limits)).

## Graphics

The results are in [Cedar Trail](../../using/limits.md#cedar-trail). No device metric has been measured
yet.

## Video

The decoder's results and mpv's are in [Cedar Trail](../../using/limits.md#cedar-trail). No device metric
has been measured yet.

## Sleep and power

The driver refuses sleep and hibernation on this tablet, and the machine stays on.

## Quirks

- **Islands not under the driver's control:** the firmware leaves the I/O range of the power islands
  off, so nothing can cut the GPU's power while it idles
  ([Watermarks, vblank and power](../../internals/kernel/display.md#watermarks-vblank-and-power)).

## Verification

- **Tested by:** [poulsback-remote-lab](../index.md#remote-lab), on two tablets.
- **Operating systems exercised:** Debian 12 i386 and Debian 12 amd64, with Linux 6.1.
