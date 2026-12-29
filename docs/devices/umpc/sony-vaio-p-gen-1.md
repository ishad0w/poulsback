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
| Backlight | Untested | Brightness changes not tested |
| 2D and 3D | Works | X11 copies and scrolling, windowed GLX |
| Video decode (VA-API) | Untested | Profile enumeration only |
| Sleep (S3) | Untested | — |
| Hibernation (S4) | Untested | — |
| CPU power controls | Untested | Optional controls disabled |

## Display

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `display.panel.refresh` | `VGN-P698E` | `59.89` | Hz | Debian 12 (Xorg) | `governor=schedutil, polling=on` | `0.20261222.1832` | Active LVDS timing, 82.00 MHz pixel clock and 1760×778 totals |

## Graphics

Xorg reports EXA and DRI3. With IceWM, `x11perf` completed window copies and scrolling,
and `glxgears` ran in a window. Both IceWM and JWM report the accelerated Intel GMA 500
(PowerVR SGX535) Poulsback renderer in `glxinfo -B` with OpenGL 2.1 and OpenGL ES 2.0.

## Video

The Poulsback MSVDX driver lists MPEG-2, H.264, VC-1 and MPEG-4 Part 2 decode profiles in
`vainfo`. Playback remains untested.

## Sleep and power

Suspend, hibernation and CPU power controls remain untested.

## Quirks

No model-specific quirks observed during the X11 and GLX tests.

## Verification

Debian 12 i386 with Poulsback `0.20261222.1832`, Linux 6.1.193, Xorg 21.1.7 and Mesa 26.3.1.
The desktop checks used IceWM 3.3.1 and JWM 2.4.3 on the internal panel.
