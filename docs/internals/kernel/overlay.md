# Kernel overlay plane

The overlay engine shows a video image in a window over the primary plane, scaling it on the way.
The kernel module exposes it to clients as one KMS overlay plane; Xv and the VA decoder use it.

This page describes what the plane accepts, how its register image is built, how its buffers are
mapped and retired, the Oak Trail island power cycle that resets it, and how a failed load is
held.

The primary and cursor planes are in [display](display.md).

## Overlay plane

This section is the whole overlay contract. Its subsections follow the life of an image: what
the plane takes, when a commit waits for the engine, how a buffer is mapped, shown and released,
and what happens when the engine stops responding.

Two registers recur below:

- **OVADD**: a write to it makes the engine load the overlay's register page.
- **DOVSTA**: reports whether the engine has loaded that page, and in bits 21:20 its buffer.

### Formats

Every chip has one `DRM_PLANE_TYPE_OVERLAY` plane named `overlay`
whose `possible_crtcs` names every CRTC (`poulsback_overlay.c`, HW-OVL-001..005,
[HW-TNC-016](../../hardware/platforms.md#hw-tnc-016)).

- Formats: NV12, YUYV, UYVY, YUV420 (I420) and YVU420 (YV12), LINEAR only.
- Scaling: any upscale, and a downscale below 4.0 per axis.
- Source: at least 4x4, for YUV at most 1920x1088. Its origin and size are rounded down to even
  pixels.
- Destination, after clipping to the mode: even origin and size, at least 2x2. An odd edge is
  refused, not rounded.
- Dot clock: below 340 MHz ([overlay image](../../hardware/display.md#overlay-image)).

The plane also lists XRGB8888, on Poulsbo and Oak Trail but not on Tunnel Creek:

- Its words follow EMGD's Poulsbo code (whose admission list is YUV only) and EMGD 1.13's Tunnel
  Creek code (HW-OVL-003); the Oak Trail words are this project's measurement (HW-OVL-006).
- The converter is bypassed and the colour words are neutral whatever the controls; there are no
  phases.
- The source is at most 960x1080, with three line buffers up to 640 wide on Poulsbo; Oak Trail
  always uses two.
- On Oak Trail the panel's pipe A refuses it while pipe B is active (a quiet `-EINVAL` and a
  debug line): beside pipe B, under the two-pipe FIFO split, the panel latched FIFO underruns
  (with NV12 too) and no RGB picture there has been seen (HW-OVL-006).

    Pipe B takes it, and NV12 on pipe A beside pipe B is unchanged. Pipe B is read under its lock,
    not added to the commit.

    An image already shown on pipe A stays when pipe B lights, until the next overlay commit, which
    is refused; a single commit that lights pipe B and shows XRGB8888 on pipe A fails whole.

- Not measured: 1:1 and downscaled XRGB8888 on Oak Trail's HDMI pipe B
  ([what was](../../hardware/display.md#overlay-colour-and-keying)).
- Its source is a typed XRGB8888 framebuffer:
    - a `SCANOUT` buffer object as for the primary, or
    - a page-backed CPU_WC one under the same layout rules as a `SCANOUT` one (offset 0, a pitch
      that is a multiple of 64 and holds the row, every row in the BO; the plane's check adds a
      pitch of at most 8192 and the 960x1080 source bound), such as a Wayland EGL window's image
      that a compositor scales to the mode (a game's fullscreen buffer stretched by `wp_viewport`).
      The primary refuses the CPU_WC one, so only this plane shows it.

### A primary plane's scaled image

The code and the modeset tests call this case the scaled primary.

wlroots 0.19 and later (labwc 0.19+, sway 1.11+) and mutter 46 and later scan a fullscreen
client's buffer out on the primary plane only, with the buffer's size as the source and the whole
pipe as the destination: a game that renders 640x480 and asks `wp_viewport` to stretch it. Weston
16 tries the primary plane first as well. Older ones never ask and composite such a game (wlroots
0.17 and 0.18 test only a mode-sized, uncropped buffer).

The primary plane cannot scale, so on Poulsbo the overlay shows such an image and the primary plane
goes off behind it:

- **The state.** A primary plane state is *borrowed* when it shows a typed XRGB8888 framebuffer
  whose source size differs from its destination
  (`poulsback_display_psb_borrowed`).

    The primary's check then takes any upscale and a downscale below 4.0 over the whole pipe, and
    admits it only in place of a typed image the pipe's owner shows or of another borrowed image, on
    a pipe that runs on in its mode. A borrowed state in a mode set, an `ACTIVE` change, over the
    console or on a panel-fitted mode (the overlay's window does not follow the fitter) is refused
    (`EOPNOTSUPP`).

- **The overlay's state.** The overlay's check gives the overlay plane the primary's framebuffer,
  CRTC and rectangles with the key off, marked borrowed, and keeps it so through commits that leave
  that primary out. The overlay's own limits apply (the RGB source at most 960x1080, the dot
  clock).

    These are refused (`EINVAL`, `TEST_ONLY` too):

    - a second borrowed primary;
    - one while the overlay shows a client's frame;
    - a client's own state on the overlay while it shows a borrowed image.

    So is any borrowed primary when the overlay plane failed its setup: the compositor then scales
    the image itself.

    A client turning the overlay off changes nothing. `GETPLANE` shows the image on both planes.

- **The hardware.** The primary plane goes off with gma500's sequence for a plane without a
  framebuffer (`DSPCNTR` bit 31 cleared, `DSPBASE` written again,
  [HW-DISP-006](../../re/register.md#display-pipes-and-scanout)), and the overlay loads the image as
  any XRGB8888 one. The primary plane's store comes after the overlay's commit, so the image is on
  screen above the plane before the plane goes off; if the overlay's show fails, the primary plane
  stays lit with what it showed.

    The game's flips are overlay flips: their commits run as page flips, store nothing on the
    primary plane and send their event once the overlay's load passed its vblank, under a vblank
    reference that brings the count and time up to that vblank.

    When the image leaves (the compositor's front again, the console's return, the CRTC's disable)
    the primary plane comes on with the new image through the light store, and on a pipe that runs
    on the overlay goes off only after that store, so no frame shows the bare pipe; in a mode set it
    goes off before the pipes.

    While the image shows, the plane counts as not shown (`gma_crtc_plane_shown`), so no DPMS or
    mode-set path lights it on a stale base.

- **Elsewhere.** Oak Trail borrows no primary (its overlay's XRGB8888 is a client's own plane
  state), nor does Tunnel Creek, whose overlay takes no RGB: there a scaled primary is refused, and the compositor composites. A COLORKEY
  a client set before is not kept: the borrowed state turns the key off.

The debugfs file's first line ends in `borrowed 1` while a primary's image is on the overlay;
the display debugfs file shows `DSPCNTR` bit 31 clear on its pipe.

### Plane properties

| Property | Values | Notes |
| --- | --- | --- |
| `COLORKEY` | bit 24 enables the destination key, bits 23..0 the primary pixel value it matches, in the format of the primary below ([colour key](#colour-key)) | off, the overlay covers its whole window |
| `BRIGHTNESS` | signed, -128..127 | raw register field |
| `CONTRAST` | 0..0x1FF | raw register field; 0x40 is 1.0 |
| `SATURATION` | 0..0x3FF | raw register field; 0x80 is 1.0 |
| `zpos` | immutable 1 | the primary planes have 0 and the cursors 2: the core wants a zpos on every plane or none |
| `COLOR_ENCODING` | BT.601 by default, or BT.709 | BT.709 sets OCONFIG bit 5 for a YUV source (HW-OVL-005) |
| `COLOR_RANGE` | limited range by default, or full range | full range is refused on a shown YUV image (HW-OVL-005) |

#### Colour key

A client gives the key as the primary's own pixel: `RRGGBB` over XRGB8888 and ARGB8888, the 16-bit
pixel over RGB565 and XRGB1555, the index over C8. The plane compares 24 bits
([what it compares](../../hardware/display.md#overlay-colour-and-keying)), so the driver widens a
shorter pixel, and over a 16-bit primary the mask leaves out the low bits that the pixel does not
have. The property reads back as it was set. Over C8 the index is right with a grey palette; with a
coloured one the plane may compare the palette's colour, which is not measured.

The check takes the format from the primary of the overlay's CRTC, in the same commit or as shown.
A mode set checks the overlay again. A primary that gets another format without one, such as a typed
XRGB8888 image in place of the 16 bpp console, leaves the key as it is until the overlay's next
commit.

The colour controls' defaults, brightness/contrast/saturation, depend on the chip: Poulsbo -5/0x43/0x91 as
EMGD, Oak Trail 0/0x40/0x80 as psb_video, Tunnel Creek -19/0x4b/0x91, which stretch video levels to the full
range ([HW-TNC-016](../../hardware/platforms.md#hw-tnc-016)). There brightness and contrast belong together: a
program that sets one of them should set both. There is no hue control: hue stays 0 on every chip.

Both colour enums come from the core's helper, with its names and plane state fields.

The converter takes limited range only, so a commit that shows a YUV image in full range is refused
(`-EINVAL`, a KMS debug line): a compositor tests the plane and composites that surface itself,
as libliftoff and Weston do. XRGB8888, a borrowed primary's image included, does not pass the
converter and takes either range, as does a plane state that shows nothing. The register image of an
accepted state never depends on the range.

Full range is still listed, since a one-value enum a client may set is not a valid property (IGT
`kms_properties`) and an immutable one fails the commit of a client that sets it (libliftoff). IGT
`kms_plane`'s `pixel-format` subtests commit every listed range and so fail on full range; its
`plane-` subtests do not.

When a file that was a master closes and no master is left (a server killed before it could
restore the controls), the plane goes off and every one of these properties returns to its load
value. The next client therefore finds the defaults as after a boot. A close while another master
runs changes nothing.

### Outputs and coverage

Nothing in the plane depends on the connector: the CRTC's pipe index selects OCONFIG's pipe
bit, so LVDS, VGA and HDMI share one path.

Observed on the hardware:

- every format loads and latches on both pipes of the
  [LOOX U/C50N](../../devices/umpc/fujitsu-loox-u-c50n.md) and on the panel's pipe of the
  [Dell](../../devices/netbooks/dell-inspiron-1210.md#display) and the
  [Q550/C](../../devices/tablets/fujitsu-stylistic-q550.md#display);
- Poulsbo's colours and colour controls, XRGB8888 included, on a captured VGA output;
- on the Q550/C also Xv's overlay and VA video on the HDMI pipe B, and Oak Trail's colour matrices on
  its captured output (HW-OVL-005). Not measured: Oak Trail's colour controls;
- on Tunnel Creek's HDMI pipe B, NV12 stills in BT.601 and BT.709 with the colour controls and
  the colour key, VA video and Xv
  ([HW-TNC-016](../../hardware/platforms.md#hw-tnc-016)).

### Events and commit waits

In a commit that flips a typed primary and updates the overlay with a client's event, the event
goes out once the overlay has loaded, at the arm with the count reached, not a frame later (the
flip event in [display](display.md#static-source-and-cache-custody)).

A commit that carries a client's CRTC event or out-fence for the overlay's pipe waits in the tail
until DOVSTA shows the new image loaded, so the event never reports a frame the engine has not
taken. The event or fence counts when it is present at the check, so also when a typed primary's
latch takes it later in the tail.

A legacy `SetPlane` has none at the check (the commit helper adds its own events after it) and
does not wait: the next update waits for this load instead.

A plane state the client did not change (its properties included), which the driver takes into a
commit for its pipe's mode set or DPMS change, is hidden rather than refused when the new mode no
longer admits it, it is a YUV image in full range (taken while it showed nothing) or the overlay is
held. That commit therefore never fails for the overlay.

### Turning off, unload and plane destruction

Turning the overlay off (its load seen) cancels every retirement still waiting and does it at
once. One whose work already runs (the display workqueue is unordered) finishes itself, which the
remove path's workqueue flush waits for, and is never queued again.

At PCI removal the shutdown commit turns the overlay off and the display workqueue's drain
finishes its retirements, so its session has ended before the unload, which then destroys the
workqueue.

A session still active then, or a held overlay, makes the unload release nothing, as a display
owner does: GTT, MMIO, power and the workqueue stay.

Module references:

- A session holds a module reference, as a display owner does, so `rmmod` without force is refused
  while one exists.
- A held overlay keeps its session, and so the module, until an island cycle ends it or for the
  boot ([held overlay](#held-overlay)): no new load programs an engine whose state it cannot know.
- A session that cannot take the reference (an unload already under way) does not start.

The plane's destruction (mode-config cleanup, after the unload or at an unbind) lets its state's
image go and does any retirement left on a workqueue that remains.

An overlay still on there (a shutdown commit that failed), or whose session is still active after
that, is held: it keeps its register page, the address the engine loads from, with its window and
images, while only the plane goes. Held or not, the destruction leaves no retirement armed or
running.

### Load timeout

A load gets 100 ms (two frames at 24 Hz).

1. A load not seen in that time is logged: DOVSTA, OVADD, the image's and the engine's pipe, both
   pipes' PIPECONF and PIPESTAT, the frame counter and the frames since the write. It is logged at
   the 1st, 2nd, 4th ... miss.
2. It is written once more for another 100 ms, as is a retirement's load past its polls.
3. Only that rewrite missed again holds.

debugfs counts OVADD writes after which DOVSTA already read loaded (`early`, expected 0) and the
rewrites (`missed`).

### YUV framebuffers

A YUV framebuffer is a typed framebuffer of any page-backed CPU_WC buffer object
(`poulsback_bo_is_display_source`, any class). Its layout rules:

- every plane in that one BO at a 64-byte-aligned offset;
- pitches multiples of 64 up to 8192 that hold the plane's row;
- every row inside the BO;
- even width and height;
- the same flag and modifier rules as X/ARGB8888 (host-checked in the `framebuffer` suite).

Only the overlay plane takes one, or a CPU_WC BO's XRGB8888 (under the `SCANOUT` layout rules above);
ARGB8888 still needs a `SCANOUT` BO.

gma500's own page-backed object (a dumb buffer, as IGT and stock clients create) is a YUV source
under the same layout rules:

- its framebuffer pins it, bound in the GTT, for the framebuffer's life (the unpin after the final
  put runs on the display workqueue);
- the overlay fetches it at that binding instead of its window, holding the framebuffer until the
  load that replaced the image.

Stolen memory is refused. A framebuffer the overlay cannot show (gma500's RGB one) and the
check's other refusals are ordinary client refusals: a KMS debug line, no errsite.

### Register image

The register image is built in plain C (`poulsback_overlay_regs.c`). The `overlay-regs` host suite
checks it with each chip's golden words and checks the coefficient generator against a
double-precision model.

| Chip | Rules followed | Line buffers | Other |
| --- | --- | --- | --- |
| Poulsbo | EMGD's PLB rules | three, up to 1024/1280 source pixels | phases, colour defaults |
| Oak Trail | psb_video's | two | its scale rounding, zero phases |
| Tunnel Creek | Poulsbo's | as Poulsbo | split picture addresses, whole fetch counts, vertical filter tables with two line buffers too, its own colour defaults (HW-TNC-016) |

The polyphase coefficients are a Hann-windowed sinc, 17 phases, rounded to the register's 16-bit
float so that each phase sums to exactly 1.0. The method, with its order of rounding corrections,
follows the open overlay code: AOSP psb_video's `psb_overlay.c`, which names xf86-video-i810 as
its source, and EMGD's kernel source. The fixed-point arithmetic is this project's. The tables
are rebuilt when the source size, destination size or format changes, and when the overlay comes
on again after it was off or its island was cycled.

### Map on show

A plane state that shows a framebuffer maps its BO into the overlay's own 32 MiB GTT window at
`prepare_fb`. A state that shows nothing holds no image, so a decoder's reference frames are never
mapped unless shown. A replaced image is unmapped once DOVSTA shows the load that replaced it
(polled every 5 ms up to 200 ms).

While an image is mapped or the overlay is on, a session holds:

- the window;
- a display user;
- a runtime-PM reference;
- on Oak Trail and Tunnel Creek, the register page's 64 KiB-aligned GTT slot.

The last unmapped image of an overlay that is off ends it. System sleep therefore refuses while
the overlay shows a frame (as for a shown typed primary) and parks once it is off.

### Waiting for the display to release a buffer

A writer of a BO it has shown (the VA decoder, about to decode into a surface the overlay showed)
waits with `DRM_IOCTL_PB_BO_DISPLAY_WAIT` (`include/uapi/poulsback/poulsback_bo_uapi.h`; render
nodes, no DRM master) until the BO has no display pin:

- for an overlay image, until the load that replaced it is done and the image unmapped;
- for a typed primary image, until it retires;
- a BO never shown returns at once.

The last unpin wakes the waiters, who check their own BO again.

The wait takes no modeset lock and reads no register, so a wedged pipe, a held overlay or a held
HDMI unit cost the caller its timeout alone. A held unit keeps its images (the engine's state is
unknown, so their pages stay mapped), so there a negative limit, which means none, waits until a
signal; the VA decoder passes a finite one.

A signal ends the wait with `-ERESTARTSYS` after the time left is written back. Under
`SA_RESTART` the call restarts itself; otherwise it fails with `EINTR`, and a retry with the same
struct keeps the limit.

`BO_INFO` announces the ioctl in `features` (`POULSBACK_BO_FEATURE_DISPLAY_WAIT`), the first
reserved word's other name, zero on input like every output field (`EINVAL` otherwise).

The VA decoder's 1920x1080 surface goes on the plane as it is: NV12, pitch 2048 for both planes,
the chroma plane at 2,228,224 in a 3,342,336-byte CPU_WC BO, as a 1920x1080 framebuffer or as the
coded 1920x1088 with `src_h` 1080.

### Turning the overlay off in the commit tail

The commit tail turns the overlay off first, right after the cursors are hidden and before any
plane, vblank, pipe, PLL or port goes down. It does so whenever its new state is invisible or
moves to the other pipe, or its pipe stops or takes a mode set. It waits for that load on the
still running pipe. The exception is a borrowed primary image that leaves a pipe that keeps running:
it goes off after the primary's store, so no dark frame shows.

### Oak Trail island power cycle

On Oak Trail the master's drop (a server's exit or its VT switch, `drm_driver.master_drop` with
`master_mutex` held) power-cycles the display island when a load was written since the last cycle,
or a hold or the stuck state is pending (`poulsback_island.c`). It runs on every Oak Trail board
whose island ports were read and checked at load
([accepted machines](execution.md#accepted-machines-and-states)); the Q550/C is the qualified board.

Why: on the [Q550/C](../../devices/tablets/fujitsu-stylistic-q550.md#display) the overlay engine,
bound to
the HDMI pipe B when that pipe stopped after a full-screen video, otherwise sometimes stopped
latching loads or kept a wrong buffer status, so the colour key never matched, until a reboot; the
cycle resets it. The GMA600 vendor driver cycles the island whenever its pipes go off.

The cycle runs these steps:

1. Every CRTC goes off in one commit under the drop's modeset locks.
2. The display gate closes (`gma_display_get` refuses) and the short display users leave
   (100 ms at most; GEM bindings and display owners stay).
    - A CPU fault on a GEM mapping whose pin the closed gate refuses waits for the cycle's end and
      retries, so a mapped client does not get `SIGBUS`; while island state is unknown the fault
      fails as before.
    - As the gate closes, the MSVDX clock-gating word (VDC 0x2064) gets the video's
      auto-clock-gating disable bits: a video cold boot behind the closed gate skips its own write
      and may run through the drain and the waits below (no island is held). A cycle that stops
      before the power-down leaves them set, as a cycle does.
3. The HDMI unit is gated without a sync cancel of its hotplug work, which needs the drop's locks.
4. The live GTT root is checked.
5. Only the display interrupt sources close, in the software mask and the registers (SGX and
   MSVDX keep theirs), and a handler in flight is waited out.
6. The registers are saved, scanout stops and the panel goes off (as for system sleep), and the
   panel's power-cycle delay that off started runs out. These waits take seconds at most.
7. Only now are the graphics and video islands held still (`poulsback_island_lock`, which their
   power changes take, and their interrupt route changes: `psb_sgx_irq` and `psb_msvdx_irq` take
   it before the mask lock). Under it, for microseconds:
    - the island goes off and on;
    - the table enable and graphics control word are written and read back;
    - the MSVDX clock-gating word (VDC 0x2064) comes back, with the auto-clock-gating disable bits
      the video sets before its kicks, since a firmware load during the cycle skips that write;
    - the engine routes are written from the software mask, and pending SGX and MSVDX events are
      serviced, as after a resume (an event raised while the island's reset route was closed may
      not have latched).

    An SGX idle power-down or wake, or a video power change, so never waits for a panel.

8. The registers come back (the panel's wait again outside the lock), then the display sources
   open from the software mask, as after a resume (a route an engine changed meanwhile is kept).
9. Last, the HDMI line and its HPD enable come back. Once the display gate is open, a firmware
   brightness request (ASLE) that the gate refused is answered, and a probe runs for an edge it
   refused.

Every pipe's next mode set is a full one, which fbdev's restore or the next master makes
(HW-GMA600-016).

The cycle is refused for now, and is due at the next drop, by (the reason each names):

- a pipe's disable refused, such as by a display owner still showing or with images mapped
  (`pipe-disable`);
- a display user that does not leave, such as a hotplug work waiting for the drop's locks
  (`display-users`);
- a running HDMI work (`hdmi-work`);
- pipe B still on (`pipe-b-on`);
- system sleep (`system-sleep`), whether the drop finds the gate closed for it or the cycle does.

A drop that finds the gate closed for good (after a cycle of unknown outcome, whose error line said
so) refuses nothing and counts nothing.

The first refusal of a run of them (since load, or since a drop that did not defer: a cycle, or
one that failed) is an info line with its reason; later ones in the run are debug lines. debugfs
counts them and keeps the last reason until a drop that does not defer.

Failures:

- A failed check is an error line, and the cycle is not retried.
- A failure before the island goes off (save, scanout stop or the panel's delay) leaves the island
  on: the display sources and HDMI come back.
- If the cycle fails after the first power request, island state is unknown: the display gate
  stays closed, HDMI remains gated, and the owner and module stay held until reboot. A failed
  register restore counts as such, with the engines already routed and serviced.

The first cycle of a load logs the clock-gating word and the interrupt registers as the power-up
left them.

After a successful cycle, a held overlay's images are unmapped and its session ends, and a stuck
one can be shown again. Without overlay use, a drop changes nothing. Poulsbo, Tunnel Creek, and an Oak Trail
board whose island ports were not read and checked, never cycle.

System sleep stops pipe A outside a commit and relies on the display island's power cycle that
follows.

### Showing after a mode set and update ordering

After every pipe's mode set and DPMS on, the overlay shows the new state:

1. From off, it first loads a disabled image with the pipe bit set and waits for it (no pixel
   fetch).
2. It writes the linear gamma.
3. It writes the frame.

Every update waits for the previous load before rewriting the one register page.

Each register access (a DOVSTA poll, a load, the gamma) enters the SGX source's admission on its
own, and the waits between polls sleep outside it, so an overlay load never stalls the other
pipe's flips or GEM pins. Atomic check adds the overlay plane to any commit that starts, stops or
mode-sets its pipe.

### Held overlay

These failures hold the overlay until a permitted successful island cycle:

- a load that never comes within 100 ms and again 100 ms after its rewrite;
- a refused GTT store;
- a failed unmap;
- a held [display owner](display.md#typed-display-lifetime-foundation) of the pipe it is on.

On Poulsbo, on Tunnel Creek, and on an Oak Trail board whose island ports were not read and checked, it
stays held for the boot. On the others a failed unmap may be retried after a successful cycle, but an unknown island
state remains held until reboot.

If the plane is removed while the overlay is still on, or while it still has an image mapped, its
register page and images stay for the boot.

While held, nothing is written or unmapped again. Any later commit that shows an image on it (a new
framebuffer, the same one again or a property alone) is refused with `-EIO`; one that turns it off
is accepted and writes nothing.

The commit in which the overlay becomes held completes, but its event does not report success: the
out-fence of the CRTC the overlay was on carries the error of a failed off, and that of the new
image's CRTC the error of a failed show, also when the show found the overlay held by the off
before it. A primary plane whose scaled image was not shown stays lit.

A show on a pipe that a [refused mode](display.md#a-mode-refused-in-the-mode-set) left off reports
`-EIO` the same way, but writes nothing and does not hold the overlay.

### debugfs and the stuck state

The read-only debugfs file `poulsback_overlay` prints:

- the state;
- the registers while a session exists (entered as every other access);
- the image's main words;
- `ocbuf`: the loads of a shown image whose buffer DOVSTA bits 21:20 do not report (expected 0);
- `cycle` (a cycle is due), `cycles` (those done) and `refused` (drops that refused a due cycle
  for now), with `reason` and the last one's reason until a drop that does not defer.

On Oak Trail and Tunnel Creek two of buffer 1 in a row are the stuck state (on Oak Trail the one above,
should the cycle not have prevented it): an error line and `stuck 1`.

- Loads still latch then, so the overlay is not held.
- The show that saw it loads the off image (seen by a retirement instead, the client's next
  commit, which is refused, leads to its disable, which does).
- Every visible commit is then refused with `-EIO`, so Xv and VA show their video through the 3D
  path instead of the key colour, at a higher CPU cost.
- The images retire and the session ends as usual, so the module still unloads.
- On Oak Trail the next master's drop cycles the island and clears the flag; on Tunnel Creek it stays until
  the restart.

On Poulsbo it is logged once a session.
