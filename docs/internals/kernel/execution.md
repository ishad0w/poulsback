# Kernel execution and UAPI

This page describes how the kernel module runs GPU work and what it promises user space about
that work. It sits between Mesa, which builds the work, and the SGX engine, which runs it.

The kernel has one GPU execution path:

- buffer objects in per-file SGX address spaces
  ([memory](memory.md#buffer-objects-and-per-file-address-spaces));
- execution contexts;
- `SUBMIT`.

Mesa builds each frame's TA and raster stages
([engine frames](../mesa/frames.md#engine-frames)). The kernel checks them against its
register table and runs them. The records Mesa builds frames from are Mesa-internal
([poulsback_frame.h](../../../src/raster/poulsback_frame.h));
no kernel interface carries them.

Below you will find how completion and release are observed, how system sleep, reboot and
power-off treat the engine, what happens when the GPU is lost, and the ioctl interface with its
return codes. The engine itself has [its own page](engine.md#p3-engine).

Terms such as [fence](../../reference/glossary.md#other-terms),
[retirement](../../reference/glossary.md#retirement) and
[HOLD](../../reference/glossary.md#hold) are defined in the glossary.

## Observing completion and release

This section states which observations count as completion and which are needed before memory
is released.

The driver reports a job outcome through its fence. It releases backing only after the required
device, mapping and other-owner drains. An unknown outcome retains resources in HOLD; the
[resource lifetime](../../architecture/lifetime.md) explains the publication boundary.

The matched Linux EMGD 1.8 observation (B) distinguishes three events:

- a sync threshold;
- a cleanup acknowledgement;
- backing release.

The selected 2D query snapshots outstanding read and write thresholds. Later work adds separate
use, and a timeout gives no completion observation. Attribute each counter change to the
producer and resource generation, including host-side updates.

Rules for reading these observations:

- An acknowledgement from a shared status bit needs an initially clear value and a fresh set
  attributed to the same request.
- An MMIO trace does not read shared memory.
- A returned callback alone leaves an earlier status value or timeout unresolved.
- Power and cleanup have different effects.
- Neither a PTE change nor a cache request establishes when the device stopped reaching a
  resource.

Track translation and cache retirement before backing release, including other owners
of the same allocation. [Source profile](../../re/sources.md#linux-emgd-18) and
[current memory and lifetime](memory.md#memory-locking-and-lifetime).

## System sleep

System sleep preserves the engine's source and allocations after a successful drain. This
section covers, in order: how prepare empties the display, which machines and sleep states are
accepted, the Q550 island sequence, the engine drain and power-down, the PCI, GTT and interrupt
checks, what an unknown result keeps, and what has been qualified.

### Prepare and display users

On [Cedarview](display.md#sleep-and-wake) and in a kernel that [loads an image](#hibernation),
prepare first turns every pipe off with an atomic commit and keeps the display state for complete,
which commits it again as a full mode set. On Cedarview a commit that fails refuses the sleep
(`Display not turned off before the sleep`, `-EBUSY`). Before that commit prepare looks at the
overlay there: a picture on it would still be a display user behind the dark pipes, so it refuses the
sleep while they are lit. A picture that just went off gets the second of step 4 to leave.

Prepare then runs these steps:

1. It closes display admission.
2. It stops the lid and connector polls (complete restarts them).
3. It queues each settled flip's release and flushes the display queue.
4. It waits up to one second for the remaining transient display users: a commit, a flip
   release, a poll that took its reference before the gate, or a framebuffer retirement polling
   for up to 200 ms. The wait is so that no retirement reads a pipe or writes a GTT word after
   prepare.

Two kinds of display user park across the sleep
([display](display.md#static-source-and-cache-custody)):

- an idle typed scanout owner, with fbdev's framebuffer back on the plane after the suspend
  console switch;
- a published nonstolen legacy GEM binding that no plane fetches, such as X's cursor buffer,
  which its first CPU fault pinned.

dmesg gets `System sleep: N display owner(s), M GEM binding(s) parked`.

Refusals:

| Condition | Result |
| --- | --- |
| A typed image still on the plane | `-EBUSY` with `System sleep refused (busy): a display plane still shows a client's image` |
| A nonstolen legacy framebuffer that a plane fetches through its binding | `-EBUSY`, the same line |
| On Cedarview, a picture on the overlay, or an overlay that an error holds | `-EBUSY` with `System sleep refused (busy): the overlay is still in use`; nothing was closed or stopped |
| A held owner | `-EIO`, reason `held` ([refusal reasons](#refusal-reasons)) |
| Any other user still present after the wait | `-EBUSY` with `System sleep: display still in use after N ms (users U, owners O, bindings B)` |

The display debugfs file shows the same counts. Each later refusal reopens admission, the lid and the
polls.

A flip holds admission after its vblank until the release worker returns its backing. A held
legacy GEM object prevents sleep even when it has no published mapping.

### Accepted machines and states

The path accepts deep suspend (S3) and [hibernation](#hibernation) on:

- Poulsbo (`8086:8108`/`8109`);
- every Oak Trail board whose PUnit ports were read and checked at load: through the Lincroft
  host bridge (`8086:4110`, any revision), both nonzero, distinct and in the I/O space, and
  both island status ports readable. The Q550/C (`8086:4102` rev 04, subsystem `10cf:16b5`)
  must report its own ports, `0x1180`/`0x1100`. The board must also have the one memory layout
  that suspend and resume check: 1 MiB of registers, a 256 MiB aperture with its 256 KiB GTT,
  and 8 MiB of stolen memory, table included, at a multiple of 1 MiB.

An Oak Trail board without the ports keeps its islands as the firmware left them and refuses
system sleep; one with another memory layout only refuses system sleep. The load logs why. Tunnel
Creek (`8086:4108`) and Cedar Trail always refuse it.

On a board without an LVDS panel, the sleep skips the panel sequence and the backlight; a pipe A the
firmware lit is stopped as on the Q550 and stays off after resume, which restores only the display
arbitration, the VGA plane and the performance mode. As everywhere, sleep is refused while pipe B
(HDMI) runs, so on such a board it needs the display off first; pipe B takes its full mode set after
resume.

s2idle is refused before any engine, PCI or register access. Only the admitted machines request the
suspend console switch; other devices keep the fbdev helper's no-switch default.

### Refusal reasons

A refusal that lasts until the sleep state changes or the next boot, and a lit HDMI output, is
logged with its reason and sent to user space as a change uevent of the card, with
`POULSBACK_SLEEP=<reason>`.

The event is queued while user space is frozen and reaches udev when the failed cycle thaws it; the
boot package's [sleep notice](../../using/limits.md#when-suspend-is-refused) turns it into a logind
inhibitor that names the reason when it lasts until reboot (not `s2idle`, `state` or `hdmi`). Which
cases refuse is unchanged by the reporting.

| Reason | Refused when | dmesg (`poulsback`) |
| --- | --- | --- |
| `s2idle`, `state` | The target is not deep suspend (`mem_sleep` selects s2idle, or another state) | `System sleep refused (s2idle): only deep sleep (S3, mem_sleep "deep") and hibernation are supported` |
| `board` | An Oak Trail board whose power ports were not read at load, or with another memory layout; a Cedar Trail board; a Tunnel Creek board | `System sleep refused (board): the driver does not support it on this board (on Oak and Cedar Trail the load's log says why)` |
| `held` | The SGX source is unbound or lost, GEM objects are retained after a HOLD (before or after the display park), or the park found a held display owner | `System sleep refused (held): the GPU was lost or keeps resources after an earlier error; a reboot restores sleep` |
| `display` | A display power island is in an unknown state, before or after the park | `System sleep refused (display): ...` |
| `engine` | The engine is down or in HOLD, or its [drain](engine.md#teardown) stopped making progress (which puts it in HOLD); healthy jobs still running at the drain's 10 s limit are transient (`System sleep refused (busy): the GPU still has jobs to finish`) | `System sleep refused (engine): ...` |
| `video` | The decoder is in HOLD, or its quiesce or power-off failed (which puts it in HOLD) | `System sleep refused (video): ...` |
| `hdmi` | Oak Trail pipe B (HDMI) lit at the suspend or hibernation entry | `System sleep refused (hdmi): ...` |

A transient refusal sends no event: a second prepare while one is in flight, an image still on
a plane or on Cedarview's overlay, healthy GPU jobs that outlast the engine's drain, and the
display users that outlive the park's wait (`System sleep: display still in use ...`,
[above](#prepare-and-display-users)).

### Hibernation

Hibernation runs suspend's and resume's bodies (`poulsback_sleep_enter` and
`poulsback_sleep_leave` in
[poulsback_sleep.c](../../../kernel/integration/poulsback_sleep.c)); everything this section says about them holds for it too.

| Callback | Runs | Differs from S3 |
| --- | --- | --- |
| `.freeze` | Before the image is made, and in the kernel that loads one (below) | Stays in D0 |
| `.thaw` | After the image is made, and in a loading kernel whose jump failed | It is the S3 resume |
| `.poweroff` | Before the platform enters S4 (`gma_system_poweroff`) | Stays in D0 |
| `.restore` | In the kernel the image brought back; also when an attempt is given up before the image is made, and after a failed power-off | The three steps below |

The freeze stays in D0 because the PCI core's thaw does not return a device to D0, as its resume
does: a loading kernel that gives up before the noirq phase would be thawed in D3hot. The power-off
stays in D0 as i915 does on hardware of this age, whose firmware can hang when graphics is in D3.

What a restore does beyond a resume:

1. It writes back and invalidates every CPU's caches before anything else. The image was copied
   into place through cached mappings, and neither the x86 nor the hibernation core flushes them.
   The GPU's pages are write-combined and not snooped.
2. It refills stolen memory, which no image contains, between the GTT replay and the display
   registers: the console is cleared and redraws at the console switch back, and a cursor still
   on its plane is copied again.
    - Nothing is saved from stolen memory: up to 7.7 MiB would have to be allocated after the
      image's memory was set aside.
    - A restore after a failed power-off skips this step: that kernel never lost stolen memory, so
      the console keeps its text (`gma_system_poweroff` marks the attempt; an image carries the mark
      clear, as it was made before).
3. It announces the driver to the OpRegion mailboxes again and, once the display gate is open,
   gives the Q550's embedded controller its brightness. A cold boot ran in between.

The restore finds a machine that was booted, not woken. The firmware or the loading kernel may
have left pipes on; they are stopped before the GTT replay ([checks](#pci-and-gtt-checks)).

The kernel that loads the image has this driver too when its initramfs carries it. It freezes its
devices before the jump, and a refusal there would lose the saved session, because the image's
signature has already been taken off the disk.

Between `PM_RESTORE_PREPARE` and `PM_POST_RESTORE`, prepare therefore first turns every pipe off
with an atomic commit, whatever a boot splash or the console shows, and a display still in use does
not refuse. A pipe that is lit all the same (the commit failed, or a hotplug came in between) is
stopped in the freeze:

- on Poulsbo after the display registers are saved, as a stopped pipe's are not to be read
  ([HW-DISP-001](../../re/register.md#hw-disp-001));
- Oak Trail's pipe B before, as the save refuses it lit.

A held or lost engine or decoder still refuses: it might write into the memory the image is about to
fill. If the jump fails, the boot goes on and complete commits the kept display state again, as a
full mode set.

The colour and write-combined page caches are not emptied for the image. Their pages are saved
and restored like any others, and both have shrinkers that the hibernation core runs when the
image has to get smaller.

### Oak Trail island sequence

On Oak Trail the order follows the vendor stack's suspend and resume
(the ports are HW-GMA600-006 in [hardware](../../re/register.md)).

Suspend:

1. Re-reads both PUnit bases.
2. Requires the display island on and both video islands off (`APM_STS & 0x3c`). A video island
   that is on refuses; an unreadable port holds.
3. Saves the display registers without writing them.
4. After the IRQ route is down, cuts the graphics island unless the idle power-down already did.
   While a CPU is already
   offline, hibernation keeps it on and suspend to RAM limits idle to C1E until the resume completes
   ([CPU hotplug](engine.md#cpu-hotplug)).
5. Shuts pipe A down (panel off, plane, pipe, PLL).
6. Requests the display island off (`SSC = 0xc`).

Every wait is bounded: 100 ms for an island, 5 s for the panel. A timeout or an all-ones status
holds.

Resume:

1. Re-reads the bases.
2. Turns the video islands off again if the PUnit returned them on.
3. Powers the display island.
4. Stops the scanout it finds lit, the firmware's or another kernel's: pipe A in suspend's order,
   then pipe B (HDMI) in its DPMS off's.
5. Re-enables the table (`PGETBL_CTL`, then the graphics control word saved at suspend with
   bit 2; any other change in it holds) before the table replay and display restore.
6. Powers the graphics island in the SGX restore.

Both transitions log the island status words
(`System sleep|resume: Oak Trail islands APM_STS ... PM_SSS ...`).

### Engine drain and power

Prepare closes idle power work before parking the schedulers. It drains their jobs and workers
while interrupts remain available, checking the slots and both scheduler in-flight counts after
parking; their watchdogs stay armed until the drain ends. [Quiesce](engine.md#teardown) gives the
drain's limits, and what a hung job or a queue of slow ones does to the sleep.

- An SGX island already off stays off through prepare and reversible cancellation.
- Complete reopens display admission after clean cancellation or restore. A failed or
  unfinished restore keeps display admission closed.

Queued engine jobs retain their published finished fences in their out-syncobjs and BO
reservations. As their dependencies resolve, they reach the lost-engine path and finish with
`-EIO` without hardware submission. An unresolved dependency can therefore delay its finished
fence. GPU-reachable owners remain held as described in [the loss](#the-loss).

Suspend's engine power-down is unload's: the idle readout, the microkernel's disarm and the
deinit writes in one IRQ-lock section. It is refused with nothing written when a USSE task or a
microkernel command appeared after prepare; the microkernel's pages stay.

Resume programs the engine as an idle wake does and re-arms the microkernel
([power and re-arm](../../hardware/microkernel.md#power-and-re-arm)) while the interrupt route
is still masked. An init that does not finish within its 1 ms spin waits out the 200 ms init
timeout, and a fault during it ends as that timeout (HOLD).

### PCI and GTT checks

Suspend checks the live PCI decode and GTT, saves the table and display registers, and checks the
PCI save before the power transition. The PCI core restores the standard configuration on both
wake and suspend abort.

Before restoring the table, the driver verifies:

- D0, memory decode and bus master;
- BAR placement and aperture size;
- stolen allocation;
- OpRegion address;
- the enabled GTT root.

An OpRegion address that firmware reset to 0 is written back, and so is an Oak Trail or Cedar Trail
stolen base. Another value, or a Poulsbo stolen base of 0, holds.

Cedar Trail has no BAR for the aperture and its table (`sleep_no_gtt_bars`), so there is no placement
to check but the registers'. The stolen base, the table's root and the graphics control word still
have to match, and the table may have room for more entries than the aperture has pages.

Scanout left lit across a power cut stops before the table it fetches through is replaced. An S3
wake on Poulsbo leaves both pipes off; after a cold boot the firmware, or a kernel booted before
this one's memory image came back, has at least one on.

On Poulsbo the resume reads both `PIPECONF`s and, when one is enabled:

1. logs `Pipes left lit (...)`;
2. powers the panel off and waits for it;
3. turns the SDVO ports and the VGA plane off;
4. then turns each lit pipe's plane, the pipes and their PLLs off, one vblank apart.

It reads no other register of a pipe that is off
([HW-DISP-001](../../re/register.md#hw-disp-001)). A pipe that stays on, or a panel that stays
powered, fails the resume (HOLD). Oak Trail's stop is [above](#oak-trail-island-sequence).

Display restore waits for the saved LVDS panel target with the bounded panel sequencer wait. A
timeout or unreadable status stops restore before the SGX power-on and IRQ installation.

### Display gate and interrupts

Before PCI power-down, the display gate closes admission to lid, ASLE, backlight, connector
property and mode queries, atomic commits, fast cursor moves and registered display I²C transfers.
Synchronous PM snapshot and replay retain their own known-powered I²C access while the gate is
closed.

The device is retained on HOLD by any of:

- an unreadable live PCI power state or command;
- an unreadable GTT control register;
- a failed live BAR read or decode mismatch.

Suspend and resume handle the GPU function's shared INTx, on Poulsbo and Oak Trail alike:

- Before live validation, suspend inhibits the function's shared INTx in checked PCI config,
  then seals and drains IRQ handling without GPU register access.
- The inhibit remains in the PCI saved state until the handler is ready on resume.
- A reversible cancellation or resume masks the validated VDC route before restoring the
  original INTx bit, then republishes the route only after config readback.
- An unsupported, provably unchanged inhibit refuses sleep without sealing the handler.
- If configuration is inaccessible, HOLD retains IRQ ownership without GPU access; isolation
  from a shared peer cannot be guaranteed.
- A known-safe continuation reopens the handler; unknown preflight remains sealed until reboot.

Unsupported static geometry and allocation failure remain cancellable.

Prepare has already stopped connector polling and the lid. Suspend then disables DRM vblank for
the committed active CRTCs, removes the handler, pauses ASLE and drains panel work. The platform
requests SGX power-down after IRQ removal, including when no engine was claimed. A power
transition error retains the saved state and prevents access until reboot.

Resume:

1. Checks that the VDC interrupt route is masked.
2. Restores SGX and requests the handler while the route stays masked.
3. After engine programming succeeds, enables the route, restoring only software-owned ASLE pipe
   event enables before publication without clearing pending status.
4. Services the SGX events raised while it was masked once
   ([power and re-arm](../../hardware/microkernel.md#power-and-re-arm)), and, when the MSVDX
   route is open, the decoder's pending status once
   ([missed interrupts](../video/va-driver.md#completion-recovery-and-hold)).

Resume also restores the timestamping constants from the active modes and restarts their
vblank.

The display save and restore also preserves the cursor position, control and base of each CRTC
whose pipe runs; a new cursor image programs its position before control and base. On Poulsbo a CRTC
that has a mode but is off, such as a blanked text console's, is neither saved nor restored, because
only `PIPECONF` may be read on a stopped pipe ([HW-DISP-001](../../re/register.md#hw-disp-001)). Its
next DPMS on is a full mode set, which also writes the cursor again, shown or hidden. Complete
restarts other display callbacks.

### Unknown results

An unknown power or restoration result retains the saved table, mappings, PCI enable ownership
and PM device/module references until reboot.

A failed engine restore removes the masked handler and leaves SGX diagnostics on cached state.
Subsequent resume callbacks return the original failure. A decoder reload that fails after the
engine was programmed leaves the engine wedged with that error before the handler goes, so the
schedulers' unpark at complete feeds it no job.

Any HOLD, from sleep or an ordinary engine wedge, refuses every later prepare until reboot.

### Qualification

Real S3 is qualified on:

- Poulsbo: [Dell Inspiron 1210](../../devices/netbooks/dell-inspiron-1210.md#sleep-and-power) and
  [Fujitsu LOOX U/C50N](../../devices/umpc/fujitsu-loox-u-c50n.md#sleep-and-power), from the console
  and from X with a native client;
- the [Q550/C](../../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power): console and X, 2D included
  after resume (HW-GMA600-006).

Every Q550/C resume logs the platform's IOCK NMI, which is not a driver fault; see
[Oak Trail power and resume](../../hardware/platforms.md#oak-trail-power-and-resume).

Enabled but not qualified: every other Oak Trail board whose power ports and memory
layout are [accepted](#accepted-machines-and-states). On the rest sleep is off. The load of every Oak Trail
board logs the lines a tester report needs (see
[troubleshooting](../../using/troubleshooting.md#system-sleep-on-oak-trail)).

Not qualified:

- a CRTC that is DPMS-off at suspend;
- a lid closed across a console S3;
- many cycles in one boot with the driver.

Hibernation is verified on the boards that [limits](../../using/limits.md#sleep-and-hibernation) names.

s2idle is refused.

## Reboot and power-off

This section describes what the PCI shutdown hook (reboot, power-off, kexec) leaves behind.

The shutdown leaves the hardware as an unbind (`rmmod`) does, in three stages (the
[I²C adapters](#bus-transfers-at-unload) differ):

1. The removal's sequence: every CRTC off through the atomic shutdown, flip releases drained, the
   source closed, and the device unplugged so no ioctl reaches it.
2. The unload's teardown: engines quiesced (it waits for running GPU jobs as long as they end) and
   powered down, interrupts and MSI off, BIF and the GTT control as found at load, and Oak Trail
   video islands back on as HW-GMA600-011 in [hardware](../../re/register.md) describes.
3. Bus mastering off.

The dmesg line tells which case applied:

| Case | Result | dmesg |
| --- | --- | --- |
| Early precheck finds failed or prepared sleep, held GEM, lost SGX or held MSVDX | hardware retained without teardown | `shutdown: hardware retained (HOLD)` |
| DRM files still open (kexec, a forced reboot) | only the removal runs; the hardware roots stay for those files | `shutdown: hardware retained, N file(s) open` |
| The unload keeps an engine that lost a job in the drain, or an owner | bus mastering stays on, except that the PCI core clears it for kexec | `shutdown: hardware retained` |
| Otherwise | full release | `shutdown: hardware released` |

Display and overlay retention are also checked later, after detach. The removal and the unload
each run once per load. On Oak Trail the unload logs
`Oak Trail islands: APM_STS 0x… at load, 0x… -> 0x… at teardown`.

### Bus transfers at unload

An open `/dev/i2c-N` can start a transfer at any time, and the connectors' buses stay registered
until the DRM device's release, after the registers are unmapped. So the unload (an unbind, the
shutdown, a failed load, also one that keeps the engine) closes the transfers for good
(`gma_i2c_close`). It does so when the backlight, the outputs and the HDMI unit's work have ended,
before it frees a bus or unmaps a register. It waits for the running transfers; every later one
fails with `-ENODEV` and touches no register. An unload that releases nothing leaves them open.
The Oak Trail panel's fallback bus on the LPC's GPIO pins is outside this: it uses I/O ports, which
the unload does not release.

- **An unbind** then deletes the LVDS backlight, GMBUS and HDMI DDC adapters. The I²C core waits
  there for every open `/dev/i2c-N` of an adapter.
- **The PCI shutdown** deletes no adapter: a forced reboot or a kexec leaves processes alive, and
  one with such a file open would block it. The adapters stay registered and refuse transfers; a
  module and a device reference keep their code and memory.

## Recovery

Five loss reports reset the SGX core instead of the HOLD below. They do so when the engine
is ready and powered and the `gpu_recovery` parameter is on (its default):

- a job timeout (`-ETIMEDOUT`, from the scheduler's timeout, a microkernel abort or a host-fed 2D
  blit still busy 100 ms into a run of its feeding work item);
- a BIF fault (`-EFAULT`, from the interrupt, or [found at another loss](#a-core-without-a-fault-event));
- an out of memory the engine cannot split (`-ENOSPC`);
- an out of memory of a split scene's TA [after its end](engine.md#failures) (`-EPROTO`);
- a scene that goes on after 1024 partial renders (`-ETIMEDOUT`).

Every other loss report is a HOLD, whatever its error code.

The sequence is the vendor drivers' for this core
([core reset after a loss](../../hardware/platforms.md#core-reset-after-a-loss)); the
address-space retention is this driver's.

- **At the loss**, under the SGX interrupt lock, before any fence signals: the address spaces of
  the jobs that may have reached the GPU are held (the TA, the raster queue, the raster and 2D
  jobs, those due to start, the microkernel's chained 2D jobs and the jobs armed for or being sent
  to its chain), as a video HOLD holds the decoder's.

    - A raster-only job of another space queued behind the hung raster is held too, although its
      raster never started.
    - A 2D job waiting for its start and a 3D job the microkernel was not sent are not on the GPU.

    Every job in the engine's slots then completes with `-EIO`, oldest first per fence context as at
    a HOLD; a job of a held space keeps its references, any other job releases them. A job a start
    work item had taken from its slot completes when that item ends, before the reset, after the
    later jobs of its fence context (as at a HOLD); it never reaches the GPU.

    No job is replayed: Mesa stops a context at its first failed job, so the client of a job that
    only waited in a slot loses that context too
    ([device loss](../mesa/index.md#robustness-and-device-loss)).

    The state reads `recovering`; a loss reported before the reset starts only fails, and holds by
    the same rule, what is in the slots by then (`absorbed`).

- **Before the reset**: the parts of `run_job` that write registers and microkernel words outside
  the interrupt lock and started on a ready engine end, then the engine's work items are flushed.
  Each finds the engine recovering, or reports a loss that the pending recovery absorbs, so
  nothing that saw the old core ready writes to the new one. A work item that waits for a
  [synchronous microkernel command](../../hardware/microkernel.md#waits-and-failures) behind an abort
  sleeps out its 200 ms first, as nothing answers it: the reset comes that much later.
- **The reset** (`engine_recover_work`, under `power_lock`), in this order:

    1. the registers are recorded;
    2. host interrupts off and the PDS's event enable 0 (the PDS has no reset bit);
    3. the BIF paused and a pending fault cleared;
    4. `SOFT_RESET` `0x7F`;
    5. the BIF's bank, bank set and requester bases cleared;
    6. base 0 set to the reset directory, which has no valid entry;
    7. `SOFT_RESET` `0x7E` and an `INVALDC`;
    8. while `BIF_INT_STAT` reports a fault, the dummy page is mapped at the faulting address for
       one reset cycle and the event cleared, at most 64 times;
    9. then `SOFT_RESET` `0x7F` again and the event bits cleared;
    10. the wake path's `psb_sgx_restore` and `engine_program` (the microkernel re-armed).

    The `SOFT_RESET` values are SGX535's; SGX545 has one unit less, thus `0x3F` and `0x3E`. A core that
    needs no BIF pause (the profile's `reset_pauses_bif`) skips step 3.

    A loss a work item or a timeout reports meanwhile is about the replaced core and is absorbed.

    Until the program enables the host's interrupts again no interrupt comes; a poll of the event
    registers then (on Oak Trail the display island cycle's, which the restore can wait for) shows
    the replaced core or the restore and is ignored. So is one while the SGX is off (from the
    power-down writes until the route closes, and from the wake's route opening until its program),
    an MK abort included, except a BIF fault: it is recorded and is the HOLD (no recovery while
    off).

- **After**: the engine is ready.
    - Held jobs no longer count as held (debugfs `retained`), so sleep and resume work; their BOs
      and scenes stay referenced for good and no longer count as memory an allocation over the
      budget may wait for. Each such job keeps its module reference, so `rmmod` is refused until
      reboot.
    - A timed-out job the loss completed is freed like any other: the timeout puts it back on the
      scheduler's list, also when a work item that held it between two slots fails it before the
      reset.
    - A space a video HOLD held before the loss is not one of the recovery's and keeps running its
      SGX jobs.
    - `SUBMIT`, `SUBMIT_2D` and `BO_CREATE` return `-EIO` for a space a recovery held. A job it
      queued before fails in `run_job` with `-EIO` and runs nothing.
    - A job `run_job` meets during a recovery waits for its end.
    - dmesg gets one line: `GPU reset after a loss (cause): ready in N us, N faults drained,
      recovery N`.
- **A HOLD instead**: these end in [the loss](#the-loss). Two are refused before any reset, with
  the loss's own error and no `GPU reset after a loss` line in dmesg:
    - the sixth loss within 60 s;
    - a loss that would bring the spaces held by the boot's recoveries past 16.

    The others end a recovery that had started, with the failure as the error and
    `GPU reset after a loss (cause) failed (error)` in dmesg:

    - more than 64 drained faults;
    - a loss the interrupt reports once the program enabled the host's interrupts and before the
      recovery ends;
    - a failed restore or program.

Debugfs's `recovery` lines hold the counters and the last recovery's record
([diagnostics](diagnostics.md)). The [hang dump](diagnostics.md#hang-dump) records what the GPU was
doing at a loss, with the loss's outcome, before the slots are emptied.

## The loss

A wedge or a bring-up that failed after writing a register loses the GPU until reboot: a loss
that [recovery](#recovery) does not cover, a failed recovery, or any loss with recovery off. This
section describes what the driver
does then: nothing the GPU may still reach is retried, reset or released, the wedge pins the
module, and the CPU paths go on.

- **One published error.** Valid requests reaching the lost engine return `-EIO` from
  `CONTEXT_CREATE`, `SUBMIT` and `SUBMIT_2D`; validation can refuse earlier. `BO_CREATE`
  also returns `-EIO` for a held VM, including a video-held VM. The first cause
  stays in debugfs (`error`), and dmesg gets one line at the loss: `GPU lost
  (cause), N jobs held: acceleration off until reboot` (BIF faults add their
  own note before it).
- **Lost fences.** Every job the engine holds (running, waiting, due to start
  or starting) completes with fence error `-EIO`, the scheduler's finished fence
  first. They fail oldest first within each fence context (3D, 2D), so no waiter
  sees a later job lost while an earlier one still runs.

    A video job whose timeout comes after a video HOLD goes back on its scheduler's pending list, so
    its scheduler fences are released. A supplied out-syncobj, the BOs' reservations and sync_files
    exported from them therefore read `-EIO` on 6.1 too.

    - A job that reaches the engine later fails in `run_job` with `-EIO`, never touches the GPU
      and drops its per-job references; a mapping already frozen at loss remains held.
    - An admitted job still blocked on an unresolved scheduler dependency may not reach `run_job`
      or signal its finished fence until that dependency resolves. This applies independently of
      system sleep or resume.

- **Nothing the GPU may reach is freed.** The VM layer freezes before any lost
  fence signals. Every address space that existed then is held:
    - closing a BO keeps its mapping, pages and a reference;
    - a scene keeps its pages;
    - a file's close keeps its directory, tables and scratch page, and such a file creates no BO.

    An address space created later is never named by a BIF slot: its file creates BOs (a restarted
    X gets its front, unaccelerated) and releases them normally
    ([memory](memory.md#memory-locking-and-lifetime)).

- **Display admission remains separate.** The writer check permits an `-EIO` writer, but
  GTT, source epoch, owner and store checks can still refuse the show ([display](display.md)).
  An engine wedge or an MSVDX HOLD leaves the source epoch as it is, so the display stays
  usable.

    A loss of the SGX source itself (an SGX event no job owns, a held gma500 GEM object, a
    failed system sleep, removal) makes the source epoch refuse display stores
    (`poulsback_display_enter`): a new owner gets `-ESTALE`, and a store through an existing one
    fails and holds it, the console's return included, so the plane keeps the last image shown. One
    store remains: after a drained removal alone, gma500's unpin still unmaps its object
    ([source epoch](memory.md#the-source-epoch)).

### Deciding the loss

A timeout checks the scheduler's finished fence and the engine completion fence under the SGX
interrupt lock before declaring loss. A completion that has already signalled owns its outcome.

- A 2D job still waiting behind TA is also a timeout exception: it remains pending without
  resubmission.
- So is a job whose `run_job` still waits for a recovery in progress, the power lock or the
  SGX's wake (a recovery's restore can wait there too): it is not on the GPU, stays
  pending and the scheduler's timer (one per scheduler) runs again. drm_sched arms the
  timer before `run_job`, so without this a slow wake would read as a loss, and with the
  island off no recovery takes it (a HOLD).

    After a wake or a recovery while the job waited (its own wake, or another scheduler's job's
    while it waited for the power lock) the timer starts over, so the job's 2 s count from its
    arrival, as a 2D job's from its start.

- From [Linux 6.12](../../development/building.md#kernel-series) on, the timer also starts over
  whenever another job of the scheduler starts. A job that hangs is then judged 2 s after the last
  start behind it. New starts end when the scheduler's credits are used, so a hang is normally found
  within 2 s for each credit: 54 s for 3D and 8 s for 2D (calculated, not measured). A job of a
  space a recovery held fails as it starts and gives its credit back at once, so such a space
  submits nothing more ([recovery](#recovery)); each job it queued before can still start the timer
  over once.

- A chained TA wait rechecks its chain identity, engine state and current TA owner.
- Host-fed 2D, TA and raster kicks and guarded split-scene register and cache operations check
  readiness under the lock that records loss. An earlier poll alone does not authorize a later
  write.

#### A core without a fault event

On a core whose BIF raises no event for a fault (SGX545) the job that faulted ends all the same, runs
into its timeout or into the bound of a wait. There the end of every raster, of a partial render too, the
end of a scene drawn whole after its limit went up, and every loss first read `BIF_INT_STAT`. A requester's
bit makes a loss of it, a BIF fault with `-EFAULT`, the lines of a fault in dmesg and a count in debugfs
(`faults`), and the recovery takes it whatever reported the loss. The error that was reported first
stands in dmesg.

So that a fault does not cost 2 s, the 3D scheduler's timer comes every 100 ms there. A look that finds
a requester's bit loses the job at once. Any other puts it back, as a spurious timeout, until the job's
2 s are over: 2.0 to 2.1 s from the moment it became the oldest one in the engine, or from its arrival
if `run_job` waited for a wake. A look is no progress for the [drain](engine.md#teardown), and a job
that ends within 100 ms meets none.

Every look also reads `EVENT_STATUS`. If it finds an event the host enabled, it first waits 1 to 2 ms
without the engine's lock, because the event's handler may be waiting for that lock. An event that is
gone then was not missed and gives the job no more time. One that still stands after the job's 2 s,
with no fault, counts as one that raised no interrupt: the timeout says so in dmesg, counts it
(`irqs_missed`), serves the event as the interrupt would and leaves the job another 2 s, six times at
most for a job and for each part of a split scene. With the microkernel the host enables fewer
events: one that the microkernel should have taken is not served this way, and the timeout is a loss.
The microkernel's own event (`EV_SW_EVENT`) is served at the next look, not only after the 2 s. It
counts in `irqs_missed`, too, but takes nothing from the job's six events or its time.

Scene, SPM and microkernel changes that SGX may read are ordered against the loss decision.
No guarded store follows HOLD, though a flush of earlier stores may finish. A completion that
wedges does not route the next job.

Video-only HOLD holds the decoder's current and, when retained, previous address spaces
rather than freezing every SGX space; [video ownership](../video/va-driver.md#ownership-and-error-handling)
explains its separate retention.

The [lifetime diagram](../../architecture/lifetime.md) separates pre-publication refusal,
completion and HOLD after possible execution.

Debugfs's `lost` line counts the held jobs and what the freeze kept.

## UAPI and clients

This section lists the driver's ioctls, the rules all of them share and what each return code
from a submission means.

Public headers are in `include/uapi/poulsback`; the driver's ioctl table
(`psb_ioctls`) is in [psb_drv.c](../../../kernel/gma500/psb_drv.c).

- Every request carries its header's ABI number in `abi`: 1 in the buffer-object and execution
  headers, 2 in the video header. The kernel refuses a mismatch: kernel and userspace come from
  one release, with no compatibility promise before upstream submission
  ([versions](../../reference/uapi.md#versions-and-feature-bits)).
- Layouts, reserved fields and ioctl numbers are versioned, and a change does not reinterpret an
  old wire format.
- All fifteen ioctls are allowed on the render node; the driver slots not listed are unassigned.
- The client is Mesa's winsys ([engine frames](../mesa/frames.md#engine-frames)).

| Driver slot | Interface |
| --- | --- |
| 46–47 | [Buffer objects](memory.md#buffer-objects-and-per-file-address-spaces): `BO_CREATE` (size, placement, class → handle, VA, mmap offset) and `BO_INFO` (a handle's size, placement, class, VA in this file, mmap offset, and `features`: `POULSBACK_BO_FEATURE_DISPLAY_WAIT` when slot 56 exists, `POULSBACK_BO_FEATURE_NOSTORE_SPLIT` when `SUBMIT` splits a job without store bits, `POULSBACK_BO_FEATURE_2D_VIEW` when `BO_CREATE` takes `VIEW_2D`, `POULSBACK_BO_FEATURE_CODE_WRITE` when slot 57 exists, `POULSBACK_BO_FEATURE_2D_TURN` when `SUBMIT_2D` takes turned copies, `POULSBACK_BO_FEATURE_2D_OVER` when it takes Overs, `POULSBACK_BO_FEATURE_CONTEXT_STATUS` when slot 60 exists); `poulsback_bo_uapi.h` ABI 1 |
| 48–49 | [Execution contexts](engine.md#p3-engine): `CONTEXT_CREATE` (→ handle; the first in a boot brings the engine up) and `CONTEXT_DESTROY`; `poulsback_exec_uapi.h` ABI 1 |
| 50 | `SUBMIT`: one TA → 3D job (context, size, BO list, TA and raster table registers, in/out syncobjs); `poulsback_exec_uapi.h` ABI 1 |
| 51 | `DISPLAY_INFO`: query eligible current primary geometry and its actual pitch; the output format is XRGB8888, including for an eligible ARGB8888 primary. Output and reserved fields must be zero on input. It reads software state under CRTC and primary locks; see [query selection and limits](../../reference/uapi.md#buffer-and-display-requests). Mesa uses the query for scanout-bound allocation ([graphics](../mesa/index.md#owned-image-client)); `poulsback_bo_uapi.h` ABI 1 |
| 52 | `SUBMIT_2D`: up to 256 fills, copies and Overs over 16 surfaces and 16 BOs on a context's 2D entity (context, BO list, surfaces, operations, in/out syncobjs), encoded by the kernel ([2D jobs](engine.md#p3-engine)); `poulsback_exec_uapi.h` ABI 1 |
| 53 | `CONTEXT_FENCE`: replace a caller-owned syncobj with a fence covering every job published on the named context before the snapshot; `poulsback_exec_uapi.h` ABI 1 |
| 54–55 | [Video](../video/va-driver.md#hardware-decode-path): `VIDEO_INFO` (MSVDX availability, hardware revision, the booted firmware's codecs, stride buckets and telemetry counters) and `VIDEO_SUBMIT` (one picture: its render messages in a command BO, the BO list, an 8-bit codec context, in/out syncobjs); `poulsback_video_uapi.h` ABI 2 |
| 56 | `BO_DISPLAY_WAIT`: wait, with a relative limit, until no display plane reads a BO (its display pin, a typed primary's image until it retires, an overlay image until the load that replaced it is done); no modeset lock ([display](overlay.md#overlay-plane)); `poulsback_bo_uapi.h` ABI 1 |
| 57 | `BO_CODE_WRITE`: copy shader code into a CODE BO after [checking it](memory.md#checked-code) (handle, offset, size, user pointer → the refused instruction's offset and high word); `poulsback_bo_uapi.h` ABI 1 |
| 58 | `BO_BUDGET`: the limit of ordinary buffers and scenes and the room left in it, in bytes ([backing budget](memory.md#backing-budget)); `poulsback_bo_uapi.h` ABI 1 |
| 59 | [`GPU_INFO`](../../reference/uapi.md#gpu_info): the core, its revision and whether it has an engine and a 2D core, from the [core profile](../../architecture/gpu-cores.md#the-core-profile); `poulsback_exec_uapi.h`, a version of its own (`POULSBACK_GPU_INFO_ABI`) |
| 60 | [`CONTEXT_STATUS`](#context-status): the numbers up to which a context's 3D and 2D jobs have all ended, and whether one failed; `poulsback_exec_uapi.h` ABI 1 |

### Context fences

`CONTEXT_FENCE` takes the context's publication lock to establish its boundary
across both scheduler entities.

- Its fence signals only after all earlier jobs finish.
- It retains the first earlier error for the life of that context, including an error that
  finished before the snapshot.
- An empty context gives a signalled success fence.
- Invalid input, lookup failure or allocation failure leaves the syncobj unchanged.

The resulting syncobj can be exported as a sync_file with the DRM syncobj helpers. The
outstanding-fence list and its completion callbacks retain the job's ordinary HOLD and resource
rules.

### Context status

`CONTEXT_STATUS` tells a client in one call which of a context's jobs have ended. It waits for
nothing, makes no fence and no descriptor, and changes nothing.

- The publication lock orders a context's pushes, and `poulsback_exec_ctx_track` numbers each job
  there, 3D and 2D jobs apart, from 1. A refused submission takes no number, so a client that counts
  its queued jobs has the same numbers.
- A kind's answer is the last number up to which every job of it has ended. After a loss a younger
  job can end before an older one; it counts once the older one has ended too.
- `error` is an error that `CONTEXT_FENCE` would report, and an ended job's shows even while an older
  job runs. Once a job has failed it is never 0 again, but whose error it is can change until the
  callbacks of all ended jobs have run.
- A fence is signalled before its callback takes its job off the context's list, so the handler looks
  at each listed fence. A wait that has just returned can still come before the job's number: then
  the job's own fence tells its result.

### Submission results

`SUBMIT` and `SUBMIT_2D` queue their job exactly when their handler returns 0.
Every check, lookup and allocation, including the done fence's memory and a
first use's scene, comes before the job is armed, and nothing after arming can
fail.

- A handler failure adds no job fence to reservations and leaves syncobjs untouched; an
  existing HOLD or concurrent loss can still retain storage.
- At the syscall boundary `EFAULT` can also be copy-out after queueing.
- After queueing, an `EIO` fence can mean the job started or partly executed before loss, or
  reached an already lost engine without starting. Fence completion alone does not release held
  storage ([the loss](#the-loss)).
- An admitted job blocked on an unresolved scheduler dependency can remain pending after loss
  until that dependency resolves; a fence is not guaranteed to signal immediately merely because
  the engine wedged.

| Return | Class | Queued | Client |
| --- | --- | --- | --- |
| 0 | queued | yes | a supplied out-syncobj holds the job's fence |
| `ENOSPC`, `ENOMEM` | capacity: the BO budget (after the kernel's reclaim wait) or all 64 scene slots; kernel memory | no | flush or split, then retry; never a stop |
| `ENOSPC` | a job that may split and cuts the draw mask, but names no [mask scratch](engine.md#the-draw-mask-across-partial-renders) | no | submit it with a scratch; the same request fails again |
| `EINTR`, `EAGAIN` | interrupted | no | repeat the same request |
| `EINVAL`, `ENOENT` | invalid request, a [CODE BO](memory.md#checked-code) listed `WRITE` included, or handle | no | a client error; the context continues |
| `EOPNOTSUPP` | `SUBMIT_2D` refusal | no | a CPU route may take it |
| `ENODEV`, `EBUSY` | engine unavailable (device removed or SGX source closed) | no | no acceleration on this device; the return alone does not establish prior GPU state |
| `EIO` | the loss, or a recovery held the file's address space | no | lost until reboot; after a recovery a newly opened device file works |
| `EFAULT` | an unreadable request pointer, or DRM's copy-out of the arguments after queueing | maybe | treat as possibly queued |
| any other | not part of the contract | maybe | treat as possibly queued |

Capacity has one waiting layer and one retrying layer:

- **The kernel waits.** The kernel's BO budget waits up to `BO_RECLAIM_MS` for released jobs
  before it refuses ([memory](memory.md#memory-locking-and-lifetime)), except for a `BO_CREATE`
  with `POULSBACK_BO_NO_WAIT`, whose caller waits for its own work first. It never retries a
  request.
- **The client retries.** It flushes or splits what it holds, gives back the storage it keeps idle,
  then submits again, once, and passes the refusal on when that frees nothing.

`CONTEXT_CREATE` returns `ENOSPC` at 64 contexts in a file, creating nothing. This is a refused
request (counted; a dmesg line only with the submit debug category, 0x08), since a client may ask
for contexts until one is refused (dEQP-EGL multicontext).
