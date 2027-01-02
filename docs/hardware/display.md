# Display hardware

A display pipe supplies timing; its planes fetch images for that timing.
This chapter explains the Poulsbo and Oak Trail panel, scanout, overlay
and external-output contracts; where Tunnel Creek differs is under
[Tunnel Creek](platforms.md#tunnel-creek), Cedar Trail's display under
[Cedarview](../internals/kernel/display.md#cedarview).
[Kernel display](../internals/kernel/display.md) owns the driver's commits, modeset admission and
buffer custody.

<a id="panel-descriptions"></a>

<a id="exact-option-roms"></a>

## Panel timing

The raw VBT, the VBT after POST and the cached connector EDID each describe
a possible panel configuration. Use the selected KMS mode for scanout.

The selected Dell firmware's raw panel descriptor gives 68,900 kHz
and 1440×823 totals (58.1376 Hz). An alternate timing template gives
70,100 kHz and 1419×823 totals (60.0255 Hz). Both have 1280×800 active pixels.
Those rates are calculated from descriptions. The pipe counter supplies
the live measurement.

Stock gma500 lights the Q550/C panel at 1280×800, 32 bpp and
5120 bytes per row. In that stock Q550/C read, gma500 maps the GCT
uncached at `0x7f579000`, conflicting with the firmware's write-back ACPI
NVS mapping.

The panel has no DDC adapter in this configuration, so the VBT supplies the mode.

The stock Oak Trail LVDS PLL profile selects a clock from 100, 166
or 200 MHz. At 200 MHz the dot clock is `core * m / (14 * p1)`, with
`m` from 10 to 17 and `p1` from 2 to 8.

The Q550/C panel descriptor's
68.94 MHz at 1408×816 totals gives 60.00 Hz. Actual dividers `m=14`
and `p1=3` give 66.67 MHz and 58.02 Hz. GLX MSC periods of
17,218–17,232 µs agree with the approximately 17,234 µs calculated
period. Firmware left `DPLL_A=0x98040000` in the same divisor profile.
The independent core clock and FPA0 value have not been measured.

## Pipes and planes

The Dell LVDS panel uses pipe B. Reading frame-counter or plane registers
for the disabled pipe A can hang the machine. The driver's status, capture and
witness paths therefore read only `PIPECONF` on a disabled pipe. gma500's own
code reads more: turning every pipe off at load reads its plane control and PLL
registers, and so does Oak Trail's
[disable of a stopped pipe](../internals/kernel/display.md#disabling-the-crtc-under-a-typed-front);
Oak Trail's mode set reads the plane control and surface registers before the
pipe is on, and turning a pipe on reads its PLL register first.
Other registers there remain unqualified.

Pipe B vblank interrupts use the gma500 handler, independent of SGX jobs.
The kernel timestamps IRQ delivery. Individual intervals include IRQ jitter.

Cursor position is sign-magnitude. The 64×64 ARGB cursor and gamma palette
use their display-plane interfaces.

The driver takes a framebuffer of at most 4096 pixels a side, on every
chip ([HW-DISP-007](../re/register.md#hw-disp-007)). A mode is bounded by its pipe and output instead.

On Poulsbo, clearing bit 31 of `DSPxCNTR` and writing the plane base
again arms plane disable at the next vblank. Setting the bit and rewriting
the base arms enable. Disable planes before pipes.

Oak Trail arms a plane change through `DSPxSURF`. Q550/C DPMS-on evidence covers starting
the pipe first, then enabling the plane while it runs. The standalone
Oak Trail disable sequence has not been isolated in that observation.

## Scanout mapping and retirement

The Dell 1280×800 SCANOUT BO uses 4,096,000 write-combined bytes at
5120 bytes per row and occupies 1000 display GTT pages. Each image PTE
carries its page address OR 9. The [typed SCANOUT allocator](../internals/kernel/display.md)
aligns the aperture offset to 256 KiB. `DSPBASE` names that aperture offset
on Poulsbo. See [display versus SGX translation](memory.md#translation-systems)
for the independent GPU mapping.

On the Dell's 1280×800 mode with 1419×823 totals, the line time is
about 20.29 µs. The observed `PIPEBFRAMEPIXEL` wrapped at active line zero.
Its scanline register has a separate offset. DRM vblank accounting adjusts for the active-start
counter boundary.

In the Dell trace, `DSPBASE` latched at vblank.
A write just before the boundary selected the next frame and a later
write selected the frame after it. The flip event follows the store and its applicable vblank.

Visual and buffer-reuse checks cover the selected Dell Flip/IdleNotify
path.

## Oak Trail plane addressing

Oak Trail uses `DSPxSURF` for the plane's image GTT offset
(`0x7019c` on A and `0x7119c` on B) and `DSPxLINOFF` for the linear
byte offset of the first scanned pixel within that image, which carries a pan, a
framebuffer's plane offset or the rotated start below.

Poulsbo uses `DSPxBASE` at the
corresponding `0x70184` plane-A address, the scanout address with that offset included.
Oak Trail sizes its plane through PIPESRC. When the driver takes over the plane from the
inherited console it requires a zero linear offset and the matching SURF register. The measured
rotation and HDMI cases are narrower than a general latch proof.

On the Q550/C, plane A rotates by 180 degrees with `DSPCNTR` bit 15 set,
`DSPLINOFF = (height - 1) * stride + (width - 1) * 4` and `DSPSURF`
at the image. For four-byte pixels that offset points to the last
visible pixel, `0x003e7ffc` at 1280×800 with 5120 bytes per row.

The registers read back as
written. The observed panel
stayed clean for 20 s and across 448 surface-only flips. Clearing the bit
and the offset restored the original orientation.

## Overlay latching

One overlay engine per device can choose either pipe. OCONFIG bit 18
selects pipe B. Writing `OVADD` (`0x30000`) with the address OR 1 loads
a 0x700-byte register image at the selected vblank. `DOVSTA` (`0x30008`)
bit 31 acknowledges the load.

- **Poulsbo:** consumes a physical address below 4 GiB for the uncacheable image page.
- **Oak Trail and Tunnel Creek:** consume a 64-KiB-aligned display GTT offset.

Pixel addresses are display GTT offsets on all of them.
Gamma registers OGAMC5 through OGAMC0 at `0x30010`–`0x30024`
sit outside the loaded image.

## Overlay image

The [encoder layout](../../kernel/display/poulsback_overlay_regs.h) defines
the image independently of any vendor host structure. Tunnel Creek takes Poulsbo's image with
[differences of its own](platforms.md#hw-tnc-016).

| Image fields | Byte offsets and units |
| --- | --- |
| Plane addresses, stride, phases | Addresses `0x00`–`0x14`, stride `0x18`, phases `0x1c`–`0x28` |
| Destination, source, fetch count | Destination `0x2c`–`0x30`, source and fetch `0x34`–`0x3c` |
| Scale, colour, key and control | Scales at `0x40`, `0x44` and `0xa4`. Colour at `0x48`/`0x4c`, keys at `0x50`–`0x60`, OCONFIG at `0x64` and OCMD at `0x68`. |
| Coefficient tables | Luma vertical `0x200` (17×3), luma horizontal `0x300` (17×5), chroma `0x500`/`0x600` (17×3). Each tap has sign, two exponent bits and a 12-bit mantissa field. |

OCMD selects NV12 with `0x2c00`, packed 4:2:2 with `0x2000`
(UYVY also sets `0x8000`), and I420 with `0x3000`. Its bit 0 enables
fetch and bit 2 selects buffer 1.

A line's fetch count uses twice the
number of touched 64-byte units less one in its four-byte field units.
Poulsbo uses three line buffers for source heights through 1080 lines
and widths through 1024 planar YUV, 1280 packed YUV or 640 RGB pixels.
Other admitted Poulsbo images use two. Oak Trail uses two.

Scaling uses 4.12 fixed-point steps per axis.

- **Poulsbo:** the luma step is `(src << 12) / dst`.
- **Oak Trail:** uses `1 << 12` on both axes when
  both dimensions are unchanged. When either dimension changes, it
  computes `((src - 1) << 12) / dst` on each axis.

The chroma step is the
initial luma step shifted right for that axis's subsampling. On Oak
Trail the encoder shifts that chroma step back left to set the final
luma step, dropping the low bit where chroma is subsampled.

The [admission code](../../kernel/display/poulsback_overlay_regs.c) bounds
source dimensions from 4×4 pixels to 1920×1088 for YUV or 960×1080
for RGB. Pitch must be a nonzero multiple of 64 bytes through 8192.

The check also requires even source X and even source Y for 4:2:0,
and even destination origin and extent, with at least 2×2 pixels inside
the mode. Per-axis
downscale is less than 4.0 and the dot clock below 340 MHz.
Format-specific layout and restrictions remain part of admission.

## Overlay colour and keying

With the key compare off (mask bit 31 clear), the overlay is behind the primary plane. Mask
`0x80ffffff` enables the key and ignores every bit, exposing the overlay across the window. Mask
`0x80000000` compares the primary pixel with the 24-bit key value. Loading an image with OCMD bit
0 clear does not fetch pixels.

A shorter primary pixel is compared after it is widened to 24 bits. Measured on Tunnel Creek with
mask `0x80000000`, one pixel value for each format:

| Primary | Pixel | Matches | Does not match |
| --- | --- | --- | --- |
| RGB565 | `0xf81f` | `0xff00ff` | `0xf800f8`, `0x00f81f` |
| C8, grey palette | index `0x5a` | `0x5a5a5a` | `0x00005a`, `0x00005b` |

So a full 5-bit field compares as a full byte. How other values fill the low bits is not measured;
the driver leaves these bits out of the compare. The grey palette does not tell the index from the
palette's colour. Poulsbo, Oak Trail and XRGB1555 are not measured.

YCbCr conversion defaults to BT.601 limited range. OCONFIG bit 5
selects the BT.709 matrix in the compared source profiles. LOOX VGA and
Q550/C HDMI captures at 1280×720 with BT.709 75% bars agree with the
direction of that change: red rose by 20–21 codes, magenta by 17–19,
blue B by 13–14, and cyan/yellow G fell by 16–21. Grey and black
were unchanged. Range stays limited.

The colour controls and the selected defaults, with hue zero:

| Register | Fields | Poulsbo default | Tunnel Creek default | Oak Trail default |
| --- | --- | --- | --- | --- |
| OCLRC0 | Signed brightness 7:0; contrast 26:18 (unity `0x40`, max `0x1ff`) | `0x012c00ed` | `0x012c00ed` | `0x01000000` |
| OCLRC1 | Saturation 9:0 (unity `0x80`, max `0x3ff`) | `0x91` | `0x91` | `0x80` |

The Poulsbo and Tunnel Creek defaults stretch luma from 16..235 to 0..255, which the converter does
not do. [HW-TNC-016](platforms.md#hw-tnc-016) has the captures of Tunnel Creek. On Poulsbo it was
judged by eye on an O2 Joggler's panel, with five greys on the overlay beside the same greys on the
primary plane, and the panel's gamma correction in the overlay's gamma too. With EMGD's Poulsbo
values (brightness -5, contrast `0x43`; by the same sum 16 to 12 and 235 to 241) the overlay's dark
end was lighter than the primary's. With these defaults the dark greys matched and the two brightest
were slightly bluer, perhaps lighter, on the overlay.

For XRGB8888, on Poulsbo and Oak Trail, the [project
encoder](../../kernel/display/poulsback_overlay_regs.c) uses OCMD format `0x400`, bypasses colour
conversion and uses neutral colour controls. It uses equal luma and chroma sizes and a four-byte
fetch count per pixel.

XRGB8888 showed the expected colours on Poulsbo VGA.

On the Q550/C panel the same words (Oak Trail's output bits added, two line buffers) showed the
expected bars at 960x540 and 640x360, upscaled to 1280x800, under the panel's FIFO profile ([Oak
Trail display FIFO](#oak-trail-display-fifo)). Under stock gma500's single-pipe split the same RGB
images showed dense rows of missing segments, as NV12 there showed green rows.

With the Q550/C panel alone, a 640x360 image at 1:1 and a 960x1080 image downscaled to 640x400
showed clean bars too.

On the Q550/C's HDMI pipe B at 1280x720, under the two-pipe FIFO set, XRGB8888 upscales of a whole
and of a cropped source were captured clean (OCONFIG `0x08040018`, bit 18 selecting pipe B).

In that two-pipe state the panel's pipe A latched its FIFO underrun status (PIPESTAT bit 31) after
every overlay show, NV12 included, while pipe B latched none; the driver refuses XRGB8888 on pipe A
there.

Oak Trail keeps the 960-pixel RGB cap: XRGB8888 sources 1280, 1600 and 1920 wide loaded and latched
cleanly on the panel but showed only the start of each line, its last fetched pixel repeated to the
right edge. The shown widths fit the SWIDTHSW luma word taken modulo `0x200`, which is consistent
with a line fetch of at most 4096 bytes.

## Q550/C backlight

The [Q550/C](../devices/tablets/fujitsu-stylistic-q550.md#display) panel dims through the firmware,
not through the GMA PWM. The LCD's `_BCM` takes one of 12 levels from `_BCL` and passes it to the
embedded controller; `_BQC` reads it back.

Stepping all 12 levels down and up again dimmed the panel in visible steps; the lowest is dim but
readable. Throughout, `BLC_PWM_CTL` kept the value the stock Oak Trail init writes (`0x5f5e5f5e`,
100%), and stepping the PWM alone does not dim the panel.

ACPI declares these methods, but its selected output enumeration omits the
internal LCD, so ACPI video registers no backlight for it, and the Fujitsu
laptop driver does not bind (its device reports itself absent). The driver registers
`poulsback-acpi` over the methods itself ([Backlight](../internals/kernel/display.md#backlight)).

## Oak Trail HDMI discovery

[Q550/C](../devices/tablets/fujitsu-stylistic-q550.md#display) HDMI uses PCI function `01:01.0`
(`8086:080d`) with a 64-KiB BAR0. The firmware-provided IRQ reads 255 before enable. With
the function enabled on this board, pin A routes to IRQ 16, shared
with SD and EHCI. A latched interrupt must be acknowledged. An
unacknowledged HPD event reached about 55,000 IRQs/s before the
kernel disabled the line. Enabling DDC interrupts also left pending
events.

The driver polls for the DDC status. Its interrupt handler takes the
hotplug interrupt, and saves and masks each I²C bit that has latched; the
transfer's other bits stay enabled. The handler stays off the unit during a reset: a machine stop
during reset coincided with such an access. This observation does not identify the
sole cause.

Stock gma500's fixed I²C adapter number 3 conflicts with its own VGA
GMBUS adapter, and its connector stayed disconnected.
Poulsback uses a dynamically numbered DDC adapter.

A write to `HI2CHCR` initiates a complete E-DDC read. Each drain reads up to 64 bytes from the FIFO,
and writing bit 1 to the control advances it.

| Register | Offset | Bits |
| --- | --- | --- |
| `HI2CHCR` | `0x1240` | Byte count 31:20 (up to 4095); segment for slave `0x30` 19:12; offset for slave `0x50` 11:4; mode 3 at 3:2; start 0 |
| FIFO | `0x1200`–`0x123c` | |
| `HISR` | `0x100c` | ERROR 4, FULL 3, DONE 2, HPD event 0; write one to clear |
| `HICR` | `0x1004` | Enables, as `HISR`: ERROR 4, FULL 3, DONE 2, HPD 0 |
| `HSR` | `0x1008` | Hotplug level 0 |
| `ICRL` | `0x1104` | 3:2 read zero when idle |
| `ICRH` | `0x1100` | Runs at `0x0760`; 14 resets it |

The DDC pins need alternate function 2 in bits 11:8 of `0xff12c044`, outside the PCI resources.

The tested capture sink's 256-byte EDID had one extension and valid
checksums. One test without a powered or visible sink returned an
error within 0.2 ms. The driver handles poll timeout separately.

The [DDC implementation](../../kernel/display/poulsback_hdmi_ddc.h)
defines the checked message and register fields.

## Oak Trail HDMI scanout

Pipe B, its plane, its HDMI transcoder and the HDMI PLL are in the
GPU's BAR0. The HDMI function (`8086:080d`) holds the unit's control
(`HCR`, `0x1000`), hotplug, DDC, `HDMI_VIDEO` and packet slots in its own
BAR0 and reaches the audio registers through its I/O BAR1.

The transcoder takes the mode timings
at GPU `0x3100`–`0x311c`. GPU `HTOTAL_B` uses
`(htotal - 1) * 200000 / clock_kHz` in the high 13-bit field for the 200 MHz
display clock. The low field retains active width minus one. The high field
limits admission to a line rate of roughly 24.4 kHz or more. Display and sink
qualification still apply.

The PLL at GPU `0x6000`–`0x6014` uses a 25 MHz reference,
`VCO = 25 MHz * nf / nr` between 320 and 1650 MHz, and
`TMDS = VCO / np`, ten times the pixel clock. The 27, 74.25 and
148.5 MHz pixel clocks use `np=6,2,1` respectively, `nr=5` and
`nf=324,297,297`. The driver resets the HDMI unit via the SCU
before starting the PLL.

On the HDMI function, `HDMI_VIDEO` (`0x3000`) includes enable
`0x80`, positive syncs `0x10` and `0x08`, and HDMI selection at
bit 0. AVI and SPD use slots 0 and 1 at `0x4100 + 0x20 * slot`
with controls at `0x4180 + 4 * slot`.
[Mode implementation](../../kernel/display/poulsback_hdmi_mode.h)

Q550/C evidence covers a 1280×720 at 60 Hz HDMI capture with
both pipes on, the coupled FIFO values, and image return after
DPMS off/on. The [device page](../devices/tablets/fujitsu-stylistic-q550.md#display)
lists the other modes seen. Pipe A's FIFO underrun latched when B started and
stayed clear afterward over a held image.

Pipe B vblank reaches
display IIR pipe-event bit 4; bit 5 did not rise for it on the Q550/C, even with
`PIPEBSTAT` latched ([HW-GMA600-013](../re/register.md#hw-gma600-013)).
Its frame counter at `0x71040`/`0x71044` can hold the old value
with stopped pixels after pipe enable. One trace saw 253 frozen
then 121 two seconds after output resumed from zero.

A read of the HDMI function's registers while the unit was in reset
([HW-GMA600-012](../re/register.md#hw-gma600-012)) and a write to `HDMI_VIDEO` with
the HDMI PLL down ([HW-GMA600-013](../re/register.md#hw-gma600-013)) each coincided
with a machine stop. The driver does not touch the unit during a reset, and
writes the audio, InfoFrame and `HDMI_VIDEO` registers only while the PLL runs.
The interrupt and DDC registers (`HICR`, `HISR`, `ICRH`, `HI2CHCR`) do not need the
PLL: hotplug and EDID reads use them with it down, and no stop was seen there.

## Oak Trail HDMI audio

The `8086:080a` HDA controller at `0b:15.0` sends audio through
codec `0x80862881`, pin 3. The HDMI function presents the sink ELD
to the codec and sends audio packets. It accesses audio registers
`0x62000`–`0x62128` through I/O BAR1 by writing register plus
`0x1f0000` at `+0x10` and accessing the value at `+0x14`.

`AUD_CONFIG` (`0x62000`) enables bit 2 and puts the pixel-clock code in
19:16. Codes 0–9 correspond to 25.175, 25.2, 27, 27.027, 54, 54.054,
74.176, 74.25, 148.352 and 148.5 MHz. The fallback code is 25.2 MHz.
The [audio implementation](../../kernel/display/poulsback_hdmi.c)
owns the mode writes and ELD publication.

`AUD_CNTL_ST` (`0x620b4`) uses bits 8:5 as the ELD index and 13:9 for buffer size in DWORDs. ELD
words write at `0x6210c`.

The driver caps ELD at 48 bytes and drops trailing audio descriptors to fit. It enables packet
transfer with HCR bit 6 before raising CP_READY and ELD_VALID, bits 15 and 14. The reversed order
left no sink or ELD at the codec in the observed case.

The Q550/C reports a 16-DWORD ELD buffer. At 1280×720 at 60 Hz,
HCR read `0x427` before the audio packets were turned on (bit 6, which makes it `0x467`).
`AUD_CNTL_ST` read `0x2023e180` with audio and `0x0000e180` without it.
A 1 kHz tone reached both channels on the
HDMI capture sink and an external display at 1080p60.

With audio on, the driver also sets HCR bits 10:8 by mode. The observation above covers `0x400`, for
1280×720 at 60 Hz alone, and every mode outside this table gets that value too. The table's values
are inferred: nothing recorded here shows that a mode needs its value, and the tone at 1080p60 does
not show that another one would fail.

| HCR bits 10:8 | Progressive modes |
| --- | --- |
| `0x000` | 640×480, 720×400, 720×480, 720×576 |
| `0x100` | 800×600 |
| `0x200` | 1440×480 at 60 Hz, 1920×1080 at 30 and 60 Hz |
| `0x300` | 1024×768 |
| `0x600` | 1280×720 at 50 Hz, 1280×960, 1360×768, 1440×900 and 1680×1050 at 60 Hz, 1920×1080 at 24 and 25 Hz |

Replug with
the PLL running restored sound after re-enable. After DPMS cycled
the PLL, sound returned only once AVI and SPD were written again,
even though the AVI control had still read enabled.

## Poulsbo display FIFO

`DSPARB` (`0x70030`) splits the display FIFO: bits 6:0 start plane B, bits 13:7 start plane C, the
overlay's share. gma500's `0x3f3e` leaves plane A 62 cachelines, plane B 64 and the overlay one or
two.

EMGD's pipe mode set writes `0x1d9c` (A 28, B 31, overlay about 68) and sets `G_DEBUG` (`0x20fc`)
bit 11, which lowers SGX's memory priority against the display's fetches. `FW_BLC1`–`3` and
`FW_BLC_SELF` already hold EMGD's values as the firmware leaves them on the tested machines.

With gma500's split, a scaled overlay with the primary plane off underran on the [VAIO
P](../devices/umpc/sony-vaio-p-gen-2.md#display) under memory load (two CPU memory writers, or
OpenArena): `PIPEBSTAT` bit 31 set, then `DOVSTA` never acknowledged another load. Poulsbo reports
the underrun there only: `DOVSTA` bit 17 stayed clear in every case. With the primary plane on, the
same load left it clean.

The driver writes EMGD's split and priority on Poulsbo, and sets the priority again on resume, which
does not save `G_DEBUG` ([HW-OVL-007](../re/register.md#display-overlay)). With them the same loads
ran clean, and the panel's primary plane at 1600×768 (31 cachelines) showed no underrun under memory
load.

Pipe A's plane (SDVO, the LOOX's VGA) has 28 cachelines; VGA has not been run under this split,
which is EMGD's for every mode.

EMGD leaves bit 11 set; the driver clears the bit at unload when it found it clear and set it, so a
module loaded later in the same boot starts from the firmware's priority.

The split and the priority are not a decode priority; see [shared memory
bus](memory-bus.md#arbitration-above-the-controller).

Their cost, from one run with and one without them on each of two Poulsbo machines: sway's
composite time per frame was 2 to 3 % longer, and gears, cube and Quake ran 1 to 5 % slower.

## Oak Trail display FIFO

| Register | Panel alone | With pipe B running |
| --- | --- | --- |
| DSPARB | `0x3fff` | `0x3fbf` |
| DSPFW1 | `0x3f88080a` | `0x3f880a0a` |
| DSPFW2 | `0x0b060808` | the same |
| DSPFW3 | 0 | the same |
| DSPFW4 | `0x08030404` | the same |
| DSPFW5 | `0x04040404` | the same |
| DSPFW6 | `0x78` | the same |

Each DPMS writes all seven words in both cases (DSPFW3 0 and DSPFW6 `0x78` too, as
the vendor two-pipe set writes them), so the two-pipe words do not depend on a
single-pipe DPMS having run first.

Each Oak Trail DPMS also sets bits `0xc040` of `DSPCHICKENBIT` after these words, keeping the
others.

The matched Oak Trail sources and the project's [display setup](../../kernel/gma500/oaktrail_crtc.c)
carry those panel and dual-pipe cases.

Using stock gma500's single-pipe split on the Q550/C, NV12 overlay
downscale to 1280×800 showed periodic green rows with zero chroma.
The 1:1 case and the same downscale with B running were clean.
The selected static visual comparison saw no PIPEASTAT underrun and
DOVSTA read zero.

The project profile gave clean 1:1 and scaled images
for the checked axes and grid with colour bars, judged by eye on the panel.

## Oak Trail overlay recovery

Following HDMI overlay playback and an X exit or VT switch, the
Q550/C overlay could stop accepting a new buffer or keep DOVSTA's
loaded-buffer selection at 0 for buffer-1 loads. A reload did not
always clear it.

When all pipes are off, cycling the display island and then restoring display state cleared the
fault in the measured configuration ([HW-GMA600-016](../re/register.md#hw-gma600-016)). The cycle
sets PM_SSC bits 3:2, verifies PM_SSS off, and clears those bits to re-enable. The table enable,
graphics control and display registers must then be written again.

In one recovery OVADD read zero afterward, and the following keyed overlay loads on panel and HDMI
succeeded.

The driver decides by a check, not by the machine: it cycles the island on
every Oak Trail board whose island ports passed
[the check at load](platforms.md#oak-trail-power-and-resume). The fault and
its recovery were observed on the Q550/C only.
[The driver's cycle](../internals/kernel/overlay.md#oak-trail-island-power-cycle)

## Display control and observation

A stored setting, a submitted request and a physical rotation, mode or power
transition each need their own witness. The selected Windows EMGD 3398 control
path reaches a software power interface (B). The record leaves the device
transition unresolved. Identify the affected output and match its owner, event
and observed image or power state.

GTT write readback proves the posted store.
The replaced framebuffer's last display fetch needs a separate observation.
[Scanout custody](../internals/kernel/display.md#static-source-and-cache-custody)

## Clocks and power

See the [platform clock and ACPI observations](platforms.md#poulsbo-timing)
for the two Dell clock decoders and the distinction between a raw
selector and a measured frequency. The [power-data scope](platforms.md#firmware-and-power-observations)
describes how to interpret AC, battery and thermal readings.

## Limits

Timing, power, admission and image evidence apply to the tested output
and board. Ordinary flips, plane disable and overlay handoff require
their own last-use witnesses. The HDMI experiments do not qualify a
general hotplug, IRQ or pixel-clock sequence on other Oak Trail boards.

## How we know this

[Panel data](../re/register.md#vbios-and-panel-data),
[scanout](../re/register.md#display-pipes-and-scanout),
[overlay](../re/register.md#display-overlay) and
[Q550/C output claims](../re/register.md#gma-600-reference-fujitsu-q550c).
