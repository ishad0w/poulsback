# Platforms

Poulsbo and Oak Trail share an SGX535 core profile. They differ in where the
OS finds that core, how the display sends an image, and how the platform
controls power. Apply each observation to the profile it describes.
The [SGX535 platforms](#sgx535-platforms) table lists the PCI identities, and
[Devices](../devices/index.md) holds each model's hardware identity, quirks and baselines.

## SGX535 platforms

Every listed platform carries an SGX535 core. The driver binds the first three, Tunnel Creek with
its own setup and no device result yet ([Tunnel Creek](#tunnel-creek)); the CE4100 has no PCI
match in it.

| Platform | Graphics | GPU PCI identity | Status |
| --- | --- | --- | --- |
| Poulsbo SCH (US15W/US15X, US15L/UL11L) with Atom Z5xx | GMA 500 | `8086:8108`, `8086:8109` | Supported; `8109` has no project device result |
| Moorestown and Oak Trail, Atom Z6xx | GMA 600 | `8086:4100`–`4107` | Supported; device results on `4102` |
| Tunnel Creek, Atom E6xx | GMA 600 | `8086:4108` | Experimental: no device result |
| Atom CE4100 | GMA 500 | `8086:2e5b` | Not supported |

Cedar Trail (Atom N2000/D2000, GMA 3600/3650) has a PowerVR SGX545, not an SGX535; the stock
gma500 driver handles its display, and Poulsback does not support it.

## Graphics identity

The table below gives the chipset-level identities for Poulsbo and Oak Trail. Board subsystem IDs,
firmware versions and fuse words live on each machine's page in [Devices](../devices/index.md).

| Field | Poulsbo (GMA 500) | Oak Trail (GMA 600) |
| --- | --- | --- |
| SGX BAR0 byte offset | `0x40000` | `0x80000` |
| Core and revision words | `0x01130000` / `0x00010201` | `0x01130000` / `0x00010201` |

On Oak Trail ([Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#identity)), the
host bridge is `8086:4110`, the GPU BAR0 is 1 MiB, the aperture is 256 MiB and the separate HDMI
function is `8086:080d`. PCI revision and SGX core revision are separate fields.

The driver requires this core and revision on every machine its PCI match admits. The
`8109` identity is supported by the applicable PSB and Windows mappings.

The bootstrap writes DMS_CTRL (`0xA74`) `0x05188200`: two vertex partitions, four pixel
partitions, 24 event tasks, 32 vertex tasks and 32 pixel tasks. Readiness needs the rest of the
[engine startup sequence](../internals/kernel/engine.md#p3-engine).

## Reset profiles

In the matched revision-121 bring-up, BIF pause and pending-fault clear
precede soft reset. The matched paths use separate reset controls for
engine-wide bring-up and the ISP pair used for raster startup. A shared
reset role across profiles leaves register mapping, field values and
completion conditions to the selected path. [BIF pause](../re/register.md#hw-boot-005--bif-pause-before-the-soft-reset)
and [ISP reset](../re/register.md#hw-boot-002--isp-reset) record the two scopes.

The driver resets the core after a job timeout, a BIF fault or an out of
memory it cannot split, and holds reachable resources after any other unknown outcome. See
[recovery](../internals/kernel/execution.md#recovery), [engine execution](../internals/kernel/engine.md#p3-engine)
and [microkernel startup](./microkernel.md#start-up).

### Core reset after a loss

The core reset of revision 121 runs with host interrupts and `EVENT_PDS_ENABLE` (`0xA58`) 0, as
at power-down, whose first write clears it. A precaution: the PDS has no reset bit, so no routed
event can start a task of the lost program while the units leave reset
([core reset and drain](../re/register.md#hw-boot-006--core-reset-and-requester-drain)).

| Step | Register | Write | Effect |
| ---: | --- | --- | --- |
| 1 | `BIF_CTRL` | pause; if `BIF_INT_STAT` reports a fault, also pause with fault clear, then pause again | A pending fault is cleared |
| 2 | `SOFT_RESET` | `0x7F` | Every unit is in reset |
| 3 | `BIF_CTRL`, `BANK_SET`, `BANK0`, the sixteen requester directory bases | 0, then base 0 at a directory with no valid entry | No requester has a valid mapping |
| 4 | `SOFT_RESET`, then `BIF_CTRL` | `0x7E`, then invalidate | All units but the BIF leave reset |
| 5 | The drain below | while `BIF_INT_STAT` reports a fault | Requests in flight end at a dummy page |
| 6 | `SOFT_RESET` | `0x7F` | Then the bring-up's own reset and program follow |

One pass of the drain in step 5:

1. Read the faulting address from `BIF_FAULT`.
2. Write `SOFT_RESET` `0x7F`.
3. Map the address to a dummy page and clear the event status.
4. Write `0x7E` and the invalidate, so that the request completes at the dummy page.
5. Clear the mapping.

The vendor loop has no bound; the driver stops after 64 faults.

The registers and bits used:

| Register | Offset | Bits |
| --- | --- | --- |
| `SOFT_RESET` | `0x080` | BIF 0, 2D 1, DPM 2, TA 3, USE 4, ISP 5, TSP 6 |
| `BIF_CTRL` | `0xC00` | pause 1, invalidate 3, fault clear 4 |
| `BIF_INT_STAT` | `0xC04` | fault 13:0 |
| `BIF_FAULT` | `0xC08` | the faulting address |
| `BANK_SET` | `0xC74` | |
| `BANK0` | `0xC78` | |

The vendor sequences also set `BIF_MEM_ARB_CONFIG` (`0xCA0`) to `0xC07C` before step 3; the driver
leaves it as found until the bring-up writes the same value, as the measured probe did.

While every unit is in reset, `BIF_INT_STAT`, `BIF_FAULT` and `BIF_MEM_REQ_STAT` (`0xCA8`) read 0 on
revision 121 ([fault latches in
reset](../re/register.md#hw-boot-007--fault-latches-read-zero-in-reset)): the sequence reads them
only before the reset (step 1) and at `0x7E`.

The reset passed in every measured recovery, at least 30 on three Poulsbo boards and 4 on the Oak
Trail Q550/C: after job timeouts and BIF faults on all four boards, and on two of the Poulsbo boards
also after an out of memory the engine could not split and after a forced loss. No request was in
flight in any of them, so the drain never ran on hardware.

The Windows retail temporary-reset address interpretation remains open.
The discriminating evidence would bind the selected host mapping to the
target BAR and show the write and completion sequence for that reset.
The [retail source profile](../re/sources.md#windows-retail-2030) identifies the
observed implementation. [Reset interpretation](../re/register.md#hw-boot-003--source-specific-reset-addresses)

## Poulsbo timing

On the Dell, the CPU lacks ARAT and TSC stops below C2. Deep idle relies on HPET broadcast. With
deep idle enabled, the system can stall for about 300 s.

Linux programs the broadcast HPET comparator as a 32-bit one-shot, so a match that raises no
interrupt recurs only after 2^32 ticks of the 14.318 MHz counter, 299.97 s. The [missed broadcast
hypothesis](../re/register.md#hw-irq-h001) fits this length; timestamps of the programmed timer, its
broadcast and the CPU wake would separate it from a delayed device interrupt.

The stall is Dell platform behaviour outside the driver
([Dell Inspiron 1210 quirks](../devices/netbooks/dell-inspiron-1210.md#quirks)). While jobs run and
for 100 ms after, the engine holds a 10 µs [CPU latency
limit](../internals/kernel/engine.md#cpu-latency-limit), so engine work never
depends on an HPET broadcast wake. Booting with `intel_idle.max_cstate=1` keeps the CPU out
of the deep idle states and avoids the stall; see
[troubleshooting](../using/troubleshooting.md#troubleshooting).

The matched Dell VBIOS and Linux clock decoders agree for selectors 0–5
and give 200 MHz and 266 MHz respectively for selectors 6/7. Retain the
active selector and the applicable decoder alongside any calculated
frequency. Access to the message bus programs a selector and needs
serialization. The [captured clock method](../re/findings/runtime-render-state.md#clock-and-power)
uses timer wraps and the elapsed clock during an interval without power-off.

## Firmware and power observations

The [Q550/C](../devices/tablets/fujitsu-stylistic-q550.md#boot-and-setup) uses 32-bit UEFI. The observed
Linux boot hangs during the EFI runtime virtual-address switch. With `efi=noruntime`, GRUB boots
through `EFI/BOOT/BOOTIA32.EFI` and EFI variables are unavailable during runtime.

ACPI battery and AC fields provide battery power information in their own
units. Static AML offsets and expressions require the runtime relocation
and transport to read live state. CPU temperature and AC status do not
supply graphics temperature, watts or frequency.

Validate firmware
extraction using declared extents and checksums. [Panel and firmware observations](display.md#panel-timing)

## Oak Trail power and resume

The stock gma500 Oak Trail sleep path uses an unpopulated OSPM base on the
Q550/C. Its port arithmetic therefore reaches `0x20` and `0x30`.

The
applicable PUnit source exposes the OSPM base at PUnit offset `0x78`
and APM at `0x7a`, read as ports `0x1100` and `0x1180` on this board.
Stock gma500 keeps a runtime-PM reference; the unsafe path was identified
in source and was not exercised through stock suspend or hibernation.

Poulsback reads both ports at load through the Lincroft host bridge (`8086:4110`) on every Oak Trail
board and uses them only when they pass its checks; the Q550/C must report its own. System sleep is
admitted wherever they did. A powered-island read of all ones leaves state unknown.

On the Q550/C, console and X S3 cycles resumed display, GLX, 3D and 2D in the same boot; it is the
qualified board, and other boards are enabled without that evidence.

The same board can report an IOCK NMI during kernel timekeeping resume
before device resume and pause about 2 s. This also occurs without the
driver and with HPET disabled. The pause is the kernel's IOCK handler, which
waits 2 s before it re-enables the line. [Sleep admission](../internals/kernel/execution.md)

When firmware returned control after S3 on the Q550/C, APM and display-island
status both read zero. The graphics, decode and encode islands were powered
at that point. The driver then powered the video islands down again. Shutdown
follows unbind's custody rules and returns the video islands powered, unless the firmware
had both off at load. See
[HDMI and panel behavior](display.md).

## Tunnel Creek

Tunnel Creek (Atom E6xx, GPU `8086:4108`) pairs the SGX535 with Oak Trail's display block, but
its GTT, clocks, power and second display function differ. The driver binds `4108` with its own
chip setup, written from EMGD's Tunnel Creek code ([sources](../re/sources.md)). Every write it
adds on a shared path is gated on `4108` exactly, so Poulsbo and Oak Trail run the code they ran
before. The driver has not run on a Tunnel Creek board: the claims below are EMGD's behaviour,
and the driver's side of each is checked on host models only.

<a id="hw-tnc-001"></a>**HW-TNC-001, unset GTT.** Tunnel Creek firmware may leave the GTT unset:
`PGETBL_CTL` reads 0, so the table root would be physical address 0. EMGD's Tunnel Creek path
tests for exactly that and builds its own table. The driver never enables or writes a table
rooted at 0 (that would be low RAM); on `4108` it builds its own table instead (HW-TNC-005).

<a id="hw-tnc-002"></a>**HW-TNC-002, two display functions.** `4108` holds pipe A, the integrated
LVDS port, the planes and VGA (Oak Trail's display block); the second function `8086:8182` holds
the SDVO port, its PLL, a second copy of pipe B's timing registers and the GMBUS. The LVDS panel's
DDC has no GMBUS: EMGD bit-bangs it on the LPC bridge's GPIO pair (GPIOSUS 3 clock, 4 data), the
pins gma500's Oak Trail LPC-GPIO bus uses, so the driver reads the LVDS EDID on that bus alone,
never on the system's I²C adapter `i2c_bus`. On `4108` the driver drives the SGX, pipe A and the
LVDS only: the MSVDX and Topaz video engines are refused before any power or register access (no
video is advertised), and the SDVO function is not driven.

<a id="hw-tnc-003"></a>**HW-TNC-003, clock and power.** EMGD reads Tunnel Creek's core clock, the
LVDS PLL's reference, from the fuse word over the host bridge's message port (unit 0x81,
register 9, all byte lanes): the SKU field, bits 14:12, values 0, 1 and 2 give 200, 100 or
166 MHz. EMGD reads only the field's low two bits; the driver refuses any other value, bit 14 set
included, and reads the fuse word only through a Tunnel Creek host bridge (`8086:4114`, or
`4115` on the ULP parts), as EMGD does. EMGD gives this chip Poulsbo's power code: the SGX (at MMIO offset `0x80000`, as on Oak
Trail) gets the same clock gating and no power island, PUnit port or runtime power management,
and its PCI function runs without MSI. EMGD's build expects Poulsbo's SGX535 revision; the
driver's identity gate is the same as on the other IDs and, on `4108`, logs the words it read
when it refuses. The driver's `4108` setup has no backlight control. Runtime suspend and system
sleep refuse `4108`.

<a id="hw-tnc-004"></a>**HW-TNC-004, device 3, ASLE and rotation.** On `4108` the driver takes PCI
device 3 as the second display function only when it is `8086:8182` with its register BAR
assigned; otherwise it has no second function. The OpRegion's ASLE interface is never armed on
`4108`: arming sets the legacy backlight event in both pipes' status registers, and Tunnel Creek's
pipe B status lives on device 3 while the chip drives no backlight (HW-TNC-003). The plane's
180-degree bit is measured on Oak Trail only (HW-GMA600-009) and EMGD's Tunnel Creek code never
sets it, so `4108`'s plane has no rotation property. The overlay's register image is qualified on
Poulsbo and Oak Trail under their FIFO settings ([HW-OVL-006](../re/register.md#hw-ovl-006)), not
under Tunnel Creek's (HW-TNC-007), so `4108` has no overlay plane.

<a id="hw-tnc-005"></a>**HW-TNC-005, a driver-owned GTT.** When `4108`'s firmware leaves the GTT
root 0, EMGD allocates the table in RAM itself, sized by the table BAR (256 KiB for a 256 MiB
aperture), writes the table's physical address alone to `PGETBL_CTL` and runs both the display
and the SGX from it. The driver does the same with its own design: zeroed contiguous pages below
4 GiB, uncached, every aperture entry on the scratch page before the root is written; then the
root is read back (address bits only, as on Oak Trail, HW-GMA600-008) and a root that does not
stick refuses the probe with no further write. A driver-owned table has no stolen memory behind
it: stolen size is 0, so the fbdev console, which scans out of stolen memory, is not set up: the
driver turns off what the firmware left lit, and no text console shows from its bind until a
display server starts; KMS clients use GEM buffers. The driver owns a table only with both the
table and the aperture BAR assigned. The cursor's own image buffer lives in stolen memory too: a cursor in a Poulsback
framebuffer is refused (clients fall back to a software cursor), while one in a gma500 buffer is
fetched in place. Unload writes the firmware's `GMCH_CTRL` and
`PGETBL_CTL` back before the table is freed. A firmware that sets the root keeps the ordinary
path, stolen memory included.

<a id="hw-tnc-006"></a>**HW-TNC-006, the LVDS port word and panel power.** EMGD builds Tunnel
Creek's LVDS port word itself instead of keeping the firmware's: it keeps the firmware's bits in
`0x3e007803`, turns the port on with the A pairs powered (bits 9:8) and SPWG data order (bit 24),
sets bit 20 / 21 for an active-low hsync / vsync and, by default (panel depth 18, dithering on),
the 8-to-6 dither bit 25; a 24-bit panel gets the A3 pair (bits 7:6). Before the port word and
before each panel power change it writes the panel-register unlock word `0xabcd0000` to
`PP_CONTROL`, and after each power-target write it sets `PP_CONTROL` bit 1 (power down on reset).
The driver does the same on `4108`, taking the polarity from the mode and the depth from the EDID
(8 bits per colour: the A3 pair, with the firmware's dither bit kept by the mask; otherwise EMGD's
defaults). Like EMGD with its default panel fitting, it sets no border bit (bit 15). Panel power
delays keep the firmware's values.

<a id="hw-tnc-007"></a>**HW-TNC-007, display FIFO.** When a plane comes on, EMGD writes Tunnel
Creek's display arbitration from the other plane's state: `DSPARB = 0x3232` while it is lit,
otherwise `0x3fff` for plane A alone or `0x3f80` for plane B. It sets bits 9:4 of the display
priority register `0x20f8`, writes its watermarks (`DSPFW1 0x3f8f0404`, `DSPFW2 0x04040f04`,
`DSPFW3 0`, `DSPFW4` and `DSPFW5 0x04040404`, `DSPFW6 0x78`) and sets no display chicken bit for
an LVDS-only configuration. It writes FPA1 with FPA0's value. EMGD writes these words while it
programs the plane, before the plane control word; the driver writes the same words on `4108`
for plane A, the only plane it drives, once its DPMS has turned the pipe and plane on, and none of
them when they go off. Oak Trail's split and watermarks
([HW-GMA600-015](../re/register.md#hw-gma600-015)) do not apply.

<a id="hw-tnc-008"></a>**HW-TNC-008, the SDVO control bus.** EMGD drives Tunnel Creek's SDVO
control bus with the hardware GMBUS of PCI device 3 (pin pair 5, at most 400 kHz) and never
bit-bangs that device's pins; SDVO receivers answer at `0x70` or `0x72`. On `4108` the driver sets
up device 3's GMBUS without GPIO adapters, bit-bang fallback or client probing, sends one SDVO
`GET_DEVICE_CAPS` to each address until one answers, and logs the receiver's vendor, device,
revision and outputs. It creates no SDVO output and writes no SDVO port, PLL or pipe B register:
the receiver's identity decides how an SDVO panel is set up.

Not yet known without a board: whether the driver-owned GTT root sticks, the SGX core's identity
words (another revision makes the identity gate refuse the device), the live LVDS and FIFO words
against EMGD's, and the SDVO receiver. A panel without EDID, VBT or GCT mode gets its mode from
the kernel's EDID loader ([panel description](../internals/kernel/display.md#panel-description-and-mode)).

## Limits

A shared core identification does not transfer Dell display, power or
workload results to the Q550/C. Use the named board conditions for timing
and admission.

## How we know this

[Engine identity](../re/register.md#hw-boot-001--engine-identity),
[clock and ACPI observations](../re/register.md#clocks-acpi-and-firmware-integrity) and
[Q550/C platform claims](../re/register.md#gma-600-reference-fujitsu-q550c) and
[Tunnel Creek claims](../re/register.md#tunnel-creek-gma-600-80864108).
