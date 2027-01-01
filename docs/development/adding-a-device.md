# Adding a device

Use this guide to add a new machine to [Devices](../devices/index.md) or update an existing page. Partial
reports are welcome: fill in what you verified, use `Works`, `Partial`, `Unsupported`, `Untested`
or `Not present` in `Support status` and keep every canonical section heading intact so section
links never break.

## Before opening a pull request

1. **Choose the slug** following [Naming and URL stability](../devices/index.md#naming-and-url-stability):
   `<vendor>-<home-market-model>` in lowercase `kebab-case` (for example `<vendor>-<model>.md`).
   If the hardware was also sold under other regional names, put them in the intro, `Also sold as`
   and [Devices](../devices/index.md).
2. **Collect basic hardware data** on the machine:

    The vendor, model and BIOS version:

    ```sh
    cat /sys/class/dmi/id/sys_vendor /sys/class/dmi/id/product_name /sys/class/dmi/id/bios_version
    ```

    The GPU and its kernel driver:

    ```sh
    lspci -nnk -s 00:02.0
    ```

    The displays and their modes:

    ```sh
    xrandr
    ```

    The OpenGL renderer:

    ```sh
    glxinfo -B
    ```

    The video profiles:

    ```sh
    vainfo
    ```

3. **Copy the template below** into `docs/devices/<form factor>/<slug>.md`, fill in the known fields
   and keep all ten `##` headings in the exact order shown. Follow [Device
   metrics](device-metrics.md) for any measurement tables (the placeholder table under `Graphics`
   may be replaced with
   `Not yet measured.`). See [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md) and
   [Sony VAIO P (Gen 2)](../devices/umpc/sony-vaio-p-gen-2.md) for filled examples.
4. **Register the page** in alphabetical order by path in [Devices](../devices/index.md) and under
   its form factor in `Devices:` in [mkdocs.yml](../../mkdocs.yml). You do not need to edit
   [MAP](../../MAP.md) for individual device pages.
5. **Run the checker** from the repository root:

    ```sh
    python3 -I -B tools/check-project.py check
    ```

6. **Title the pull request** `docs(devices): add <device>` or `docs(devices): update <device>`
   ([pull request titles](../../CONTRIBUTING.md#pull-request-titles)).

## Page template

```markdown
# Vendor Model

Short overview of the machine, including any regional model names and chassis generation.

## Identity

| Field | Value |
| --- | --- |
| Vendor | Vendor name |
| Model | Home-market model name |
| Also sold as | Regional aliases, or — |
| Platform | Poulsbo (GMA 500), Oak Trail or Tunnel Creek (GMA 600), or Cedar Trail (GMA 3600/3650) |
| CPU | Intel Atom Z5xx, Z6xx, E6xx, N2000 or D2000 |
| GPU PCI ID | `8086:8108`, `8086:4102`, `8086:4108` or one of `8086:0be0`–`0bef` |
| Subsystem ID | `xxxx:xxxx` (from `lspci -nnk -s 00:02.0`) |
| Memory | Size, type and speed |
| Panel and outputs | Native panel size/type and external connectors (VGA, HDMI) |
| Storage | PATA / ZIF / SATA / SSD / eMMC interface |
| Radios and peripherals | Built-in Wi-Fi, Bluetooth, 3G/WiMAX, touchscreen or other notable hardware |
| Firmware | BIOS or 32-bit/64-bit UEFI vendor and version |

## Observed variants

| Variant | CPU | RAM | Storage | Radios / options | BIOS / UEFI | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| `SKU-1` | Atom Z5xx | 1 GiB | SSD | Wi-Fi | 1.0 | Initial report |

## Boot and setup

Required kernel command-line parameters, UEFI/GRUB notes and recommended `poulsback-env` settings,
or "No model-specific boot parameters required."

## Support status

| Subsystem | Status | Notes |
| --- | --- | --- |
| Internal display | Untested | — |
| External outputs | Untested | Use `Not present` if the machine has no external video port |
| Backlight | Untested | — |
| 2D and 3D | Untested | — |
| Video decode (VA-API) | Untested | — |
| Sleep (S3) | Untested | — |
| Hibernation (S4) | Untested | — |
| CPU power controls | Untested | — |

## Display

Not yet measured.

## Graphics

| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `gfx.3d.poulscube-timed` | `—` | `—` | fps | — | `baseline` | `—` | Not yet measured |

## Video

Not yet measured.

## Sleep and power

Not yet measured.

## Quirks

No known quirks.

## Verification

No verification runs recorded yet.
```
