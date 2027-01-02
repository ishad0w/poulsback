# Platforms

Poulsbo and Oak Trail share an SGX535 core profile. They differ in where the
OS finds that core, how the display sends an image, and how the platform
controls power. Apply each observation to the profile it describes.
The [SGX535 platforms](#sgx535-platforms) table lists the PCI identities, and
[Devices](../devices/index.md) holds each model's hardware identity, quirks and baselines.

## SGX535 platforms

Every listed platform carries an SGX535 core. The driver binds the first three, Tunnel Creek with
its own setup ([Tunnel Creek](#tunnel-creek)); the CE4100 has no PCI match in it.

| Platform | Graphics | GPU PCI identity | Status |
| --- | --- | --- | --- |
| Poulsbo SCH (US15W/US15X, US15L/UL11L) with Atom Z5xx | GMA 500 | `8086:8108`, `8086:8109` | Supported; `8109` has no project device result |
| Moorestown and Oak Trail, Atom Z6xx | GMA 600 | `8086:4100`–`4107` | Supported; device results on `4102` |
| Tunnel Creek, Atom E6xx | GMA 600 | `8086:4108` | Experimental: device results on one board, with Linux 6.1 |
| Atom CE4100 | GMA 500 | `8086:2e5b` | Not supported |

## Cedar Trail

Cedar Trail (Atom N2000/D2000, GMA 3600/3650, `8086:0be0`–`0bef`) has a PowerVR SGX545, not an
SGX535, and a display controller of its own, Cedarview. The driver has
[device results](../using/limits.md#cedar-trail) on two tablets of one model, with Linux 6.1, tested by
[poulsback-remote-lab](../devices/index.md#remote-lab).
[Cedarview](../internals/kernel/display.md#cedarview) describes the outputs, and
[GPU cores](../architecture/gpu-cores.md) how the SGX545 differs. The SGX is at BAR 0
offset `0x80000`, as on Oak Trail. The rest of this page is about the SGX535 platforms.

## Graphics identity

The table below gives the chipset-level identities for Poulsbo and Oak Trail; Tunnel Creek's are
[in its own section](#tunnel-creek). Board subsystem IDs,
firmware versions and fuse words live on each machine's page in [Devices](../devices/index.md).

| Field | Poulsbo (GMA 500) | Oak Trail (GMA 600) |
| --- | --- | --- |
| SGX BAR0 byte offset | `0x40000` | `0x80000` |
| Core and revision words | `0x01130000` / `0x00010201` | `0x01130000` / `0x00010201` |

On Oak Trail ([Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#identity)), the
host bridge is `8086:4110`, the GPU BAR0 is 1 MiB, the aperture is 256 MiB and the separate HDMI
function is `8086:080d`. PCI revision and SGX core revision are separate fields.

The driver requires this core and revision on every SGX535 platform it binds; the
[core profile](../architecture/gpu-cores.md#the-core-profile) says what it asks of an SGX545. The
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

The values are SGX535's. SGX545 has no 2D unit in `SOFT_RESET`, so its values are `0x3F` and `0x3E`;
it skips step 1, because the BIF's reset clears its faults, and its fault bits are 15:0. With
`BIF_CTRL` bits 15:8 a requester goes past the page tables, so each pass below writes `BIF_CTRL` 0 before
its `0x3E`, as step 3 does before the first one. The reset of a core at rest left them clear.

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
admitted wherever they did and the memory layout is the one suspend checks
([accepted machines](../internals/kernel/execution.md#accepted-machines-and-states)). A
powered-island read of all ones leaves state unknown.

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

Tunnel Creek (Atom E6xx, GPU `8086:4108`) pairs the SGX535 with Oak Trail's display block, but its
GTT, clocks, power and second display function differ. The driver binds `4108` with its own chip
setup (`kernel/integration/poulsback_tunnel_creek.c`; [sources](../re/sources.md)). What it writes on
a shared path is gated on `4108`; Poulsbo and Oak Trail keep their register sequences.

The driver has run on one Tunnel Creek board, with Linux 6.1, an SDVO-to-HDMI receiver and no LVDS
panel: the SGX, the HDMI output and the video decoder work there. The driver-owned GTT (HW-TNC-005)
and the LVDS port (HW-TNC-006) are checked on host models only: that board's firmware sets a GTT of
its own.

<a id="hw-tnc-001"></a>**HW-TNC-001, unset GTT.** Tunnel Creek firmware may leave the GTT unset:
`PGETBL_CTL` reads 0, so the table root would be physical address 0. The driver never enables or
writes a table rooted there, which would be low RAM; it builds its own (HW-TNC-005).

<a id="hw-tnc-002"></a>**HW-TNC-002, two display functions.** `4108` holds both pipes, their planes
and palettes, the integrated LVDS port and VGA. The second function, `8086:8182` (PCI device 3),
holds the SDVO port, pipe B's PLL, a second copy of pipe B's timings and pipe word, and the GMBUS. The
LVDS panel's DDC is not on the GMBUS but on the LPC bridge's GPIO pair (GPIOSUS 3 clock, 4 data), as on
Oak Trail. The driver reads the LVDS EDID there alone, never on the system's I²C adapter. It
drives the SGX, both pipes, the LVDS and SDVO ports and the MSVDX decoder; it leaves the Topaz encoder
alone.

<a id="hw-tnc-003"></a>**HW-TNC-003, clock and power.** The core clock, the LVDS PLL's reference,
comes from a fuse word read over the host bridge's message port (unit 0x81, register 9, all byte
lanes): bits 14:12 with the values 0, 1 and 2 mean 200, 100 and 166 MHz. The driver refuses any other
value, and reads the word only through a Tunnel Creek host bridge (`8086:4114`, or `4115` on the ULP
parts). The SGX sits at MMIO offset `0x80000`, as on Oak Trail, and is powered as Poulsbo's: clock
gating, no power island and no PUnit port. The identity gate is the same as on the other IDs and
logs the words it read when it refuses. There is no backlight control, and system sleep is
refused. As on the other IDs the device is never runtime-suspended.

<a id="hw-tnc-004"></a>**HW-TNC-004, device 3, ASLE and rotation.** The driver takes PCI
device 3 as the second display function only when it is `8086:8182` with its register BAR assigned;
otherwise it has no second function. It never arms the OpRegion's ASLE interface on `4108`, which
carries the firmware's backlight requests. The plane's 180-degree bit is measured on Oak Trail only
(HW-GMA600-009), so `4108`'s planes have no rotation property.

<a id="hw-tnc-005"></a>**HW-TNC-005, a driver-owned GTT.** When the firmware leaves the GTT root 0, the
driver allocates the table itself, sized by the table BAR (256 KiB for a 256 MiB aperture): zeroed
contiguous pages below 4 GiB, uncached, with every aperture entry on the scratch page before the
table's address is written to `PGETBL_CTL`. Then it reads the root back; a root that does not stick
refuses the probe with no further write. It owns a table only with both the table and the aperture BAR
assigned. A root that is set is the firmware's table only when it lies outside system RAM. In RAM it is
the table of a driver that an earlier kernel ran, whose pages belong to others by now: the driver refuses
the probe before any write (`GTT root … is in system RAM`), and the machine needs a restart.

Such a table has no stolen memory behind it. The fbdev console, which scans out of stolen memory, is
not set up: there is no text console at all, and as the driver turns off what the firmware left lit, the
screen stays dark until a display server starts. The cursor's image buffer lives in stolen memory too, so every cursor image is refused
and clients draw the cursor themselves. Unload writes the firmware's `GMCH_CTRL` and `PGETBL_CTL` back
before it frees the table. A firmware that sets the root keeps the ordinary path, stolen memory
included.

<a id="hw-tnc-006"></a>**HW-TNC-006, the LVDS port word and panel power.** The driver builds the LVDS
port word itself: the firmware's bits in `0x3e007803`, the port on with the A pairs powered (bits 9:8)
and SPWG data order (bit 24), and bit 20 or 21 for an active-low hsync or vsync. A panel whose EDID
gives 8 bits per colour gets the A3 pair (bits 7:6), any other the 8-to-6 dither bit 25; a dither bit
the firmware set stays. The polarities are those of the panel's own mode: a smaller mode is scaled onto
the panel's timings and keeps flags of its own. The border bit (15) stays off. The driver writes the unlock word `0xabcd0000`
to `PP_CONTROL` before the port word and before each panel power change; after each power change it
also sets bit 1 there (power down on reset). Panel power delays keep the firmware's values.

<a id="hw-tnc-007"></a>**HW-TNC-007, display FIFO.** When a pipe comes on, the driver writes the
arbitration from the state of both: `DSPARB = 0x3232` while both run, otherwise `0x3fff` for pipe A
alone or `0x3f80` for pipe B alone. It sets bits 9:4 of the display priority register `0x20f8` and
writes the watermarks (`DSPFW1 0x3f8f0404`, `DSPFW2 0x04040f04`, `DSPFW3 0`, `DSPFW4` and `DSPFW5
0x04040404`, `DSPFW6 0x78`). It writes none of them when a pipe goes off. FPA1 takes FPA0's value. Oak
Trail's split and watermarks ([HW-GMA600-015](../re/register.md#hw-gma600-015)) do not apply.

<a id="hw-tnc-008"></a>**HW-TNC-008, the SDVO control bus.** The driver sets up device 3's GMBUS (pin
pair 5, 100 kHz) without GPIO adapters, bit-bang fallback or client probing; the ports share
the one controller, so one transfer runs at a time, and a message has at most 256 bytes. The eight
ports are Linux's I2C buses 32 to 39, the DDC proxy of the SDVO output is bus 40 and the LVDS panel's DDC
(HW-TNC-002) bus 41. The driver of the I2C controller in the EG20T companion chip (`i2c_eg20t`) takes bus
0 or fails, and this driver loads before it, from the initramfs; so it leaves the low numbers free. On
the other GPUs its buses take the first free numbers. The SDVO
output (HW-TNC-009) takes the receiver's address from the VBT's entry for this port. Without one it
takes `0x70`, or `0x72` when the VBT gives `0x70` to the other port. When no receiver answers there, the
driver logs that the output did not start.

<a id="hw-tnc-009"></a>**HW-TNC-009, the SDVO output.** Pipe B feeds the SDVO port. Its PLL, port word
and link control exist on PCI device 3 alone, its plane and palette on device 2 alone, and its timings
and pipe word on both. Its vblank arrives on device 2's interrupt as the pipe event, bit 4, as on Oak
Trail ([HW-GMA600-013](../re/register.md#hw-gma600-013)); bit 5 never rises. The driver creates the
output when device 3 and its GMBUS are there, `0x7000` reads `0x50` or `0x60` and a receiver answers,
waits for the PLL's lock, sets up the link's analog part if the firmware has not (HW-TNC-014) and drives
the port with the stall bit. Before it loads pipe B's palette it sets bit 6 of `DSPCHICKENBIT`
(`0x70400`): without it a write to that palette can hang. The PLL keeps running when the output goes
off. Measured on one board (receiver `04:ae`, 25 to 165 MHz): 1024x768 and 1920x1080 at 60 Hz and
1280x1024 at 75 Hz, 32 bit, shown, and 36 changes between them without an error. The driver takes a
clock that the PLL reaches within 0.46%; the largest difference measured is 0.44%, at 1280x1024.

<a id="hw-tnc-010"></a>**HW-TNC-010, the end of a GMBUS transfer.** On `4108` the driver sends each
message as a wait cycle (a one-byte offset and the read after it as one index cycle), then the STOP as
a cycle of its own. It waits up to 10 ms for an idle bus before it lets the pins go or clears a NAK.
After a timeout it ends the transfer and resets the controller.

<a id="hw-tnc-011"></a>**HW-TNC-011, the video decoder.** `4108`'s MSVDX sits at Oak Trail's offset,
`0x90000`, and is the same core as on Poulsbo and Oak Trail: `CORE_ID` `0x0303807f`, `CORE_REV`
`0x00010009`. It has no power island and answers as the firmware leaves it. The driver turns its
automatic clock gating off (`0x2064`, bits 0 to 8 and 16, which read 0 before) ahead of the first
register access, keeps the unit's own clocks on after the firmware's boot and reads the interrupt
status after each kick, as on Oak Trail. It loads the same firmware and offers the strides 512, 1024,
2048 and 4096, not Oak Trail's 1280. Measured on one board: test clips of H.264, MPEG-2, MPEG-4 and
VC-1 give case by case the results of the other two chips, and H.264 at 1920x1080 decodes at 64 to 81
frames per second when nothing is shown. Shown by the overlay (HW-TNC-016), a 1920x1080 clip plays at 30
frames per second. Drawn by the 3D engine instead, a window of that size takes about 38 ms, too long for
that rate.

<a id="hw-tnc-012"></a>**HW-TNC-012, the pixel counter of pipe B.** On `4108` the count in pipe B's
`FRAMEPIXEL` runs at 200 MHz, not at the mode's dot clock, in units of the pipe's `HTOTAL`. It is through
the frame early (after 5.4 ms of 16.7 at 1024x768), stops at the hsync start of the line before the
vblank, and goes on when the vblank starts. The driver's vblank count
([HW-DISP-004](../re/register.md#hw-disp-004)) therefore advances there only past that pixel, not at the
start of the line: otherwise a flip stored during the wait gets its event a frame late. The base latches no
earlier than the counter goes on: of some 2,570 flips aimed at that moment, 256 were stored in the last 20
microseconds before it, and no recorded picture shows a replaced buffer after its event. A time stamp
that is read outside the interrupt can still be wrong, by calculation by up to about 11 ms at 1024x768,
since the position does not run with the time. Measured on one board at 1024x768; the wait was read once at 1920x1080.

<a id="hw-tnc-013"></a>**HW-TNC-013, a display that comes or goes.** The driver uses no hotplug
interrupt of the SDVO port. From the load on it asks the receiver every 10 seconds whether it senses a
display, on `4108` alone: four short transfers, together about 3.1 ms. A page flip that comes meanwhile
can wait for them, and longer when a display appears and its EDID is read; the longest question measured
took 26 ms. While a display stays, its EDID is not read again. A display that is sensed but gives no
EDID counts as connected, with the kernel's modes up to 1024x768. It keeps them until a program asks for
the outputs, even if its EDID would answer later; so does a monitor changed for another within those 10
seconds. Measured on one board, with a capture device whose EDID the driver could not read then
(HW-TNC-015): its cable pulled and put back, and its power switched off and on, were each noticed with
no program asking, and the console's picture came back.

<a id="hw-tnc-014"></a>**HW-TNC-014, the SDVO link's analog part.** `0x7000` on device 3 reads `0x50`
when it is set up. One board's firmware left it unset (`0x60`) in the starts with nothing connected to
the HDMI port and in both starts with a connected capture device switched off, and set it up in the
starts with that device on. From `0x60` the driver sets it up in the first mode set after the PLL's
lock, with pipe B and the port off: stall count, two rounds of strobe training, termination, and
`0x7000` back to `0x50`. A link that does not take it refuses the mode (`EIO`), and the next mode set
tries again only if the register reads `0x60` once more. With `0x50`, or with any other value, the
driver writes none of these registers. It ends in the words that the firmware leaves: `0x700c`
`0x8b4ff`, `0x7010` `0x02000200`, `0x7014` `0x4000`, `0x6102c` `0xf` and `0x61170` `0x20022160`.
Measured on that board: started with nothing connected, it showed the console once the cable was put in,
without a restart, and again after the cable was pulled and put back.

<a id="hw-tnc-015"></a>**HW-TNC-015, what the SDVO receiver needs.** The receiver takes a command's
argument only at the STOP after it. The driver therefore sends each argument as a transfer of its own
and then the opcode with the status read, all on one hold of the bus, which lasts until the answer
is read; with everything in one transfer the receiver answered "success" and ignored the argument. Firmware that finds no display leaves the
receiver asleep: it reports the power state `0x88`, and `0x11` when it is awake (the display's half,
then the encoder's). Asleep it answers commands but takes no signal from the link. Each mode set asks
for the state and, if it is not `0x11`, switches the display's half on (`0x7d`), then the encoder's
(`0x2c`), and waits 20 ms. The driver never resets the receiver: after a reset, tried while arguments
still went out in one transfer, it was unusable until the machine restarted. Measured on one board
(receiver `04:ae`): put to sleep, it was awake after the next mode set, and 1920x1080 was shown.

<a id="hw-tnc-016"></a>**HW-TNC-016, the overlay.** The overlay takes Poulsbo's register image (line
buffers, scales, phases and filter tables) with these differences:

- Each picture's address is split at a page: the page goes to the words from `0x70`, the bytes from there
  to `OBUF_*`, which holds the whole address on the other chips.
- `SWIDTHSW` holds twice the number of 64-byte units a line touches; the other chips take one less.
- Without a colour key the key's mask word is 0.
- With two line buffers it gets vertical filter tables too, of two taps.
- The register page lies at a 64 KiB-aligned GTT offset, as on Oak Trail.

The colour words have the same defaults as on Poulsbo: brightness -19, contrast `0x4b`, saturation
`0x91`. The converter does not stretch luma from 16..235 to 0..255: in captures with five settings of
these words a grey came out as contrast / `0x40` times the stored luma plus brightness. The defaults do
the stretch, by calculation 16 to 0 and 234 to 255; luma outside that range is cut.

It shows the YUV formats only. The display FIFO keeps the words of HW-TNC-007. No power cycle can reset the
engine, so one that stops taking loads stays as it is, and is refused, until the machine restarts.

Over a primary picture in XRGB1555 the engine stops: the overlay's picture loads, but no later load does.
Why is not known. The primary plane therefore does not offer that format on `4108`. Over RGB565 and
XRGB8888 the overlay goes on and off, and over C8 too.

Measured on one board on pipe B at 1920x1080 with NV12, in captures of the HDMI output: 1:1, enlarged
and reduced pictures have the right place, size and colours, 50 times off and on again included. 75 %
colour bars lie within 6 steps of 255 of the same bars on the primary plane in BT.601 and within 2 in
BT.709, in the capture's values; the white bar is 2 steps brighter. With EMGD's Poulsbo values,
brightness -5 and contrast `0x43`, the white bar was 10 steps darker and other bars were up to 12 off. The capture cuts black and the brightest
greys, so the ends of the range are not measured. With a colour key the overlay shows only where an
XRGB8888 primary has the key. A 1920x1080 clip in BT.601 played at 30 frames per second for 30 seconds
without a picture left out, a missed load or a FIFO underrun. Beside a 3D program, which kept 48 of its
50 frames per second, it left out no picture either. Through Xv, a 480p clip enlarged to 1908x1080 played
without a picture left out, too. The key over C8 and RGB565 is
measured too ([keying](display.md#overlay-colour-and-keying)). Not tried: pipe A.

Not yet known: whether a driver-owned GTT root sticks and how a panel takes the LVDS words. A panel
without EDID, VBT or GCT mode needs an EDID file named on the kernel command line, and the LPC bridge's
GPIO base set ([panel description](../internals/kernel/display.md#panel-description-and-mode)).

## Limits

A shared core identification does not transfer Dell display, power or
workload results to the Q550/C. Use the named board conditions for timing
and admission.

## How we know this

[Engine identity](../re/register.md#hw-boot-001--engine-identity),
[clock and ACPI observations](../re/register.md#clocks-acpi-and-firmware-integrity),
[Q550/C platform claims](../re/register.md#gma-600-reference-fujitsu-q550c) and
[Tunnel Creek claims](../re/register.md#tunnel-creek-gma-600-80864108).
