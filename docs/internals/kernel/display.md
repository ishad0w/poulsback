# Kernel display

This page describes the kernel module's display side: the KMS pipes, planes and connectors it
inherits from gma500, and the typed path it adds so that Poulsback buffer objects can be shown.
It sits between display clients (fbdev's console, X with its DDX, Wayland
compositors) and the display registers. The overlay plane has its own page,
[overlay](overlay.md).

Terms used throughout:

- **Pipe**: one display controller with its timing; KMS calls it a
  [CRTC](../../reference/glossary.md#other-terms). The panel on the
  [Dell Inspiron 1210](../../devices/netbooks/dell-inspiron-1210.md#display) uses pipe B; on Oak Trail
  ([Q550](../../devices/tablets/fujitsu-stylistic-q550.md#display)) the panel uses pipe A.
- **Legacy framebuffer**: a framebuffer of gma500's own GEM object, such as fbdev's
  **console** framebuffer or a dumb buffer.
- **Typed framebuffer**: a framebuffer of a Poulsback `SCANOUT` buffer object
  ([foundation](#typed-display-lifetime-foundation)).
- **Owner**: the per-pipe object that shows typed framebuffers
  ([custody](#static-source-and-cache-custody)); see also
  [owner](../../reference/glossary.md#owner).
- **Store**: the register writes that switch the plane to a new image.
- **Stop witness**: the check at a pipe's stop that it has stopped (its `PIPECONF` read; on
  Poulsbo also gma500's own waits plus one frame), so its replaced images can
  [retire](../../reference/glossary.md#retirement) ([retirement](#retirement)).
- **Held**: kept in [HOLD](../../reference/glossary.md#hold) because the hardware state is
  unknown.

## Typed scanout in the inherited mode

The typed path shows buffers in the mode the pipe already runs, or in one a
[typed mode set](#typed-mode-sets) gives it. This section gives the geometry a typed buffer must
have and what `DISPLAY_INFO` reports about it.

- Its visible dimensions are the CRTC mode's.
- Its pitch is that of the legacy framebuffer the pipe's owner found, or the visible row aligned
  to the 2D core's 128 bytes (the DDX front's, Render's and Mesa's linear pitch).
- A switch in the running mode writes `DSPBASE`, and `DSPSTRIDE` and `DSPCNTR`'s format when they
  differ; the size registers keep their values.

`DISPLAY_INFO` reports the eligible current primary framebuffer's actual pitch, including
padding.

- It chooses an enabled CRTC with a single linear, zero-offset XRGB8888 or ARGB8888 primary that
  covers the mode, preferring a typed Poulsback framebuffer, then the first eligible CRTC.
- It reports XRGB8888 in either case; no eligible primary yields zero fields.
- The query does not guarantee that a buffer can flip.

The DDX changes a pipe's mode under a legacy framebuffer (the console's, or its own 32-bit dumb
buffer where the console's is not 32-bit XRGB or too small) after removing its typed framebuffers,
then shows a front of the new size; it can resize its front without a mode set
([DDX](../xorg.md#resizing-the-screen)).

Atomic clients can also use a typed framebuffer in admitted mode sets, subject to the checks below.

## Oak Trail HDMI pipe

On Oak Trail a second pipe drives HDMI. This section covers its mode limits, what happens when
its unit reset fails, its behaviour across sleep and DPMS, audio, and hotplug.

### Output and audio

On Oak Trail pipe B runs the HDMI output beside the panel's pipe A when the HDMI function is
bound (HW-GMA600-013).

- Audio goes to the HD Audio codec's HDMI pin while the output is on and the sink takes it
  (HW-GMA600-014).
- Vblank waits and events on the HDMI pipe arrive on the display IIR's bit 4 (HW-GMA600-013).

### Mode limits

Its vblank timestamps take the scanout position in the pipe's own HTOTAL units, which differ from
the mode's there. That 13-bit HTOTAL in the 200 MHz clock's units rejects modes with a line rate
below about 24.4 kHz (720p at 24, 25 or 30 Hz).

The same checks filter the probed list and, as the encoder's `mode_valid`, a mode a client gives,
which atomic check refuses (`EINVAL`) before any write:

- 25 to 165 MHz;
- progressive, without doubled lines;
- at most 2048 pixels wide and 2048 lines high;
- the PLL;
- that HTOTAL.

### Unit held after a failed reset

If reset was asserted and the release command was not sent or its completion is unconfirmed,
the unit's state is unknown. It is not touched again and keeps the module loaded until reboot,
since a new load could not know its state.

Its pipe stays off:

- That mode set fails, so no DPMS on follows it, and a later DPMS on starts neither the pipe, its
  plane, its vblank nor the output.
- A typed store there finds the pipe off by `PIPECONF` alone, writes nothing and keeps the image
  as under DPMS off. The client's out-fence gets `-ENOLINK` (the new image is the front at the
  next pipe-on); the owner is not held, so its images
  retire and system sleep parks it.
- From then on the connector reads no sink, and a hotplug event tells fbdev and the clients,
  whose next plans leave the pipe off.
- Atomic check refuses (`EIO`) any commit that routes the HDMI connector to an active CRTC while
  the unit is held for the boot. This does not apply during a mode set's reset, which a later
  commit waits out as any other, nor during system sleep.

### System sleep and DPMS off

- System sleep with the HDMI pipe on is refused (Oak Trail saves only pipe A).
- With it off, the function's line and work stop and the unit is not touched until the resume.
  Its INTx is also disabled in its PCI command word, which the PCI core saves and restores ahead of
  the interrupts' return, so a unit the firmware left latched after a power cut (HICR `0x1d`) cannot
  hold the shared line before the resume clears its enables and opens the line again.
- After any resume each pipe's next DPMS on is a full mode set: the sleep lost what the register
  restore does not write (pipe B, the HDMI unit and its PLL).
- When the display opens again after the sleep or its abort, the connector is probed again: a
  plug or unplug while the work was refused is not lost.

The HDMI pipe's DPMS off waits up to 50 ms for the pipe to stop before its PLL goes down, as the
owner's stop witness reads the state bit.

The legacy DPMS off under a typed front stops the HDMI pipe as well, where it keeps a panel's
pipe (below). With the output off the pipe's frame counter would stop while the pipe ran
(HW-GMA600-013), so vblank waits, flips and the overlay's loads would never complete. The vendor
drivers' DPMS off stops the pipe with the output.

### Audio and sink changes

- The audio side sends the codec the ELD of the connector's last probe, from a copy: a commit tail
  cannot take the lock that guards the connector's own.
- A hotplug that finds another sink's ELD restarts audio with it.
- The mode set stores the mode and video words under the audio lock, so the audio side never reads
  a half-written mode.
- A sink that changes between HDMI and DVI on a running output gets its output word and
  InfoFrames (none for DVI) before audio; one that changes while the output is off gets them at
  the next DPMS on.

### Hotplug and the SCU reset

- A hotplug edge inside a mode set's unit reset is not lost: after the reset a hotplug level that
  differs from the connector's last status queues the work.
- The unit's SCU reset writes the SCU's IPC registers itself, without the kernel's SCU IPC driver,
  and polls them with sleeps.
- The hotplug on the display IIR's bit 17 is only acknowledged until the connector exists.

## Cedarview

Cedarview is the display controller of Cedar Trail (GMA 3600/3650). The registers and their order
come from Linux's gma500 (its `cdv_*.c` files). Everything not described here is the shared code of
this page.

[Cedar Trail](../../using/limits.md#cedar-trail) says what works and what was not tested. All of it
ran on pipe B; nothing on pipe A has been tested.

### Outputs and limits

| Pipe | Output | Limits |
| --- | --- | --- |
| A | One of: the VGA DAC, an HDMI port on `SDVOB` or `SDVOC` | 20–355 MHz (DAC), 20–165 MHz (HDMI, and at most 90 % of the display clock); no interlaced or doublescan mode |
| B | The LVDS panel, single channel | The panel's own mode |

- The load reads the display clock's code from `0x20c8` bits 7:4 (`poulsback_overlay_max_clock`; a
  code that is not known counts as the slowest, 160 MHz). From 200 MHz on, HDMI keeps its 165 MHz. At
  160 MHz the limit is 144 MHz: 1920x1080 at 60 Hz is then refused with its usual 148.5 MHz and
  accepted with reduced blanking (138.5 MHz). VGA is not checked against the display clock.
- DisplayPort and eDP have no code path. When the firmware lights only such ports (`DP_PORT_EN` in
  `DP_B` or `DP_C`, and no VGA, HDMI or LVDS port enabled), `cdv_only_dp_lit` fails the load with
  `-ENODEV` before it changes anything, and the firmware's console stays. With VGA, HDMI or LVDS lit
  as well the driver loads, and the DisplayPort monitor or the eDP panel goes dark.
- `SDVOB` and `SDVOC` report a port, not its kind (`SDVO_DETECTED`), and Linux lists such a port as
  HDMI and, when `DP_DETECTED` is set too, as DisplayPort. A DisplayPort socket can therefore be a
  `DVI-D` connector here. It carries the HDMI signal alone, never a DisplayPort one.
- Linux also lets HDMI use pipe B, on pipe A's PLL. No source says when pipe A may then stop that
  PLL, so pipe A alone has it. A monitor on VGA and another on HDMI therefore do not work together;
  either works beside the panel.
- An HDMI monitor gets null packets in the vertical sync, with sound or without, as HDMI needs them;
  a DVI monitor gets none. The EDID of the last detect says which it is. One that names sound but not
  HDMI counts as DVI and gets no sound.
- An HDMI monitor also gets two InfoFrames in every vertical blank: AVI, which names the mode and
  the range of colours that the port sends, and the source's name. The unit that sends them
  (`0x61170`, data at `0x61178`) is there once for both ports; it starts after the port is on and
  stops before the port goes off. A buffer that stays busy for 50 ms is left out, and the picture
  stays; without the AVI one the colours may be wrong, as the monitor then takes a television mode
  for the limited range while the port may send the full one. The unit is also stopped when the
  firmware started it. A monitor that is changed for one of the other kind gets the right signal at
  the next mode set.
- The port sends the full range of colours, 0-255, to a DVI monitor, to an HDMI one whose EDID lets
  the source choose the range, and in every mode whose default is the full range (640x480 and all
  that are no television modes). Another HDMI monitor takes a television mode for the limited range,
  16-235, whatever we say, so it gets that. One function decides it for the port's word (bit 8) and
  the InfoFrame. On `SDVOC` the bit may do nothing.
- The panel uses Poulsbo's LVDS code, with its scaling in the fitter's mode field
  ([panel scaling](#panel-scaling)). Its mode comes from its EDID or the VBT. A panel that neither
  describes keeps the timings that the firmware left on its pipe, at 60 Hz (`cdv_lit_panel_mode`);
  if they make no sense there is no panel. The connector exists when the firmware has the port lit,
  whatever the VBT says, or when the VBT enables LVDS and names a panel or no device at all. The
  load logs which of these it found (`panel: LVDS ...`) and, for a lit panel, the firmware's timings
  and PLL words (`firmware's panel: ...`). Without a VBT the reference clock is taken as 27 MHz;
  those words tell whether it is. For an 18-bit panel the port dithers (`LVDS` bit 25), not the
  fitter.
- A tablet has taken the words of all three scaling modes for modes from 640x400 to 1280x799. In
  `Full aspect` the fitter's ratios then named a picture 1066 pixels wide or 719 lines high, as its
  bars need. In every mode the frame count stepped in the last line before the vertical blank, which
  in `Center` lies after the lower border. **Not tested:** how the pictures look on the panel.
- The overlay plane has limits of its own ([overlay](overlay.md#cedarview)). There is no 180-degree
  plane.

### Mode set

Before the first one the load opens the clock gates of both pipes, the PLLs and the ports
(`cdv_clock_gates_open`, six bits of `DSPCLK_GATE_D`) and leaves the register's other bits. The
firmware of the two tablets we read leaves all six clear.

A commit's check refuses a clock outside the PLL's limits (`cdv_intel_crtc_mode_fixup`) and two
outputs on one pipe. The mode set then runs in this order (`cdv_intel_crtc_mode_set`):

1. The PLL's dividers go over the display sideband (`SB_PCKT`), with the PLL's clock input on and
   the PLL off. Each wait for the sideband is limited to 1 s. An HDMI port's lanes also get their
   reference from its alternate path: with the other one they may stay dead on a cold machine.
2. `DPLL_LOCK` must come within about 2 ms after the PLL is on. The lock takes about 0.1 ms.
3. The timings and the pipe. `PIPECONF`'s state bit must come within 60 ms, a whole frame even at 24 Hz.
4. When step 2 or 3 fails, the pipe and the PLL go off and both steps run once more. A second
   missing lock leaves the pipe off ([commit failures](#commit-failures)). A second missing state
   bit with the PLL locked is a warning (`pipe left on without its state bit`), and the pipe stays
   on: we have not shown that the bit is reliable on every board.
5. The plane.

A pipe's DPMS off forgets its mode, so every DPMS on is this mode set with its two checks.

### Watermarks, vblank and power

- `cdv_update_wm` writes the FIFO's split (`DSPARB` `0x3f3e`), then one set of FIFO words for a
  single running pipe and another for none or two. `DSPFW4` to `DSPFW6` lie at `0x70070`, `0x70074` and
  `0x70078` (`CDV_DSPFW4`), not at Oak Trail's addresses, where Cedarview has pipe A's DisplayPort clock
  ratio. Self-refresh stays off. The firmware's is switched off before the first mode set
  (`cdv_firmware_off`): `FW_BLC_SELF`, then a vblank. No write goes to the overlay there: one of 0 to
  its address would make it load its registers from there, and at address 0 of the GTT lies the
  firmware's picture, whose pixels could turn the overlay on. Its first write is that of its first
  picture ([overlay](overlay.md#cedarview)). Whether the FIFO needs a write to leave its self-refresh
  state is not known. After a restart the firmware of both Q552 has self-refresh off (`FW_BLC_SELF`
  reads 0), so the driver has nothing to switch off there.
- The frame counter is `PIPExFRAMEHIGH` alone, 16 bits: the frame byte in `PIPExFRAMEPIXEL` stays 0.
  It steps on the last visible line, so it is DRM's count as it is, without the correction from the
  pixel count that the other chips need. Measured on pipe B of two Fujitsu Q552 at 1280x800: the line
  counter at `PIPExCONF` - 8 runs from 0 to 821, and the frame counter steps while it reads 799,
  the last of the 800 lines shown. Pipe A's line counter is at the same place in the layout; nobody
  has measured it.
- The pixel count in `PIPExFRAMEPIXEL` stands still, so a vblank's timestamp comes from the line
  counter (`scan_lines`), exact to a line. On line 799 nothing tells whether the count has stepped,
  and the plane still reads the old buffer. So the timestamp query waits for the next line, one
  line's time at most (21 µs on that panel) and with interrupts off, and DRM then reads the count
  again. A count thus never gets its neighbour's time, and no event goes out while line 799 is read
  ([the flip event](#page-flips)).
- The graphics island must report power before anything reads the SGX. The driver waits up to
  100 ms, a limit of its own. A timeout fails the load with `-EIO`, and the firmware's console stays.
  A firmware may leave the islands' I/O range off (`APMBA`, bit 31), as on the Fujitsu Q552. Then
  nothing can cut an island and all are on, as at reset: the driver sends no request.
  The core behind it is an SGX545 ([GPU cores](../../architecture/gpu-cores.md)). The load resets the core and checks its identity as on the
  other chips.
- `PGETBL_CTL` reads back without its enable bit (`0x7ffc0000` on both tablets, with the table in
  use), as on Oak Trail. The check of the table's root before a client's buffer goes on a plane
  therefore compares the address alone (`pgetbl_mask`).
- The backlight is the display's own PWM, active high whatever the VBT says. In the combination
  mode PCI configuration byte `0xF4` scales its duty. A PWM without a period stays the firmware's
  (`no backlight device`).
- Hotplug on the VGA and HDMI pins queues a work that reads the outputs again. The removal waits
  for it.

### Sleep and wake

The driver refuses [system sleep](execution.md#system-sleep) on Cedarview (`cdv_sleep_supported`), and
the load logs `System sleep off: not supported on Cedar Trail yet`: no board has slept with the code
below. On one board the driver's own freeze and resume have run with the machine awake: the picture
came back, and the 3D engine and the decoder worked on after it. Cedarview's part of the common order:

- Every pipe goes off before the sleep and comes back with a full mode set after it
  (`sleep_pipes_off`), so no pipe register is saved. A display that a failed step left dark after the
  wake says so in the log (`Display not turned on again after the sleep`).
- Saved are the words that no mode set writes whole (`cdv_sleep_regs`): the clock gates, the FIFO's
  split and words, the VGA port, the panel's port, scaler, light and delays; then `PP_CONTROL` with
  the panel's power target off, and PCI configuration byte `0xF4`.
- The wake runs in this order:
    1. It waits for the graphics island and opens the clock gates.
    2. The firmware's self-refresh goes off, with a line in the log when it was on, and then its
       VGA plane.
    3. A pipe the firmware lit stops, and the page table returns with the graphics control word, as
       on Oak Trail.
    4. A panel that is still on goes off, as it ignores a write of its delays until then. One whose
       power stays on for 5000 polls (5 to 10 s) ends the wake in a HOLD (`panel power off:
       PP_STATUS ...`, `System resume failed`). The delay between two power cycles may still run
       when the power is gone: the log has the status word (`Panel power status ...`). Both PLLs
       then get their sync lock bit, and the saved words return with `PP_CONTROL` last.
    5. The memory controller gets its setting against flicker (`cdv_errata`) again.
- With a panel its three delays must read back as saved, or the wake ends in a HOLD (`Panel delay ...
  reads ... after the sleep`): the panel's power is not switched with wrong ones.
- A monitor plugged or unplugged during the sleep raises no interrupt, so the outputs are read again
  once the picture is back (`sleep_probe`). Another monitor in its place is noticed on HDMI by its
  EDID, on VGA only at the next probe that user space asks for.
- After a HOLD ([unknown results](execution.md#unknown-results)) the screen stays dark until a reboot, also
  when the sleep failed before any power was cut: the pipes went off first, and a held device takes no
  mode set. A wake that fails before the firmware's own pipes are stopped can leave their picture on.
  The machine itself runs on and can be reached over the network. The log says `resources retained
  until reboot`.
- No island is cut: the firmware leaves their I/O range off on both Q552 tablets. The SGX545
  gets its clocks and is reset as at load.

To check a change without a board, run the [mode-set fixture](../../development/tests.md); its
[Cedarview log](../../../tests/kernel/display-modeset-cedarview.golden) holds the register sequence
that this code writes, not one recorded on a tablet. The [display GTT
fixture](../../development/tests.md#display-fixtures) runs the chip's setup, outputs, backlight and
hotplug on models of the registers and the message bus
([test_cedarview.c](../../../tests/kernel/test_cedarview.c)).

## Off pipes, DPMS and backlight

This section covers stores on a pipe that is off, how DPMS and the lid switch the panel, and what
the backlight returns to.

- A typed show on a pipe turned off by another master can be refused before access.
- A committed store on an off pipe reads `PIPECONF` and writes no plane register. A witnessed stop
  permits normal retirement and the out-fence gets `-ENOLINK`; an unwitnessed one holds the owner
  and the out-fence gets `-EIO` ([events](#events-and-out-fences)).
- Only `PIPECONF` may be read on a disabled pipe (HW-DISP-001).
- A mode that only the pipe's mode set refuses leaves the pipe and its panel off
  ([refused in the mode set](#a-mode-refused-in-the-mode-set)).

The legacy DPMS off switches only the panel, through its encoder, and the pipe keeps running:

- under a typed front;
- under a legacy framebuffer while the pipe has a display owner.

Otherwise, and always on Oak Trail's HDMI pipe (above), it stops the pipe too, as fbdev's blank and
an atomic `ACTIVE` 0 do.

On Oak Trail the backlight goes off and on with the panel through the firmware's switch (a `_DSM` of
the GPU's ACPI node) where the board has one, otherwise through the PWM backlight if the driver
registered it ([backlight](#backlight)). With neither, the backlight is left as it is.

On Poulsbo:

- Power off leaves the PWM dark for the VBT's polarity.
- Power on restores the duty that was live at power off, or the level set while it was off,
  whose meaning that polarity gives (duty zero is full brightness on an inverse panel).

On Poulsbo the lid (the OpRegion's lid word, polled) takes the same step:

- Closing saves the duty and powers the panel off.
- Opening powers it on only while the panel's DPMS is on, so a panel DPMS turned off stays dark
  and the level the user or ASLE set before closing returns.

### A mode refused in the mode set

Most modes that cannot be shown are refused at the check. These get past it and fail in the commit's
mode set:

- on Poulsbo, a clock so far below the PLL's 20 MHz minimum that even the nearest setting, which is
  otherwise taken, is at least twice it (`Couldn't find PLL settings for mode!` in the kernel log).
  Clocks above 400 MHz are refused at the check;
- on Oak Trail's HDMI pipe, a unit [held](#unit-held-after-a-failed-reset) in that mode set's reset.
  Its clocks are refused at the check ([mode limits](#mode-limits));
- on Tunnel Creek's pipe B, a PLL that does not lock (`pipe B's PLL does not lock`). Clocks above
  200 MHz, outside the receiver's range or out of reach of its divisors are refused at the check.

On Oak Trail's other outputs and Tunnel Creek's pipe A a clock that the PLL's divisors only come near is logged
(`Failed to find proper PLL settings`) and shown with the nearest ones; without any divisors the mode
set fails and the pipe stays off.

The commit completes and `ACTIVE` reads 1, but the pipe and its panel stay off, and the kernel log
names the CRTC and the error (`mode set failed`). Until a mode set succeeds:

- a commit with the primary plane is a full mode set, so one without `ALLOW_MODESET` (a legacy flip)
  gets `-EINVAL`;
- the overlay does not go on there, and a system sleep neither saves nor restores the pipe or its SDVO
  port's mode;
- a cursor move, image or hide is taken but not written. The mode set that lights the pipe then writes
  the cursor as the plane has it.

## Primary and cursor planes

Each pipe has a primary plane and a cursor plane. This section lists what each accepts, where
cursor images live, and when a cursor image is copied.

### Primary plane formats

Each pipe's primary is a universal plane listing the formats gma500's base programming shows:
C8, XRGB1555, RGB565, XRGB8888 and ARGB8888 (alpha ignored). SETCRTC refuses any other format.
Tunnel Creek's leaves out XRGB1555, over which its overlay stops
([HW-TNC-016](../../hardware/platforms.md#hw-tnc-016)).

The plane covers the whole pipe unscaled, except on Poulsbo for a typed XRGB8888 image scaled
over the whole pipe, which the overlay shows while this plane is off
([a primary plane's scaled image](overlay.md#a-primary-planes-scaled-image)).

### Cursor plane

Each pipe also has a cursor plane (`DRM_CAP_CURSOR_WIDTH` and `HEIGHT` 64). It shows one 64x64
ARGB8888 image of a gma500 BO or a typed framebuffer of a `SCANOUT` BO (a Wayland compositor's
hardware cursor, below).

The legacy cursor ioctls reach it through the core's universal path, which makes a framebuffer of
the handle at every SetCursor.

- On a running pipe, a new image or a move of a shown cursor is an async update that writes the
  registers at once, in gma500's order, without waiting for a pending flip:
    - a new image: the image copied into the cursor's own memory, then `CURxPOS`, `CURxCNTR` and
      `CURxBASE`;
    - a move: `CURxPOS` and `CURxBASE`.
- Showing a hidden cursor or hiding it is a blocking commit, and so is every change while the
  [pipe is off](#the-cursor-when-its-pipe-stops).
- A gma500 cursor image is pinned per plane state: each commit's `prepare_fb` pins it and the
  cleanup of that state unpins it, also when a flip's deferred cleanup runs after a later commit
  brought the same image back. The replaced image goes at once, while the pipe may still draw its
  last frame with it: the plane reads the [copy](#cursor-memory), never the image.

Refusals:

| Input | Error |
| --- | --- |
| A 32x32 image | `EINVAL` |
| A poulsback BO that is not `SCANOUT` | `EINVAL` from `fb_create` (ARGB8888) |
| A gma500 BO under 16 KiB | `ENOMEM` |
| A gma500 framebuffer with a padded pitch or a plane offset | `EINVAL` |
| The console's object (`GETFB` gives the DRM master its handle): stolen memory, no pages to copy | `EINVAL` |

### Cursor memory

Each CRTC owns 4 stolen pages of cursor memory, allocated at load. With Tunnel Creek's
driver-owned GTT there is no stolen memory, so no cursor memory either, and every cursor image is
refused (`ENOMEM`; clients draw the cursor themselves) ([HW-TNC-005](../../hardware/platforms.md#hw-tnc-005)).

- The console's stolen backing follows them (at 32 KiB with two CRTCs, on Oak Trail as on
  Poulsbo). A console that fits stolen memory but not beside them gets no buffer; from Linux 6.6
  on it is made at 16 bpp instead.
- A failed allocation is a load-time error (`no cursor memory`), after which that pipe refuses
  every cursor image (`ENOMEM`).

Every image is copied there, a gma500 BO's as a typed one's. `CURxBASE` names that memory from load
on: by its physical address on Poulsbo, by its GTT offset on Oak Trail.

The copy is made when a framebuffer becomes the plane's image. A client that draws into the image
already shown sees no change until it sets another framebuffer; the legacy SetCursor makes one each
time.

### The cursor when its pipe stops

A commit that stops a pipe, for ACTIVE 0, a disable or a mode set, first turns a shown cursor off
(`CURxCNTR` and `CURxBASE` 0) while the pipe still runs. So the pipe never starts on an image that the
plane has left meanwhile and whose pin is gone.

While the pipe is off, a cursor hidden, moved or given a new image, by an atomic commit or by the
legacy ioctl, is taken into the plane's state. Nothing is written to the stopped pipe or copied into
the cursor memory.

The commit that turns the pipe on, or sets its mode, writes the cursor once the pipe runs, also when
it leaves the plane alone: image, position, control and base as the plane then has them. A hide that
the registers do not have yet is written there too.

### Typed cursor images

A typed cursor framebuffer is accepted at any pitch `ADDFB2` accepts. Its 64 rows are copied,
packed, from the BO's pinned pages (row by row, page segment by page segment, with no lock and no
display pin) whenever it becomes the plane's image, outside the power gate.

What is not copied:

- Content rendered into the framebuffer already on the plane, until the next mode set or ACTIVE 1
  copies the image again. A new image needs a new framebuffer, as wlroots' cursor swapchain and the
  legacy ioctl give.
- An image set while its pipe is off, until [the pipe comes on](#the-cursor-when-its-pipe-stops).

Writers:

- Its writers (the BO's WRITE fences) are taken only when it becomes the plane's image, so an
  unchanged cursor in later commits waits for nothing.
- An image whose writer failed is shown (its pages are readable).
- A legacy image change whose writer still runs takes the blocking commit instead of the async
  update. That test is made at the check, not at the copy: a legacy client that queues a render
  into the new image in between gets it copied mid-render, shown until its next image.
- The copy at a mode set or ACTIVE 1 waits for no writer when the cursor plane is not in that commit.
  An image that its client is redrawing just then may be copied half drawn, and it stays so until the
  next image, mode set or ACTIVE 1.

On a change the image may tear for one frame, as gma500's copies do.

## Framebuffers and display GTT updates

This section summarises how a framebuffer becomes scanout memory and what a refused GTT update
leaves behind. The details are in [the typed foundation](#typed-display-lifetime-foundation).

- A SCANOUT BO becomes a typed framebuffer when KMS registers its layout; its plane starts at
  offset zero.
- For a legacy GEM framebuffer, the programmed address includes the plane byte offset and pan
  within the image.
- Registration checks that each row fits in the object.
- The primary plane keeps its mapping pinned until the image retires.

A display GTT update checks the SGX [source epoch](../../reference/glossary.md#source-epoch)
under its lock for each group of at most 16 entries, with a posting read of the last word written
even if a later group is refused.

- A refused later group leaves a partly mapped typed buffer pinned.
- A refused removal keeps the image and its pages.
- A legacy unpin may finish after drained device removal if no other loss is recorded.

When replaced typed images are pending, the mode-set tail requires a stop witness. If it fails,
the old image stays held and the helper skips programming the new mode. This occurs after the
state swap and is not a general pre-commit check.

The rest of that commit writes nothing more to the pipe either: no panel DPMS through its encoders,
no cursor image or position, and no overlay show.

- The overlay's refusal sets `-EIO` on the client's out-fence (a page-flip event alone arrives as
  usual).
- An overlay already off is not held; one still on there is held with the pipe, so the image it
  shows is kept, and is never turned off there (no overlay write, no load wait on that pipe's frame
  counter).

A DPMS off or disable whose typed store fails holds the owner the same way and writes neither the
encoders' DPMS nor the pipe's stop.

This applies to every held owner, whatever held it (an unconfirmed stop, a failed store or unmap,
a source loss): its pipe is in an unknown state until reboot.

- A later mode set, DPMS change or disable of that pipe is refused (`-EBUSY`) at check time.
- Later legacy cursor moves and SetCursor take the blocking commit, which writes no cursor register
  there.
- A pipe that becomes held in the commit that was to stop it had its cursor turned off before; if it
  runs on, it does so without a cursor.
- Legacy DPMS off, which keeps the pipe, does not blank that panel.

Other held states:

- A diagnostic read of a held pipe preserves pending status.
- A held owner refuses a legacy page flip and, for a late owner, a legacy mode change (`-EBUSY`)
  as it refuses atomic commits: neither writes a plane base.
- An unknown overlay power-cycle outcome keeps the display gate closed.
- On Oak Trail, an unconfirmed HDMI reset release also keeps its companion held. After logical
  removal its interrupt may acknowledge the shared line, but deferred hotplug work does not probe
  or program the connector.

The [display lifetime](../../architecture/lifetime.md) separates publication, retirement and
HOLD; the primary-plane mapping and stop witnesses are detailed below.

## Atomic internals

Every display change, legacy or atomic, goes through one atomic check and commit. This section
describes what the check enforces, how a commit can fail, how blocking and nonblocking commits
run, and how connector properties are stored.

### Atomic state and the check

CRTCs, primary planes and connectors keep atomic states, and every legacy entry runs through
them:

- SETCRTC and page flips through `drm_atomic_helper_set_config` and
  `drm_atomic_helper_page_flip`;
- DPMS and fbdev's commits through the core's atomic paths.

`DRIVER_ATOMIC` is on: a client that sets `DRM_CLIENT_CAP_ATOMIC` gets the atomic ioctl, the
atomic properties and `TEST_ONLY`. X and every other legacy client keep the legacy ioctls, which
run through the same check and commit.

`psb_intel_atomic_check` refuses any state that enables an unqualified pipe before an encoder or
CRTC callback runs. A pipe qualifies when some output's encoder can drive it (its
`possible_crtcs`), one rule for every output:

- the panel's pipe, B on Poulsbo and A on Oak Trail;
- Poulsbo's pipe A through the SDVO VGA encoder;
- Oak Trail's pipe B while the HDMI function is bound;
- Tunnel Creek's pipe A through its LVDS port, and its pipe B through the SDVO encoder, once that output
  exists ([HW-TNC-009](../../hardware/platforms.md#hw-tnc-009)).

The check also:

- makes a legacy framebuffer's format change a mode set;
- keeps the pipe active through a legacy DPMS off under a typed front or a display owner, so that
  only the panel switches ([DPMS](#off-pipes-dpms-and-backlight)).

Both pipes may be lit at once: DPMS is admitted per pipe against that pipe's owner, and no commit
takes a pipe exclusively.

An enabled pipe may run with its primary plane off (HW-DISP-006):

- The plane's enable bit follows its framebuffer in the mode set, DPMS on and the base change.
- A plane going off waits one vblank before its scanout pin is released, and so does a legacy
  base change to another framebuffer on a running pipe (SETCRTC): it sleeps one frame of the
  pipe's mode, so the old object is unpinned only after the new base latched.
- A commit that turns the primary off or on runs blocking.
- A first typed show on such a pipe, without a mode set, is a late owner's (see
  [Late pipes](#late-pipes)): its store turns the plane on. Under an owner it is refused
  (`EOPNOTSUPP`).

Every refusal of the check names its step in a KMS debug line. The check also holds every rule of
the typed path that a state alone decides (`poulsback_display_psb_atomic_check`: the typed
framebuffer's geometry and layout, the console an owner can take, the legacy framebuffer's
return), so TEST_ONLY answers as the commit does.

### Commit failures

An admitted commit can still fail:

| Error | Cause |
| --- | --- |
| `-ENOSPC` | the window's image slots or room, with no replaced image left to reclaim ([mapping](#mapping-on-first-show)) |
| `-EXDEV` | a framebuffer already mapped in another window |
| `-EBUSY` | a pending flip, a held owner, or display power not available |
| `-ENOMEM` | out of memory |
| `-EIO` | power |
| `-ESTALE` | the owner's plane words or the GPU's epoch |
| `-EINTR` | in a fence wait |
| a failed writer's error | a writer of the image failed |
| `-EINVAL` | a different typed framebuffer on a pipe that stays off (a store needs a running pipe; a refusal) |
| `-EINVAL` | nonblocking only: a flip to the typed framebuffer already shown under another rotation |

A flip to the one already shown stores nothing and completes after that buffer's writers.

Every refusal of `psb_intel_atomic_commit` comes before the state swap, and so do the connectors'
property values (sent at ioctl time, a nonblocking flip's too).

### Blocking and nonblocking commits

- A blocking commit runs the tail in the caller.
- A nonblocking commit of plane changes alone (typed to typed under an owner that shows one, or
  legacy to legacy: a page flip) runs it in a work item on the display's workqueue, after its
  buffer's writers, and returns at once. While the last flip is pending the next one gets
  `-EBUSY`.
- Any other nonblocking commit (an atomic client's first typed show, a mode set or DPMS) runs in
  the caller as a blocking one, on the same path.
- A blocking commit first waits for the earlier commits' `flip_done`, so fbcon's return waits for
  a flip in flight.

The tail keeps the legacy helpers' order:

1. the pipes that go off or stop on the old routing;
2. the new routing;
3. each pipe's mode set, DPMS on or plane update;
4. the panel's DPMS.

It omits their writes to objects no state holds (an SDVO encoder no state routes): the register
sequence is [`display-modeset.golden`](../../../tests/kernel/display-modeset.golden). A flip's
commit cleanup waits for `flip_done`, so it runs in the latch's release work.

### Connector properties

The driver's own connector properties (backlight, the LVDS scaling mode, SDVO's TV and picture
values) keep their committed values in the property store, and a commit's new values in its
connector state (`struct
gma_connector_state`): `atomic_get_property` reads the state's value, else the store, and
`atomic_set_property` only checks and stages it.

- The commit applies what it set last before its state swap (`gma_connector_apply`), storing each
  value the hardware took: the backlight is set and SDVO's command sent there. A TEST_ONLY or
  refused commit therefore changes neither the store nor the hardware.
- An SDVO command that fails (`-EIO`) fails the commit with that property's store unchanged (a
  legacy SETPROPERTY returns that error).
- A failed property rolls the commit's earlier ones back, last first: each store and its hardware
  get their old value again (an old value the hardware refuses is logged and stays stored), and
  so do all of them when the state swap fails. An
  SDVO margin's cached value and its partner's store change only after its command succeeded.
- The scaling mode takes effect at a mode set, which reads it: see [panel scaling](#panel-scaling).

### Panel scaling

The panel's pipe (B on Poulsbo and Cedarview, A on Oak Trail) runs the panel's own timings. A
smaller mode is the pipe's source (`PIPESRC`), and the panel fitter scales it to the active area.

The connector's `scaling mode` property selects how:

| Value | Poulsbo | Oak Trail | Cedarview |
| --- | --- | --- | --- |
| `Full` (default) | `PFIT_CONTROL` auto-scaling (`0x80000660`, bit 3 with a dithered panel): the picture fills the panel | `PFIT_CONTROL 0x80000000` | As Oak Trail with the pipe's number: `0xa0000000` |
| `Full aspect` | A mode narrower than the panel's aspect (pillarbox) or wider (letterbox): centred active area, `LVDS` border bit, the same `PFIT_CONTROL` word. A mode of the panel's aspect: as `Full` | `PFIT_CONTROL` pillarbox (`0x88000000`) or letterbox (`0x8c000000`). A mode of the panel's aspect: as `Full` | As Oak Trail: `0xa8000000` or `0xac000000` |
| `Center` | Not listed | `PFIT_CONTROL 0`: the fitter is off, and the mode set centres the picture | `0x20000000`: the fitter is off, and the commit's check centres the picture in the timings, with the `LVDS` border bit |

The enum lists only what the chip's panel has a path for (`psb_create_scaling_property`), so the
core refuses any other value with `-EINVAL`, and `psb_intel_lvds_atomic_set_property` takes every
listed one. A compositor may set any value that the enum lists: KWin sets `None` when it is there,
and leaves the panel off when that commit is refused. So the core's list, which has `None`, is not
used.

On Poulsbo, `psb_intel_lvds_fixup` centres a pillarboxed picture in the commit's check, with the
picture's width the mode's at the panel's height (`hdisplay × panel vdisplay / vdisplay`):

- The active width (`HTOTAL` bits 11:0) shrinks to that width, and the border on each side is half
  the difference, rounded up to an even count.
- `HBLANK` and `HSYNC` keep their widths and follow the right border, sync centred in the blank, and
  the total stays.
- `psb_intel_crtc_program` sets `LVDS` bit 15 (border) exactly when the active area ends before the
  blank, so the bars show the `BCLRPAT` colour, which the driver does not write: it read 0 (black)
  on the VAIO P, Dell and LOOX.
- The vertical timings, the clock and so the vblank and flip timing do not change.
- A picture less than two pixels narrower than the panel keeps `Full`'s registers: it leaves no room
  for the even left border.

A wider mode is letterboxed the same way in the other direction, as EMGD's mode match and i915's
gen3 `centre_vertically` do it (Poulsbo's fitter has no aspect bits; bits 27:26 are Oak Trail's):

- The picture's height is the mode's at the panel's width (`vdisplay × panel hdisplay / hdisplay`),
  the active height (`VTOTAL` bits 11:0) shrinks to it, and the border above and below is half the
  difference, rounded up.
- `VBLANK` and `VSYNC` keep their widths and follow the bottom border, sync centred in the blank,
  and the total stays; `LVDS` bit 15 is set as for a pillarbox.
- The frame period is unchanged, but the vblank starts one border earlier in the panel's scan: on
  the Dell and LOOX panels (1280×800) 1280×720 gets 40 lines above and below, and its vblank starts
  at line 760 instead of 800. The vblank timestamps and the scanout position follow, as they read
  the programmed timings (`psb_intel_crtc_get_scanout_position`).
- A picture less than two lines shorter than the panel keeps `Full`.

The `scaling mode` value comes from the commit's connector state. A chip whose `PFIT_CONTROL` has a
scaling mode field (`pfit_mode` in its `psb_ops`) keeps `Full`'s timings here and gives the value to
the fitter in its mode set (`gma_lvds_fitter`). Only Cedarview's `Center` changes the timings of
such a chip (`center_timings`, `psb_intel_lvds_center`): the active area shrinks to the mode itself,
with the borders, blank and sync as described above, in both directions. A side one pixel or line
short of the panel's keeps the panel's length, and the fitter scales the picture to the active area
with `Full`'s word. The `LVDS` border bit stays set after `Center`: without a border it has nothing
to send. The `mode_fixup` hook, which passes no state, keeps `Full`'s timings too.

A changed value on a panel whose enabled CRTC shows a mode other than the panel's makes the
commit a mode set of that pipe (`psb_intel_lvds_connector_atomic_check`). A native mode and the
backlight need none. A legacy `SETPROPERTY`, such as the [DDX's](../xorg.md#outputs-and-modes),
therefore rescales at once.

The debugfs file below prints the fitter's ratios, `LVDS`, `BCLRPAT` and the timing words. A
scanout capture is taken before the fitter, so the bars show only on the panel itself. The
register sequences for both Poulsbo panels are in
[`display-modeset.golden`](../../../tests/kernel/display-modeset.golden).

### SDVO pixel multiplier

An SDVO link runs at 100 MHz or more. For a mode with a lower dot clock the pipe's PLL runs at two
times (from 50 MHz) or four times the dot clock, on every chip. The PLL's multiplier
field and the encoder's clock rate name the same factor (`gma_sdvo_pixel_multiplier`), while the
adjusted mode and the encoder's timings keep the dot clock.

### SDVO outputs

An SDVO device can have several outputs, VGA beside S-Video for example. They share one encoder, and
each has a connector of its own. A commit programs the output of the connector in its state
(`output_flag`), and as what that output is: a TV, a panel, a digital one or VGA. Which output was
detected has no part in it:

- A connector that the user forces on (`video=VGA-1:e`, or `on` in its sysfs `status`) is never
  detected, and takes a mode like any other. Without an EDID the kernel offers it modes up to 1024x768.
- A display sensed on another output of the device changes nothing for the one that is lit.

The DRM core gives an encoder to one connector at a time, so two outputs of one device are never lit
together.

For a TV and for a panel with a mode of its own, the device chooses the timing of its input. The check
tells the device the output's timing and asks for the input's, in `TEST_ONLY` too, but changes no field
of the encoder; the mode set asks again. For the other outputs the check sends nothing.

One thing does come from a detection: whether a digital output's monitor takes HDMI, and sound. Its
connector keeps what the EDID said in its own detection, whatever is detected on another output, until
a detection finds the monitor gone. Forced on without a detection, it gets a DVI signal.

### SDVO detection

Nothing polls Poulsbo's VGA from the load on: a monitor is noticed when user space asks for a probe
(`xrandr`). A poll holds the connector lock for some 45 ms there, 30 ms of them a wait for an
encoder with TV outputs, and a page flip that comes meanwhile waits for it. Tunnel Creek's HDMI is
polled ([HW-TNC-013](../../hardware/platforms.md#hw-tnc-013)): its bus runs in hardware, and the
one receiver tried has no TV outputs. The DRM core would poll VGA too, every 10 s:

- From 6.6 on it always starts the poll, after every sleep too. There the driver does not mark the
  VGA connector for polling.
- On 6.1 the core does not start the poll after the console's probe, and the driver starts it on
  Tunnel Creek alone. For VGA it runs only once a probe that user space asks for has found a change,
  and ends at the next sleep. If the console never probed (fbdev emulation is off), the core starts it
  at the load. The VGA connector is marked for plugging and unplugging (stock gma500: plugging only),
  so a poll asks with a monitor connected too. It stays marked on 6.1 alone because the poll is this
  rare there. A VGA output of a Tunnel Creek's receiver
  would be polled from the load on; no such board was tried.

6.1's poll asks the encoder what it senses, and reads the EDID only when no monitor was connected
before: on Poulsbo the driver makes the DDC bus's clock itself, so by calculation one 128-byte block keeps a CPU
busy for some 50 ms. A monitor put in another's place between two polls, or during a sleep, is
therefore noticed at the next probe that user space asks for; such a probe always reads the EDID.

An SDVO output's detection and modes read EDID only on the SDVO's own DDC bus. That bus runs
through the SDVO device: a command, the bus switch, points the next transfer at the monitor, and that one
alone. The driver holds the GMBUS port from the bus switch to the end of the transfer, so another command,
such as a mode set's during a read through `/dev/i2c-N`, cannot come between them. In the same way it holds
the port from each command until its answer is read; the hold ends between two commands. Poulsbo has no CRT
port, so the analog connector's DDC that stock gma500 falls back to is GMBUS pin 0: five 50 ms
timeouts per read on a sinkless output forced on, and never an EDID.

An SDVO device whose init fails after some of its outputs were set up (a command it refuses) is
left out whole: `psb_intel_sdvo_init` removes the connectors it made before the encoder they name,
and the load goes on with the other outputs. It makes none when the chip's setup got no GMBUS
(`no GMBUS, so no SDVO output` in the log); a panel on the chip's own port needs none.

## Atomic uAPI

This section describes the atomic interface as a client sees it: the properties a commit takes,
which plane and CRTC transitions are refused, and how the console, DPMS, mode sets and CRTC
disables interact with a typed front. A **typed front** is a typed framebuffer shown on a pipe
under its owner.

### Properties and TEST_ONLY

An atomic commit takes:

- the plane's `FB_ID`, `CRTC_ID`, position and source and `IN_FENCE_FD`;
- the CRTC's `MODE_ID`, `ACTIVE`, `OUT_FENCE_PTR` and `GAMMA_LUT` ([Gamma](#gamma));
- the connectors' `CRTC_ID` and driver properties.

`TEST_ONLY` runs the whole check and returns its answer with nothing stored, written, fenced or
sent, but for the question to an SDVO device about a TV or a panel ([SDVO outputs](#sdvo-outputs)). It
refuses `PAGE_FLIP_EVENT` (`EINVAL`, the core).

### Gamma

Each CRTC has `GAMMA_LUT` with a `GAMMA_LUT_SIZE` of 256, and no `DEGAMMA_LUT` or `CTM`: the pipe's
palette is the only stage the driver programs, 256 words with eight bits a colour.

- A table of any other size is refused (`EINVAL`), in `TEST_ONLY` too. Without a table the palette
  is linear.
- A commit that changes only the table on a running pipe loads the palette at once: no mode set, no
  wait for a vblank. A frame scanned out during the load can mix both tables.
- A pipe that is off or held stores the table and writes no register. Each mode set and DPMS on
  loads the table of its CRTC's state. System resume writes back the words that the sleep saved.
- The legacy gamma call sets the same table: the core turns its ramps into a blocking commit, which
  waits for a pending flip.
- The core keeps the table when a client exits; the next client that sets one replaces it.
- The table is the pipe palette's alone. The overlay plane has its own gamma, which the driver keeps
  linear. Whether the pipe's palette also reaches the overlay's image is not measured.

The [display modeset](../../../tests/kernel/README.md) check covers the table's size, the load on a
running pipe and at a panel's mode set and DPMS on, and the stopped and held pipes; the `hdmi` suite
the load as an HDMI output starts. No check covers the palette over a system resume or a client's
exit.

### Refused transitions

The check refuses with `EOPNOTSUPP`:

- a plane change to or from a typed framebuffer onto another CRTC or onto a disabled one (a typed
  framebuffer on a CRTC with no mode);
- a first typed show in a mode set over a console on a pipe that is off (a late pipe's is
  admitted, below);
- a first typed show over a legacy framebuffer that a client left panned (not at position 0);
- a return to the console's framebuffer in a mode set that stops the pipe;
- a change between a typed framebuffer and any legacy one but the console's while the pipe's owner
  has a console, by a flip and by `SetCrtc` alike: the console's framebuffer has to come back first.

It refuses with `EINVAL` a return to the console's framebuffer in a mode set the console does not
cover.

### A 16 bpp console

The console may be gma500's 16 bpp RGB565 one: fbdev's fallback when 32 bpp does not fit stolen
memory, as with a 1920x1080 VGA monitor at boot on the LOOX.

- Typed shows and typed mode sets over it are admitted as over an XRGB8888 console.
- A mode is covered at its two bytes a pixel.
- A typed image takes the 128-byte-aligned row.
- The console's pitch is a typed pitch only where it holds the 32-bit row (at least
  4 x `hdisplay`, a narrow mode); else a typed image at it is refused (`EINVAL`).

These rules read the states only, never how far an earlier commit's work has got. So the console's
return (RMFB, `fb_release`, a primary disable) passes the check while a flip's work is pending, and
its commit waits for that flip.

### DPMS and ACTIVE 0 on a typed front

- The legacy DPMS entry, which turns the connectors off first, keeps a typed front's pipe and
  switches the panel alone (Oak Trail's HDMI pipe stops instead, as for `ACTIVE` 0).
- A compositor's `ACTIVE` 0 on a typed front stops the pipe with gma500's own DPMS-off sequence,
  and the typed image stays mapped.
- A plane change in the same commit (a typed framebuffer, or the console's return for `FB_ID` 0)
  is stored first, on the running pipe, unless the commit also sets a mode.
- A new typed framebuffer in a mode set with `ACTIVE` 0 is refused (`EINVAL`), since its store
  would come in the old mode.
- `ACTIVE` 0 after a legacy DPMS off stops the pipe the same way.
- The panel's DPMS on forced with a relit pipe belongs to the legacy entries (SETCRTC, fbdev's
  restore: commits allowed a mode set that carry the primary plane). X's DPMS wake through
  SETCRTC relights the panel; an atomic commit without `ALLOW_MODESET` leaves a panel that DPMS
  turned off dark.

### First typed show over a console

On a pipe a console lit:

- A first typed show with `ACTIVE` 0 (no owner yet) is refused, as a store on a pipe that ends off:
  `EOPNOTSUPP` when the commit only stops a running pipe, `EINVAL` when it also sets a mode or the
  pipe is off already.
- On a running pipe, a first typed show in a mode set (Weston's first commit, which always sets
  `MODE_ID`) takes the console as its owner's framebuffer, as an owner's typed mode set does. The
  console must cover the new mode (`EINVAL` otherwise), and a primary disable brings it back in
  the new mode.

A pipe no console lit is lit by a compositor's first typed show in a mode set instead
([late pipes](#late-pipes)), and refuses one with `ACTIVE` 0 (`EINVAL`, the stopped-pipe rule).

### The console's return

**In a mode set on a running pipe** (fbdev's restore of every pipe at a switch to a text VT,
after the compositor set its own mode): admitted where the console covers that mode.

- As at a late pipe's return, the typed image leaves before the mode set stops the pipe and retires
  at that stop, and gma500's legacy base shows the console in its mode.
- The owner stays for the compositor's relight.

**On a pipe that is off and stays off** (the compositor's exit or RMFB during DPMS idle:
`atomic_remove_fb`'s first try): admitted in the state alone.

- No plane register is written.
- The shown image is replaced at a witness of `PIPECONF` alone.
- The next pipe-on is a full mode set (fbdev's restore is one), whose legacy base and stride
  precede the plane's arming (its `DSPBASE` write; the panel is not yet lit).
- On Oak Trail a turned front's return is admitted the same way, and that mode set's legacy base
  change unturns the plane (`DSPCNTR` bit 15 and `DSPLINOFF` cleared, writes only).

### ACTIVE 1 and stopped pipes

- `ACTIVE` 1 relights the pipe and stores the plane's typed framebuffer after gma500's DPMS on.
- A typed show on a stopped pipe (the plane alone) is refused (`EINVAL`), as SETPLANE's.

### Typed mode sets

A typed mode set (`MODE_ID`, with a typed framebuffer under the owner) takes any mode the owner's
legacy framebuffer still covers.

- gma500's mode set runs with the typed image's plane words where it writes a legacy base:
  `DSPCNTR` 32 bpp, `DSPSTRIDE`, `DSPBASE`, and on Oak Trail the plane state's turn with the new
  mode's `DSPLINOFF`.
- These are writes only, before the plane is armed: on Poulsbo after `PIPECONF`'s enable, on Oak
  Trail before it, as `oaktrail_crtc_mode_set` orders them.
- Then the commit's dated store follows.
- The typed image's geometry is checked against the new mode.

The owner keeps the console's recorded mode: a compositor's exit in a typed mode gives the
console back in that mode, and fbdev's restore of the console's own mode then passes.

Events of a mode set or DPMS commit are sent at the tail's end.

### Disabling the CRTC under a typed front

Disabling the CRTC under a typed front (no mode, the plane's `FB_ID` and `CRTC_ID` 0: a
compositor's exit, wlroots' CRTC de-allocation) is the console's return as the pipe stops.

- On a running pipe:
    1. the console's base is stored first;
    2. gma500's own disable runs as for the console's front;
    3. the stop's `PIPECONF` witness retires the typed image;
    4. the console's scanout pin is returned.
- On a pipe already off only the witness's `PIPECONF` read touches the pipe.

The owner stays until fbdev's restore and lastclose's finish, and a finish with the CRTC still off
finds it idle.

A typed front that enables the CRTC again (an output on again) takes the console's scanout pin
before the swap, as gma500's typed base takes none, so the next disable returns a pin that exists.
Under an owner with a console, a typed show over another legacy framebuffer (after a gma500 flip)
is refused (`EOPNOTSUPP`): the console's has to come back first.

On Oak Trail a disable of a pipe already stopped runs gma500's DPMS off, which reads that pipe's
plane and DPLL registers. The hang on such a read (HW-DISP-001) was observed on the disabled pipe A
of the [Dell Inspiron 1210](../../devices/netbooks/dell-inspiron-1210.md#display), a Poulsbo machine.

### Scanout pin record

Each CRTC records the framebuffer whose BO holds its scanout pin, with a reference. gma500's base
change and a flip's store move the record, and a disable returns exactly that pin.

The plane state never selects the BO to unpin, because a CRTC-only commit (the CRTC and its
connectors, no plane: IGT kms_vblank's mode set) leaves the plane on a framebuffer while the pipe
goes off and on.

- Under a typed front a CRTC-only disable is refused (`EOPNOTSUPP`): the typed framebuffer would
  stay on a disabled CRTC. A compositor takes the plane off in its disable.
- A primary disable (`FB_ID` 0) under a typed front on an active pipe is not refused: the plane
  shows the console's framebuffer instead, and the commit reports success.
- On a legacy framebuffer a primary disable turns the plane off.

### Events and out-fences

- A client's event and out-fence complete at the latch that shows a typed commit's framebuffer,
  for a blocking commit too.
- A commit whose store was refused after the swap still sends its event (DRM requires it) and
  signals its out-fence with an error: `-ENOLINK` when the pipe was off and the new framebuffer is
  the front at the next pipe-on, `-EIO` when the front is not the new framebuffer or is unknown
  (keep the old front and stop flipping that CRTC).
- A blocking commit returns after its store, before the latch: the replaced framebuffer may still
  be scanned out for that frame, so a client that reuses it waits for the event.
- A blocking commit of a legacy (dumb) framebuffer keeps the legacy helpers' completion, which X
  relies on: its event and out-fence are sent at the tail's end, before the latch. So does a
  mode set's.
- A client's event on an active CRTC whose commit neither sets a mode nor shows a new legacy base
  (the CRTC alone, a cursor, the overlay, or the primary plane turned off) is armed for the next
  vblank under a vblank reference, so its count and time are that vblank's.

    Sent at once it would carry the ones cached when the vblank interrupt last ran, which are stale
    while that interrupt is off: Weston (15 and later) paced its start curtain on them and never
    advanced.

    An inactive CRTC's event, or one whose vblank reference is refused, is sent at once.

The check's refusals of a client's input are `POULSBACK_REFUSE()` records (logged only with the
`submit` debug category); an inconsistency only the commit can find stays a
`POULSBACK_ERRSITE()`.

## Late pipes

A late pipe is a pipe no console lit, so it has no console for an owner to take. This section
describes how a compositor lights one, what its owner holds, and how it ends.

Examples:

- an output that appeared after fbdev's last restore while a compositor held the master, so fbdev
  deferred its hotplug (sway's `HDMI-A-1`);
- a panel fbdev left dark.

The rules:

- **Admission** (`psb_check_late`). A compositor's first typed show in a mode set lights such a
  pipe. The CRTC must be disabled with nothing on its plane, and the commit must start it running
  (`ACTIVE` 0 is refused first, `EINVAL`, as a typed base on a pipe that ends off). The typed
  image is exactly the mode at the 128-byte-aligned row. `TEST_ONLY` runs this check alone.
- **A running pipe with its primary plane off** and no owner is late too: no console is on its
  plane. An atomic client's commit with no plane leaves it so (Weston 15 and later
  lower a black start curtain into the CRTC background). A first typed show there, without a mode
  set, creates a late owner.

    Its store writes, in this order:

    1. `DSPSTRIDE`;
    2. `DSPCNTR` with the plane's enable and 32 bpp;
    3. the plane's base, which latches both, as gma500's base turns the plane on again (HW-DISP-005,
       HW-DISP-006). On Poulsbo the base is `DSPBASE`. On Oak Trail it is `DSPSURF`, and `LINOFF`,
       which still holds the last legacy pan, is written 0 before it (HW-GMA600-007).

    If a readback misses before the base is written, the pipe's earlier `DSPSTRIDE`, `DSPCNTR` and
    `LINOFF` go back, the plane off. If one misses once the base is written (the base's own, or any
    of a turned show's on Oak Trail), nothing goes back. The owner is held in both cases. The show's
    event comes with the latching vblank, as a flip's.

- **The mode set.** It writes the typed image's plane words where gma500 writes a legacy base, as
  an owner's re-enable does. On Oak Trail it also writes the plane's `LINOFF` as 0, a register
  never read on such a pipe (HW-GMA600-007).

    The store follows once the pipe runs. A legacy framebuffer the pipe showed before (fbdev's
    console) has its scanout pin returned there, after the prepare's stop: the late owner keeps no
    console pinned under its typed fronts.

- **The late owner.** It has no console: no legacy framebuffer, words or scanout pin, and it takes
  any mode. The commit creates it before the swap, after the pipe's last flip settled.

    A commit refused after that (a failed writer on either pipe, after `prepare_fb` mapped the
    image) unmaps what it mapped and finishes the owner, also on a running pipe whose primary plane
    was off (Weston's curtain). Nothing is left: no owner, window, power reference or display user.

- **Later shows** go through the owner as on any pipe: flips, a mode change, a second first
  show after the exit.

    A typed show over a legacy framebuffer on a late pipe (fbdev's console; a compositor that
    relights without turning its CRTCs off, in fbdev's mode or another) is made a mode set
    (`psb_intel_atomic_check`), as fbdev's console onto a typed front is: the pipe stops in its
    prepare, and the typed base comes on with gma500's mode set.

- **The compositor's exit stops the pipe; no console comes back where none was.**
    - wlroots' CRTC disable stops it as a typed CRTC disable does.
    - On the core's `remove_fb`, the first try (the plane off a running pipe) gets a plain `EINVAL`.
      The core's retry with the CRTC off then stops the pipe.
    - The image retires at the stop's witness.
- **fbdev's console on a late pipe** (a VT switch's forced restore, its deferred hotplug, the
  suspend console switch).

    A legacy framebuffer onto a late owner's typed front is made a mode set
    (`psb_intel_atomic_check`). The tail takes the typed front off before the prepare stops the
    pipe, the image is replaced at that stop's witness, and gma500's legacy base shows the
    console with its own scanout pin.

    Any legacy change on a late owner's pipe passes (fbdev's relight of a stopped late pipe, the
    compositor's CRTC disable on its return): the owner has no console to keep, and its images,
    replaced at witnessed stops, are no longer fetched. They stay mapped while the compositor's
    framebuffers live (a VT switch) and retire as those go.

- **The late owner's end.** A legacy change (fbdev's console after the exit), or lastclose,
  finishes the late owner once nothing is mapped. The finish first flushes the display queue, so
  the compositor's last image, queued for retirement as its framebuffer went, is gone by then.

    Until that end the owner keeps its power reference: a late pipe whose compositor exits while
    another client keeps the device open stays without runtime PM until the next legacy change on
    it.

    A CRTC-only enable beside a late owner passes (it has no console to need).

## Changes from the legacy entries

This section lists where the driver's results differ from stock gma500's legacy (non-atomic) KMS
entries.

- DPMS standby and suspend on a console front turn the pipe off, as off does; the core maps both
  to off.
- SETCRTC on a pipe that DPMS turned off turns it on; with a new framebuffer or position it is a
  full mode set.
- SETPLANE with a new framebuffer or position on the primary plane of a pipe that is off or
  disabled (including a format change, otherwise a mode set) is refused (`EINVAL`) before any
  register is read; the legacy entries program the stopped pipe's plane
  ([HW-DISP-001](../../re/register.md#display-pipes-and-scanout)). The core refuses a page flip on such
  a pipe already.
- A blocking commit whose pin fails logs the failure and keeps the old base. An ordinary page flip
  pins its buffer before the swap, transfers that pin to scanout, and retains the previous pin until
  vblank.

See [desktop session limits](../../using/desktops.md) for the clients that exercise these outputs.

## Typed display lifetime foundation

This section describes how a Poulsback buffer object becomes a KMS framebuffer, how its first
show maps it into the display GTT, which writers a show waits for, and when a replaced image is
unmapped.

### Framebuffer creation

KMS framebuffers of this driver are made of `SCANOUT` buffer objects
([memory](memory.md#buffer-objects-and-per-file-address-spaces)): write-combined for the BO's
life, in the GENERAL or 2D class, at most 16 MiB.

`fb_create` sends every poulsback BO, and every overlay YUV format over gma500's own object, to
`poulsback_framebuffer`. It admits these and refuses the rest:

- a `SCANOUT` BO's X/ARGB8888;
- a CPU_WC BO's XRGB8888 (a Wayland EGL window's image a compositor scales on the overlay; the
  primary plane's check refuses a framebuffer whose BO is not `SCANOUT`, TEST_ONLY too);
- a CPU_WC BO's or a dumb buffer's overlay YUV ([overlay plane](overlay.md#overlay-plane)).

A BO therefore stands only under a typed framebuffer, which the typed paths and the cursor's copy
take, and never reaches gma500's `psb_gem_object` casts: no later step of a commit looks for one
under a legacy framebuffer. For that, each framebuffer is made of the very object whose checks it
passed: any thread can commit it by its ID as soon as it exists, and a second lookup of the
client's handle could by then name another object.

The ADDFB2 command is the layout:

- one LINEAR XRGB8888 or ARGB8888 plane at offset 0;
- a pitch that is a multiple of 64 and holds a row;
- `pitch × height` within the BO;
- unused planes zero;
- no flag but `DRM_MODE_FB_MODIFIERS`, whose modifiers must all be LINEAR.

These are host-checked in the `vm-layout` and `framebuffer` suites. That flag is how stock
modesetting adds a GBM front buffer, since the core reports `DRM_CAP_ADDFB2_MODIFIERS`.

### Mapping on first show

A typed framebuffer's first show maps its BO into its pipe's GTT window (`poulsback_display.c`).
The display's claim on the BO is a GEM reference plus a display pin count
(`poulsback_bo_display_pin`); a shown BO may still be mapped, exported or rendered to.

- Every page must be a lowmem page below 4 GiB other than the scratch page (gma500's
  `psb_gtt_mask_pte` stops the machine on a higher page).
- The image takes a free 256 KiB-aligned slot of the window, the size of its BO.
- The driver writes one GTT word per page, page address | 9 (valid, cached), in groups of up to
  16 under the GTT mutex and source-epoch gate. A posting read completes the words already stored
  ([HW-DISP-002](../../re/register.md#display-pipes-and-scanout)).
- The window maps at most eight images in its 32 MiB (four 1920x1080 ones). A show that finds no
  free slot or room unmaps one image no longer fetched and maps again, until it fits; a reclaimed
  image maps again at its next show.
    - The image it unmaps is a replaced one that passes the [retirement](#retirement) test, or one a
      failed commit mapped and never stored, never the one the plane's state names (a nonblocking
      flip's before its store).
    - With none left the show is refused with `ENOSPC` and its BO unpinned; a reclaim whose unmap
      fails holds the owner.
    - TEST_ONLY does not count room, which depends on the frame counter at commit time.
- A lost epoch can refuse a later group after earlier words were written: the partially mapped
  image and its pages remain in HOLD and are not installed as a shown image; the reservation is
  released.
- A refusal before any store unpins the BO.
- SGX VAs are never display GTT addresses.

### Writers a show waits for

Every show's plane state takes the BO's WRITE fences, unless the client gave an `IN_FENCE_FD`,
which replaces them (only kernel fences join it, by `drm_gem_plane_helper_prepare_fb`'s rule).

A typed framebuffer, whose planes all name one BO, takes them once as a single fence or a
`dma_fence_array` with its signalling enabled, never DRM's chain of one fence per plane: a chain
carries no link's error, and an array not enabled drops its children's errors, so a failed writer
of a multi-plane overlay image or of a BO with two writers would be shown.

- A blocking commit waits for them, and for every other plane's fence (a client's fence on a
  legacy framebuffer or a cursor), interruptibly before the swap.
- A page flip's commit work waits for them after the ioctl has returned, so X never blocks on
  rendering it flips to.
- The active GPU job has a 2 s watchdog, but dependencies can wait before execution and
  split-scene progress rearms the timeout ([execution](engine.md#p3-engine)).
- A writer that has already failed refuses the show, except a cursor's and one lost with the GPU
  (`-EIO`, [the loss](execution.md#the-loss)).
- A nonblocking flip also waits for a late writer without aborting for its failure.

These writer rules do not bypass the independent source, GTT, owner and store checks; they do not
guarantee that the image is shown.

### Retirement

The final DRM put of a mapped framebuffer queues its retirement on the display's workqueue
(unbound, high priority), which PCI remove drains.

- A buffer never shown is unmapped at once; one a show reclaimed is already unmapped.
- A replaced one is unmapped once the pipe's frame counter (24 bits, 16 on
  [Cedarview](#cedarview)), with the pipe enabled, is at least two past the count read right after
  the `DSPBASE` store that replaced it. The store latches at the next vblank and that frame is the
  last one read from the old buffer
  ([HW-DISP-004/-005](../../re/register.md#display-pipes-and-scanout)). Cedarview's count steps on the
  last visible line, just before the latch, so there, too, one step is too few and two are enough.
- Retirement is polled every 5 ms for up to 200 ms.

On a pipe that stops (DPMS off or a mode set's prepare), the window's lock is held across
gma500's pipe-off so that no retirement reads its frame counter
([HW-DISP-001](../../re/register.md#display-pipes-and-scanout)). When replaced images wait, the
stop's witness then reads `PIPECONF` once, and nothing else of that pipe:

- Where its state bit (30) was ever set on the running pipe (Oak Trail, `0xe0000000`), it must
  read clear.
- Where it never was (Poulsbo, `0x80000000` on the Dell and the LOOX), the witness is gma500's own
  waits plus one frame of the scanned timing (the old state's adjusted mode: the panel's, under
  the panel fitter).
- `ENABLE` must read clear in both.

A witnessed stop retires the images it replaced without the frame counter. A failed one holds the
owner (`pipe N not stopped` in dmesg) and keeps them mapped.

Unmapping writes the scratch page's word through the same grouped, epoch-gated GTT path. Only
after every store succeeds do the slot, display pin and GEM reference go; a refused unmap can be
partial and retains the image. A retirement that fails keeps the image mapped and its owner for
the boot (`framebuffer kept mapped` in dmesg).

From its queueing to its end a retirement holds a display user, so system sleep's prepare waits
for it.

## Static source and cache custody

This section describes the per-pipe owner that shows typed framebuffers: how it is created, how
it stores an image, what happens to it at X's death, lastclose, system sleep or a legacy change,
how page flips complete, and the debugfs files that show its state.

### Creating the owner

One owner per pipe (`poulsback_display_psb_source.c`) shows typed framebuffers. The first typed
show on a pipe creates it, under every modeset lock; a pipe without a console gets a
[late owner](#late-pipes). The owner records:

- the legacy framebuffer on the plane (gma500's own, XRGB8888 or its 16 bpp console's RGB565, at
  position 0 on an active pipe; the atomic check refuses a pipe that is off, `EINVAL`, before any
  register is read);
- its mode and pitch;
- a 32 MiB window of the non-stolen GTT from `psb_gtt_allocate_resource`;
- a power reference;
- the plane's seven words read once, `PIPECONF` last: `PGETBL_CTL`, `DSPCNTR`, `DSPBASE`,
  `DSPSTRIDE`, `DSPSIZE`, `PIPESRC`, `PIPECONF`.

The words must show the plane enabled on its pipe in the legacy framebuffer's format (32 bpp
without alpha, or 16 bpp 5:6:5 for RGB565), at its GTT offset, pitch and mode. Then the owner takes a
reference and a gma500 display pin (`psb_gem_display_pin`) on the legacy framebuffer. Every
refusal before that leaves nothing.

A first show in a mode set reads only `PGETBL_CTL` and `PIPECONF`. The mode set programs the plane,
so the owner records the console's words as gma500's legacy mode set writes them: its format, its
pitch and its GTT offset. On Oak Trail its `LINOFF` was not read, so the mode set's typed base
writes it 0 (`poulsback_display_psb_mode_base`).

The hardware can hold another plane than the state's legacy one. For example, X's vesa fallback can
start before this module binds; at its exit it restores the VGA BIOS's text mode under fbdev's
state.

`poulsback_display_psb_plane_audit` runs when a client becomes DRM master and at lastclose
before fbdev's restore:

- It compares the plane of each running pipe without an owner with the same rule, the state's pan
  included (in Poulsbo's `DSPBASE`, in Oak Trail's `LINOFF`), and marks a pipe that no longer shows
  its legacy framebuffer. The kernel log names it with the plane's words
  (`pipe N plane not the driver's`).
- A CRTC whose last commit has not written its registers yet (the previous master's nonblocking flip
  or mode set) is skipped.
- The audit takes every modeset lock and reads registers at each open of the primary node that makes
  its opener master, short probes (udev, `drm_info`) included; it waits behind a blocking commit
  there.

`atomic_check` reads only that mark, so a `TEST_ONLY` commit touches no hardware. On a marked pipe:

- Any commit with its primary plane (fbdev's restore, X's first typed show, another client's legacy
  framebuffer) becomes a full mode set. So does DPMS on after a DPMS off that kept the mark.
- Only a mode set that succeeded clears the mark. Until then a commit without `ALLOW_MODESET` (a legacy
  flip) gets `-EINVAL`.

So the first typed show does not fail with `-ESTALE` for that reason.

A mode set of a pipe the driver stopped (DPMS on, a new mode or an enable from an off state)
reads `PIPECONF` first (`poulsback_display_psb_pipe_running`). A pipe that something else lit
meanwhile counts as on, so the mode set's prepare stops it, `VGACNTRL` included, before its DPLL,
pipe and plane are written (`pipe N runs where the driver stopped it`). On Oak Trail the line also
shows at a cold boot over efifb, whose pipe gma500 found running.

A pipe found running while the state has it on is not checked between audits, and a suspended device
is never read. A known limit: a pipe stopped by something outside the driver while the state has it
on is not marked, so fbdev's restore on it stays a no-op (a dark console) until the next mode set.

A typed image keeps the legacy mode and takes the visible row aligned to the 2D core's 128 bytes,
or the legacy pitch where that holds a 32-bit row (never a 16 bpp console's own row). Coverage of
a mode by the legacy framebuffer counts its own bytes a pixel (2 or 4).

### The store

The store runs in the commit tail with the owner's lock, under `drm_dev_enter` and the SGX
source's admission with its epoch unchanged.

1. `wmb()` pushes out CPU writes through WC mappings.
2. `DSPSTRIDE` is stored first when the pitch differs.
3. Then `DSPBASE`, the image's slot offset (restoring the legacy framebuffer: its original words),
   as gma500's `gma_pipe_set_base` and EMGD's Poulsbo plane programming order them. Posted reads
   check both.
4. The pipe's position is read next (`PIPECONF` first): its frame count dates the store for the
   replaced image's retirement.

A typed image shows at 32 bpp without alpha (ARGB8888 as opaque RGB).

- Over a 32 bpp legacy framebuffer a switch does not write `DSPCNTR`. Turning the plane on
  ([late pipes](#late-pipes)) or [rotating it](#plane-rotation) does.
- Over a 16 bpp one the switch changes `DSPCNTR`'s pixel format with it: the live word read, its
  format bits replaced (every other bit, the turn's included, kept), written after `DSPSTRIDE`
  and before `DSPBASE` and read back. The typed show stores 32 bpp, the console's return (on a
  running pipe, also before a CRTC disable) its 16 bpp, and a typed flip none.

Inferred: on Poulsbo and Oak Trail `DSPCNTR` and `DSPSTRIDE` written to an enabled plane latch with
the base write at the next vblank, as on i915's gen3-class planes (Linux 6.1 `i9xx_plane.c`);
gma500's `pipe_set_base` writes stride, control and base in that order. Observed on Poulsbo are the
base's own latch (HW-DISP-005) and the plane's enable bit (HW-DISP-006).

gma500's typed mode set writes the 32 bpp format itself, and the next pipe-on after a return on a
stopped pipe is gma500's legacy base change, which writes the console's.

Store results:

- A store with an unknown outcome, such as a mismatched readback or refused admission, holds the
  owner for the boot: `pipe N display store failed` in dmesg. Later typed commits, finish, power
  management and unload are refused.
- A pipe found off is different: see [off pipes](#off-pipes-dpms-and-backlight).
- A held owner's pipe takes no store: a mode set whose stop no witness confirmed writes none of
  the new image's plane registers, the shown image stays and the out-fence reports `-EIO`.
- A replaced image stays mapped and may be shown again before it retires.

### X's death, lastclose, sleep and legacy changes

**X killed.** Without X's own restore, the shown typed framebuffer's last file reference goes at
X's close: `drm_fb_release` removes it, and `atomic_remove_fb`'s first try takes the primary
plane off it with the CRTC left on.

The atomic check gives the plane the owner's legacy framebuffer and CRTC back
(`poulsback_display_psb_legacy_back`), so the commit is the blocking return above, after the
core's wait for the last flip: the same `DSPSTRIDE` and `DSPBASE` stores, the pipe running, no
mode set.

- RMFB of the shown front and a SETPLANE with no framebuffer do the same.
- So does an atomic TEST_ONLY commit with no framebuffer on that plane; a nonblocking one runs in
  the caller.
- A legacy framebuffer's removal is unchanged (the second try turns the CRTC off).

**Finish at lastclose.** After fbdev's mode is restored, each pipe's owner finishes when it is
idle: the legacy framebuffer back on the plane, no flip pending and nothing mapped.

- A framebuffer that X removed just before its close may still be retiring, so the finish polls
  up to 250 ms per pipe.
- The window returns to gma500's allocator (its words already hold the scratch page), and the
  legacy pin and reference, the power and module references and the owner go.
- Nothing writes a register or a GTT word.
- dmesg gets `pipe N display finished` or, when anything is not idle,
  `pipe N display kept (error)`: a kept owner holds its module reference, so `rmmod` stays
  refused.

At removal, and when a load fails after fbdev's setup, the polling ends, a running HDMI hotplug
finishes, and every CRTC goes off (the atomic shutdown); the panel stays dark until the next
load's modeset. The display debugfs file reads the owners under every modeset lock, as the finish
frees them.

**fbdev without a console.** fbdev makes its framebuffer at the first connected output, at the load
or at a later hotplug, and never with `drm_kms_helper.fbdev_emulation=0`. The unload (`rmmod`,
reboot, power-off) releases what was made, which may be no framebuffer at all. A failed fbdev setup
releases its own parts and does not fail the load: dmesg gets `no fbdev console (error)`, and
display clients work as usual.

From [Linux 6.6](../../development/building.md#kernel-series) on, the console is a DRM client of the
module's own (`psb_fbdev_setup`), and its restore callback runs the audit, fbdev's restore and the
finish at lastclose. That finish is needed without a console too, so a load without the client
fails. A console that cannot be made still does not fail the load: dmesg gets
`Failed to setup gma500 fbdev emulation`, and the next hotplug tries once more. SysRq+V shows the
console while a client may still show its images, and finishes nothing. In 7.3 it does so through
the same callback.

**Owners across system sleep.** System sleep finishes no owner; it parks each idle one in
prepare: the legacy framebuffer on the plane (X's LeaveVT and fbcon's restore during the suspend
console switch), no typed image shown, not held.

- It keeps its window, mapped images, pins and references.
- The window's GTT words are in the sleep snapshot, replayed before the display registers return
  (DSPBASE the legacy framebuffer), and pinned pages stay in RAM.
- The pipe's frame counter restarts at resume, so a retirement dated before the sleep unmaps at
  once or within two frames; the shown image is never unmapped.
- X's EnterVT after resume shows its front through the normal store.

A published nonstolen legacy GEM binding parks the same way when no plane fetches it: its pages
stay pinned and its GTT words are snapshot and replayed. The cursor plane never fetches
one, as each cursor image is copied into stolen cursor memory.

Every binding holds one display user from its publication to its removal
(`display users U bindings B owners O` in the display debugfs file, this reader excluded).

**Finish before a legacy change.** With a legacy framebuffer on the plane (the console, or another
one a gma500 flip put there), a blocking legacy commit that changes the owner's recorded
framebuffer or mode, pans, or turns the CRTC off first runs the same finish under the modeset
locks; dmesg gets `pipe N display finished before a legacy change`.

- Anything not idle, a held owner included, returns `-EBUSY` with nothing changed. A
  [late pipe's](#late-pipes) owner lets the change pass unless it is held.
- fbdev's restore of the recorded framebuffer and mode is not a change and passes.
- A display server that sleeps on another terminal keeps its framebuffers, and so its images mapped,
  while the plane shows the console. The owner is then not idle: another program that shows a legacy
  (dumb) framebuffer or sets another mode with one gets `-EBUSY` until the server drops them or
  ends. X keeps its own if every lit CRTC ran in the console's mode over the console's own
  framebuffer, and drops them otherwise, when it leaves the terminal
  ([console handover](../xorg.md#console-framebuffer-handover)).
- A typed image in this legacy/DDX sequence leaves before the mode change; the next typed
  `set_config` creates a fresh owner over the new mode.

Atomic typed mode sets have the separate paths above.

### Page flips

A flip between two typed framebuffers is the same store, prepared before the atomic commit's state
swap and stored by its tail, under every modeset lock.

- A flip between a typed framebuffer and the console's of the same format passes the check, but
  runs as a blocking switch, not as a flip. The core refuses one of another format (`EINVAL`).
- A flip between a typed framebuffer and any other legacy one is
  [refused](#refused-transitions) (`EOPNOTSUPP`), as by `SetCrtc`, while the pipe's owner has a
  console.
- A flip to the buffer already shown, turned as it is, stores nothing: its event and its commit's
  cleanup come at the next vblank, as DRM asks of a commit that keeps the plane's buffer
  (`drm_crtc_state.event`; an atomic client re-committing its buffer).
- A flip to the buffer already shown under another rotation is refused (`EINVAL`).

**Vblank count.** gma500's vblank counter counts vblank starts: the raw frame counter plus one
from the start of line `vblank_start - 1` of one `FRAMEPIXEL` read
(`poulsback_display_vblank.h`), so the vblank interrupt and every other reader see one count. On Tunnel
Creek's pipe B the count goes on only past the pixel at which that counter waits for the vblank
(HW-TNC-012).

**The flip event.** The flip event is DRM's, for the count read right after the store and armed
after the tail (`drm_crtc_arm_vblank_event`).

- It comes at the first vblank whose count passes that count, which is never before the store has
  latched and at most one frame after (`tests/kernel/test_display_vblank.c`). Cedarview's count
  steps on the last visible line, before the latch; there the wait in DRM's timestamp query
  ([Cedarview](#watermarks-vblank-and-power)) keeps the event until that line has ended
  (`tests/kernel/test_sleep_vblank.c`).
- When that vblank already came while the tail ran on (another pipe's mode set, an overlay load's
  wait in the same commit), the event goes out at the arm with the count reached, and the release
  is queued.
- DRM also sends it when the CRTC turns off.

**Release.** The flip holds a vblank reference and the replaced framebuffer's reference until that
count has come.

1. The vblank interrupt then queues a work item on the display's workqueue that drops them.
2. The last release of a commit (one per pipe the commit flips) finishes its cleanup.

PCI remove drains that queue after the atomic shutdown (a release still waiting on a pipe that
is now off runs at once). Until then another flip returns `EBUSY`.

**Blocking commits with an event.** A blocking typed commit with a client's event
(`PAGE_FLIP_EVENT`, or an `OUT_FENCE_PTR` fence, which signals when the event is sent) completes
the same way: the caller returns after the store, and the event, the fence, the replaced
framebuffer's reference and the commit's cleanup come with that vblank.

The event `setup_commit` makes for a commit without one (X's `SetCrtc`, fbdev) is sent at the
tail's end, as with the legacy entries.

**gma500's own flips.** gma500's own flip of its legacy (dumb) framebuffers takes the same path
after its `set_base` store: the pending rule, the refusal of an off pipe, DRM's event armed after
the store, and the replaced buffer's pin and reference kept until that vblank.

### The display debugfs file

`dri/N/poulsback_display` (debugfs, read-only) prints per pipe:

- `PIPECONF`, `DSPCNTR`, `DSPSTRIDE`, `PIPESRC`, `DSPBASE`;
- the cursor's `CURCNTR`, `CURBASE` and `CURPOS`;
- a `cursor fnv` hash of the cursor memory's 64x64 words while `CURCNTR` has a mode and `CURBASE`
  is that memory's own address (0 otherwise);
- an FNV-1a hash of the 256 palette words with how many are the identity ramp;
- for the panel pipe (B on Poulsbo, A on Oak Trail) `BLC_PWM_CTL`, `PFIT_CONTROL`, `PP_CONTROL`,
  `PP_STATUS`, `PFIT_PGM_RATIOS`, `PFIT_AUTO_RATIOS`, `LVDS`, the pipe's `BCLRPAT` and its
  `HTOTAL`, `HBLANK` and `HSYNC` ([panel scaling](#panel-scaling));
- the frame counter;
- for the typed buffer on the plane, its GTT offset, size and how many of its GTT words equal page
  address | 9 (every word is read).

For a disabled pipe only `PIPECONF` is read and the rest print as zero: reading a disabled pipe's
frame counter or plane registers hangs the machine
([HW-DISP-001](../../re/register.md#display-pipes-and-scanout)), and `psb_pipe_position` refuses
such a pipe for every caller.

**FIFO lines.** With a pipe on, four `fifo` lines print the display FIFO split and watermarks as
they are:

- `DSPARB`, `DSPFW1`-`DSPFW6` and `DSPCHICKENBIT` (gma500's `psb_intel_reg.h`, saved and restored
  on Poulsbo and Oak Trail; Cedarview's last three at their own addresses). At the end of
  `gma_crtc_dpms`, Poulsbo's `update_wm` (`poulsback_display_psb_fifo`) writes `0x1D9C` to `DSPARB` ([HW-OVL-007](../../re/register.md#display-overlay)). On Oak Trail
  `oaktrail_crtc_dpms` writes the split and watermarks. Tunnel Creek gets words of its own
  ([HW-TNC-007](../../hardware/platforms.md#hw-tnc-007)).
- Then Poulsbo's 945-class arbitration words:

    | Register | Offset |
    | --- | --- |
    | `FW_BLC1` | `0x20D8` |
    | `FW_BLC2` | `0x20DC` |
    | `FW_BLC3` | `0x20EC` |
    | `FW_BLC_SELF` | `0x20E0` |
    | `MI_ARB_STATE` | `0x20E4` |
    | `G_DEBUG` | `0x20FC` |

    Of these the driver writes only `G_DEBUG` bit 11 on Poulsbo, with the split, as EMGD's mode set
    does, and again in `psb_restore_display_registers` on resume (`poulsback_display_psb_priority`),
    and clears it in `psb_driver_unload` when it found it clear
    (`poulsback_display_psb_priority_fini`; EMGD leaves it set); the watermarks hold the firmware's
    values, equal to EMGD's B-Spec ones.

The `DSPFW` words are the newer layout and read zero on the Dell and LOOX. With both pipes off it
prints `fifo pipes off` and reads none.

The last two lines are counts. `framebuffers` has those created, destroyed, queued for retirement,
freed and held for the boot, so a test can see one that was never freed. `display` has the display's
current users (this read not counted), GEM bindings and owners.

**Underrun status.** `poulsback_display` also prints each enabled pipe's `PIPExSTAT`.

- For a pipe whose owner is not held, it clears bit 31 (FIFO underrun) by writing 1 to it,
  keeping the enables and touching no other status bit, under the interrupt code's lock.
- A held owner's pipe retains the status bit.
- The interrupt code's write-backs leave that bit alone (it raises no interrupt).
- On an unheld pipe a set bit records an underrun since the last clearing read or pipe enable; on
  a held pipe it may predate the last read.
- On every chip the DPMS on of a stopped pipe clears it (`gma_crtc_dpms` on Poulsbo,
  `oaktrail_crtc_dpms` under the same lock on Oak Trail and Tunnel Creek).

On Oak Trail and Tunnel Creek the file also prints `DSPSIZE`, `DSPLINOFF` and whether the plane is
turned (`rotate180`).

### Pipe timing files

Two more read-only files time the pipes.

`dri/N/poulsback_position` prints, per enabled pipe, one position with its ktime:

- the frame and pixel counters of one `PIPExFRAMEPIXEL` read;
- the scanline register (EMGD's `PIPEx_SCANLINE_COUNT`, `PIPExCONF` − 8) read right after it;
- the raw timing registers.

`dri/N/poulsback_flips` prints the last 64 timing records, oldest first, with sequence numbers. They
are kept only while the `display` debug category (`0x10`) is set
([debug parameter](diagnostics.md#the-debug-parameter)).

- A `store` record dates a successful typed base switch or legacy page-flip store.
- A `vblank` record dates the vblank interrupt, after `drm_handle_vblank`, under
  `dev->event_lock`.
- Both contain the pipe, ktime, scanline, raw frame count and pixel count.

There is no separate completion record: the DRM event and the
[flip rule above](#static-source-and-cache-custody) determine completion.

### Scanout readback (debugging)

`dri/N/poulsback_scanout_a` and `dri/N/poulsback_scanout_b` (mode 0400) return what the pipe's
primary plane scans out, taken once at open.

Never read the GTT aperture (BAR 2) from user space for this: a user `mmap` of it with `O_SYNC`,
reading the scanned rows, hung the LOOX and the Q550.

The file starts with one text line, for example:

```text
pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=5120 base=0x00008000 source=console frame_before=4660 frame_after=4661 base_after=0x00008000 same_fb=1 bytes=4096000 note=ok
```

- `format` is `DSPCNTR`'s pixel format bits and `bpp` their packed size (8, 16 or 32).
  `width` and `height` come from `PIPESRC`, `stride` from `DSPSTRIDE` and `base` from `DSPBASE`
  (`DSPSURF` on Oak Trail).
- `frame_before` and `frame_after` are the pipe's frame counter around the copy. A large copy
  spans several frames, so they differ on most reads whether the image changed or not.
- `base_after` is `DSPBASE` (`DSPSURF`) read after the copy (0 if the pipe stopped).
- `same_fb` is 1 when no commit changed the plane's framebuffer during the copy (each CRTC
  counts those swaps, so a flip away and back counts too). With 0, a commit flipped it away
  during the copy, and its client may have drawn into it after the flip's
  event, so the rows may mix two frames: a reader that compares pixels reads again.
- Both `base_after` and `same_fb` are 0 when nothing was copied.
- `bytes` rows follow the line: `height` rows of `width * bpp / 8` bytes, the stride removed, in
  memory order (a turned plane's rows are not turned back).
- `source`:
    - `typed`: an owner's shown image, read from its pages through the kernel's mapping
      (`poulsback_bo_read`).
    - `console`: a gma500 legacy framebuffer in stolen memory (fbdev's), read through gma500's
      mapping of stolen memory, the one fbdev's `screen_base` uses.
    - `none`.
- `note` is `ok` when rows follow. Otherwise the file is the header alone, with one of these:

    - `power-off` (the display island is off);
    - `error<errno>` (the SGX source's admission or the modeset locks);
    - `pipe-off`, `format`, `no-framebuffer`;
    - `not-shown` (a typed framebuffer its owner does not show);
    - `not-stolen` (a legacy framebuffer in GEM pages, or one that is not gma500's);
    - `layout` (`PIPESRC`, the stride, the pixel size or the object's size does not fit the
      framebuffer);
    - `too-large` (rows over 16 MiB);
    - `nomem` or `read<errno>`.

How the copy stays safe:

- The open checks everything under every modeset lock and the owner's window lock, and takes a
  framebuffer reference.
- It then drops every lock and copies, yielding between rows, so a live compositor's commits and
  flips wait for none of it.
- The reference keeps the framebuffer's GEM object: a poulsback BO's pages are freed only with
  the BO, and gma500's stolen range only with its object, inside a stolen mapping that lives with
  the device.
- A typed image that retires meanwhile only leaves the GTT window, which the copy never reads.
- The frame count after the copy is read under every modeset lock again, so no pipe stops while
  it is read.
- Registers are read only between `gma_power_begin` and `gma_power_end` and inside the SGX
  source's admission (only `PIPECONF` of a disabled pipe), and the rows' buffer is allocated
  before the copy.

### Plane rotation

Pipe A's primary plane on Oak Trail has the standard `rotation` property with `rotate-0` and
`rotate-180`; Poulsbo's planes and pipe B have none (EMGD's Poulsbo path never sets the bit), nor
have Tunnel Creek's. The
atomic check admits 180 degrees only for a typed framebuffer.

- A store that turns the plane writes `DSPLINOFF` at the last visible pixel, `DSPSURF` at the
  image and `DSPCNTR` bit 15, in the order the vendor's Oak Trail plane path writes them, each
  read back.
- A flip of the same stride stores `DSPSURF` only, so the turn persists.
- A commit back to the legacy framebuffer (X's death, RMFB) sets the rotation to 0 and turns the
  plane back first, and a new stride moves the offset.
- The console's restore sets every plane to 0 (`drm_client_modeset.c`), so the console, a VT
  switch and the unload never see a turned plane.

The plane honours the bit on the Q550/C
([HW-GMA600-009](../../re/register.md#gma-600-reference-fujitsu-q550c)).

## Firmware and display handoff

This section covers when the firmware's console gives way, the panel power sequencer, the
backlight choice, what the driver reads at load on Oak Trail, the panel description, firmware's
GTT and stolen memory, and what resume checks.

### The firmware's console at load

The firmware's framebuffer (efifb, vesafb or simpledrm) and vgacon stay until the load's checks
pass: the chip setup and its VBT, the GTT and stolen memory, and the SGX core's identity. A
refusal before then keeps their console, so a board the driver refuses still shows its boot
messages and an initramfs passphrase prompt. Nothing before the takeover writes a display pipe or
plane.

The GTT's own takeover points every entry at the scratch page and then maps stolen memory
again from entry 0, and an unwind restores the GTT control words. A table that the driver owns on
Tunnel Creek has no stolen memory to map, and when its root does not stick the words and the table stay
([HW-TNC-005](../../hardware/platforms.md#hw-tnc-005)). An unwind before the takeover
keeps the scratch page for the boot, since the firmware's console may still write through entries
that name it.

Two cases still leave no console:

- a failure of the stolen-memory setup itself (between the two, the firmware's plane reads the
  scratch page);
- any failure after the takeover (the interrupt, the mode setting or the DRM registration).

The firmware's image survives only where the firmware mapped stolen memory from entry 0.

### Panel power sequencer

The LVDS panel's power sequencer keeps the firmware's delays (`PP_ON`, `PP_OFF`, `PP_CYCLE`; the
driver writes the saved ones back at resume), and the driver polls `PP_STATUS` after each
`PP_CONTROL` change, on every chip.

- On Poulsbo a backlight-on delay that the firmware left at 0 becomes 250 ms at load: with none the
  backlight lights with the panel's power, and a panel that starts white flashes at each power on.
- The longest sequence in the known VBTs is about 3 s (power-cycle field 0x1e on the LOOX U/C50N).
- A sequencer that has not settled after at least 5 s of 1 ms sleeps is logged and the call
  returns, so a stuck panel cannot spin a CPU. On Oak Trail an LVDS power-on that times out
  leaves the panel recorded off with its backlight off; a power-off records off either way.

EMGD instead zeroes the delays and times the sequence itself.

### Backlight

The panel backlight follows the kernel's choice (`acpi_video_get_backlight_type`):

- the chip's PWM backlight when native;
- otherwise ACPI video, which the driver asks to register once its own is skipped.

When ACPI video owns the backlight but registered no firmware device, and the GPU's ACPI node has
an internal panel (`_ADR` display type 4) with `_BCL` and `_BCM`, the driver registers
`poulsback-acpi` (type firmware) over that panel's `_BCM`, `_BQC` and ACPI video's reading of
`_BCL`. The Q550/C needs it: its `_DOD` never lists the panel
([HW-GMA600-005](../../re/register.md#gma-600-reference-fujitsu-q550c)).

So `/sys/class/backlight` holds one entry for the panel: `psb-bl` (Poulsbo) or `oaktrail-bl`
(Oak Trail) when native, `acpi_video0` under ACPI video, or `poulsback-acpi`. On Tunnel Creek the driver registers
none. A desktop picks
whichever is there, and a second interface for the same panel does not exist to disagree with
it.

When firmware changes the level through ASLE (a brightness hotkey handled in the BIOS), the
driver sets it and then updates the class device, so its `brightness` and the desktop's
display follow (`BACKLIGHT_UPDATE_HOTKEY`).

A failed backlight init does not fail the load; the log says `no backlight device (N)` and no
backlight device is registered.

- When the hardware setup failed (on Poulsbo, a VBT without LVDS backlight data: no backlight block,
  no entry in it for the panel's type or a PWM frequency of 0), the panel keeps the firmware's level:
  level requests (ASLE, the connector's backlight property) write nothing, and on Poulsbo the lid
  switch no longer blanks the panel (its polling starts with the backlight).
- When only the device registration failed, the driver still sets the level.

### Oak Trail power islands

On Oak Trail the driver reads the PUnit's island ports at load, over the host bridge's message
port as the vendor stack does:

- APM (graphics and video islands) at PUnit offset `0x7a`;
- OSPM (display island) at `0x78`.

The decoder uses MSVDX and manages the required video power while active; island state is not
fixed for the entire loaded lifetime. The SGX engine also has an idle power-down path. Power
transitions, their checks and HOLD behavior are described in [execution](engine.md#p3-engine)
and [video](../video/va-driver.md#hardware-decode-path).

### Panel description and mode

Physical display setup uses gma500's OpRegion/VBT parsing and KMS mode selection.

- A firmware update file is not the active panel description.
- Firmware can modify panel selection, detailed timings and checksums during POST.
- Keep the raw update data, runtime VBT and cached connector EDID as separate inputs.
- Do not replace the selected mode with a timing from an offline ROM template.
- The panel that the VBT or the GCT names needs an entry of its own there, whole in the VBT's block of
  panels or among as many as a GCT of revision 0x10 says it has. Otherwise that table has no mode for
  it: what lies behind is another table's.

A panel with no EDID, VBT or GCT mode (as a Tunnel Creek board can have) gets one only when the kernel
command line names an EDID file; there is no driver option for it: `video=LVDS-1:e` forces the connector on, so `drm_get_edid` skips the DDC presence
probe, and `drm.edid_firmware=LVDS-1:edid/<panel>.bin` returns the blob from `/lib/firmware/edid/`
before any bus read (`CONFIG_DRM_LOAD_EDID_FIRMWARE`, enabled in the kernel configuration). The
LVDS setup takes the blob's preferred detailed timing as the panel's fixed mode, at the clock the
PLL reaches (HW-GMA600-010). When the module loads from the initramfs, the blob must be there too.
On Tunnel Creek the LVDS EDID is read only on the LPC GPIO bus (HW-TNC-002), so the loader's blob
is used only when that bus exists (the LPC bridge's GPIO base is set).

### GTT and stolen memory

Firmware's display GTT and stolen-memory setup do not establish an SGX address space. The
[typed display](#typed-display-lifetime-foundation) and
[SGX owners](memory.md#physical-source-transaction-boundary) still require their own mappings,
source epoch, cache transitions and independent release conditions. A matching numeric offset in
PCI configuration, display registers or SGX registers does not identify the same resource.

Display GTT initialization installs a scratch PTE for every active aperture page.

- The aperture entry count must fit the mapped table capacity and the stored count types before
  mapping or PTE writes.
- Extra mapped capacity is left untouched.
- Stores and the final posted-write read share the GTT mutex; GEM then populates its
  stolen-memory prefix.
- Where the GTT's PCI BAR is not set, the table's address is the physical base decoded from
  `PGETBL_CTL`, without its enable flags.

### Resume checks

Sleep saves every display GTT entry. Resume compares the hardware with the retained mapping, then
puts the entries back:

1. The BARs, the stolen-memory base and the aperture, table and stolen sizes must be the retained
   ones. On Oak Trail a stolen base that reads 0 is written back first.
2. A nonzero `PGETBL_CTL` root that is not the driver's is refused. Otherwise the driver's own root
   with the enable bit is written where it is missing (on Oak Trail always) and read back. On Oak
   Trail the graphics control word is checked and restored too.
3. All saved GTT entries are written, stolen memory's and pinned buffers' included, and each is read
   back and compared.

An error at any step stops the resume before the display restore and the interrupt stage, and the
GPU stays [held](../../reference/glossary.md#hold) until reboot.

These CPU checks do not authenticate the earlier firmware root or prove display-fetch
quiescence, SGX retirement or safe active-display reuse.

## Display identity

This section states what the driver's name and boot message do and do not claim.

The module and DRM/PCI driver name are `poulsback`. Successful registration prints the detected
chip with a project label such as `Poulsbo (poulsback)`, which claims nothing about acceleration.
PCI names from tools such as `lspci` come from their device database.
