# Shared memory bus and video decode

The CPU, the SGX cores, the display and the MSVDX video decoder all read and write the same DRAM.
This page describes what the chip lets software control in that sharing, how video decode fails when
the memory system is busy (MSVDX `INTERRUPT_STATUS` bit 26), how the driver recovers, and what is
known to change the rate.

The [MSVDX firmware](video-firmware.md) page owns the firmware's error handling, and [video
decode](../internals/video/va-driver.md#completion-recovery-and-hold) owns the kernel's recovery.

Each statement is marked by its basis:

- **datasheet** (a public Intel datasheet, by section);
- **source** (this repository's code);
- **observed** (measured with this driver's firmware on the named boards);
- **vendor firmware** (measured with the vendor's MSVDX image, which this driver does not load,
  under our kernel, evidence class B in [methods](../re/methods.md#evidence-classes));
- **inference** (a consequence we draw);
- **hypothesis** (a proposed mechanism and the observation that would test it).

## One memory controller, in arrival order

**Datasheet, Poulsbo.** The SCH (US15W) has one memory controller with one DDR2 channel.

- At a 100 or 133 MHz FSB it runs DDR2-400 or DDR2-533, with a peak of 3.2 or 4.2 GB/s (SCH
  datasheet 319537, §8.1.1).
- The controller works on at most two requests at a time. It may issue page activates and precharges
  for the later request early, but it serves reads and writes in the order the controller received
  them (§8.1.2).
- The datasheet describes isochronous traffic and a second virtual channel (VC1) for the HD Audio
  controller only (§6.1, §10.2).
- The graphics function (device 2) lists MSI, vendor and power-management capabilities and no
  virtual channel (§9.4).

**Datasheet, Oak Trail.** The Atom Z6xx has one 32-bit DDR2-800 channel with proactive page
closing (Z6xx datasheet 325310, §1.2.1); that is a computed peak of 3.2 GB/s. The public
datasheet does not describe request scheduling or a priority class. This page assumes that Oak
Trail behaves like Poulsbo there; it is not measured.

**What that means for software (inference).** The controller offers no requester priority and no
isochronous class for graphics or video. Nothing the driver writes can move MSVDX requests ahead
of SGX, CPU or display requests at the controller. Decode latency under load can improve only if
the other requesters ask for less, or if the decoder issues fewer requests in its busiest
moments.

## Arbitration above the controller

**Display FIFO and SGX priority, Poulsbo (source, observed).** `DSPARB` splits the display FIFO
between the planes, and `G_DEBUG` bit 11 sets how SGX and display fetches share the bus. The
driver writes both on Poulsbo; with them, an overlay underrun under memory load on the
[VAIO P](../devices/umpc/sony-vaio-p-gen-2.md#display) went away.
[Poulsbo display FIFO](display.md#poulsbo-display-fifo) owns the values and their evidence. They
protect scanout; they do not favour decode.

On a [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#video), under the XFCE load described
[below](#reproduce-and-measure), bit 11 showed no clear effect on the bit-26 rate: 4 and 4 events
per load run with it (one run cut short), 11, 9 and 4 without it, and 6 against 5 in another pair.
The samples are too small to show one.

**Display FIFO, Oak Trail (source, observed).** The driver uses its own split instead of gma500's
(`DSPARB` `0x3fff` with one pipe, `0x3fbf` with pipe B running; [Oak Trail display
FIFO](display.md#oak-trail-display-fifo)).

On the [Q550/C](../devices/tablets/fujitsu-stylistic-q550.md#display) with one pipe, the display FIFO
registers read back the driver's values, `DSPCHICKENBIT` reads `0xc040`, `MI_ARB_STATE` `0x4` and
`G_DEBUG` `0x0f000000`; the driver does not write `G_DEBUG` there.

The driver programs no display-versus-SGX priority on Oak Trail either: it only saves and restores
`MRST_PERF_MODE` (`0x20F4`) across suspend and only reads the message bus. Whether the chip has such
a control is not established by our evidence; any it has stays as the platform firmware set it.

**SGX limits (source).** `DMS_CTRL` bounds how many pixel partitions and pixel tasks the SGX
data master keeps in flight; [platforms](platforms.md#graphics-identity) has the driver's value.
The bootstrap also writes the SGX memory-interface arbitration word (`0x0ca0`) once, as `0xc07c`,
the default of EMGD's open kernel module: page size 12, best count 7 and TTE threshold 12 by the
field names of its headers.

**Decoder MMU (observed).** On the Dell, changing the decoder MMU's `MMU_CONTROL1` from its reset
value changed nothing measurable: 29 against 27 bit-26 events in 18 composited plays per arm. The
driver keeps the reset value.

## MSVDX bit 26: MTX command timeout

`INTERRUPT_STATUS` bit 26 is the MTX command timeout (`CR_MTX_COMMAND_TIMEOUT_IRQ` in the open
`msvdx_core_regs_io2.h`). The [firmware page](video-firmware.md#slice-engine) explains why no
timer register can be tuned and how the error set ends the job.

The decoder's MMU serves four requesters, the DMA controller, VEC, VDMC and VDEB (`MMU_CONTROL0`
has a bypass and a flow-rate field for each). The MTX is not one of them: its commands travel only
on the decoder's register bus, to those units, the command window or the core registers. The core
registers, including `INTERRUPT_STATUS`, have no memory port.

### What the firmware and kernel report

**Source.** The firmware tests the error set at five waits: the slice engine's event poll, the
codec-change poll, the pending slice's resolve, and the RENDEC flush after a token push and at the
front end's end of slice. An error ends a flush wait early, and the next of the three polls ends the
job. It tests it in no other wait (DMA, the shift register, a port's room or data, a RENDEC ready to
flush, the flush of a context restore), nor while the control stream writes registers. The bit stays
set until cleared, so it shows at the next of the five after it rose.

**Source.** On the fatal path the firmware sends CMD_FAILED with the status masked to the error set,
then HW_PANIC with reason 9 (`CTRL_E_DECODE`), info 0 and the same status, and parks.

A bit-26 event looks like this in the kernel log (Dell, a 68-slice 1080p MPEG-2 picture):

```text
MSVDX CMD_FAILED fence=0x000007b3 irq=0x04000000 msg=8/68 mtx=40/88 host=36/39
MSVDX firmware panic reason=9 info=0x000000 status=0x04000000 ...
```

| Field | Meaning |
| --- | --- |
| `fence` | The job's fence; one job is one picture. |
| `irq` | The status word of the reply. After an error of the set: that word masked to the set, as the poll that ended the job saw it, not a fresh register read. After any other failure: the whole register, read for the reply. `0x04000000` is bit 26 alone. |
| `msg=a/b` | The kernel's feed cursor and the picture's envelope count. The kernel keeps at most 16 envelopes queued (8 in the example), so `a` only bounds the failing envelope: 16 means one of the first 16. |
| `mtx=rd/wr` | The to-MTX ring's read and write word indices. The firmware moves `rd` when it takes an envelope, before decoding it. An MPEG-2 render envelope is 8 words. |
| `host=rd/wr` | The to-host ring after the CMD_FAILED was read; 3 unread words are the HW_PANIC behind it. |

In the example, `wr - rd` is 48 words: 6 of the 8 fed envelopes are unread, so the firmware had
taken two and **detected** the bit while handling the second render (slice 2, macroblock row 1).
That is where the bit was seen, not necessarily what raised it.

Under [slice overlap](video-firmware.md#slice-overlap) slice 1's back end can still be running while
slice 2's control stream is written, and the control stream itself is not checked. The cause can lie
in either.

With the [resubmit](#recovery-resubmit-the-picture), the panic line of a resubmitted picture ends
`reset and resubmit the picture (codec=...)`, and an `MSVDX resubmit` line follows when the replay
ends.

### Observations

All counts are on the named boards; a load run is one run of the load described
in [reproduce and measure](#reproduce-and-measure). The load runs counted here had six plays of 450
frames: H.264 720p and 1080p, H.264 720p copy-back, MPEG-2 720p, MPEG-2 720p copy-back and
MPEG-2 1080p.

- **Load-gated by compositing.** Dell, same clips and driver: 86 events in 5 load runs with xfwm4
  compositing on (15 to 21 per load run; about 1 in 60 MPEG-2 pictures, 86 of 5,228), none in 5 load
  runs with compositing off.

    A second set of load runs showed the same split on the Dell (27 events in 18 composited plays)
    and the LOOX (18 in 18), and none in 42 uncomposited plays on each.

- **Decode slows under the compositor.** On the Dell the median decoder busy time per picture
  rose with compositing on: MPEG-2 1080p from 15.2 to 30.2 ms, MPEG-2 720p from 6.2 to 17.1 ms,
  H.264 1080p from 20.2 to 33.0 ms.
- **Mostly MPEG-2.** In nine recorded load runs, 62 of 65 events were MPEG-2. In the five composited
  Dell load runs above, the H.264 plays (6,750 pictures) had none.

    Each slice is one render envelope, and the MPEG-2 clips have one slice per macroblock row (45 at
    720p, 68 at 1080p). In three load runs with added H.264 clips, 4 single-envelope H.264 pictures
    hit bit 26: 3 in the added clips and 1 in a clip that had shown none before.

- **Detected early in the picture.** Of 31 events on 1080p MPEG-2, 14 were detected in slices 1–2
  (2.9 % of the slices), 26 in slices 1–16 and none after slice 30. Of 31 on 720p MPEG-2, 9 were
  in slices 1–2 and 22 in slices 1–16.
- **Not tied to content.** Fences, clips and slices differ between events. The same clip on the
  same tree and board passes on another run. The two events examined frame by frame were both on
  B-pictures, which can fetch two references per macroblock; two cases support no rate claim.
- **A higher rate beside faster SGX composition.** On the Dell the composited rate is 10–25 events
  per load run, median 17 and mean 16.9 (16 runs), and was 5–8 (3 runs) with a driver that
  composites more slowly; other differences between the two are not excluded.

    One change that made composition faster and touched no video code raised MPEG-2 1080p decode
    time under the compositor from about 27 to about 30 ms per picture.

- **Rare without a compositor.** In 57 bare-X performance runs (mpv with GPU output, about
  36,000 MPEG-2 1080p pictures) two pictures failed: one on the Dell in the copy-back play, one on
  the Q550/C at 1080p60, the two heaviest memory loads of that set.
- **Memory back-pressure at the event.** The reset that follows an event (0.2 to 1.4 ms later)
  pauses the decoder MMU and drains its reads. At 11 of 45 such resets on the Dell and LOOX, 2 to 8
  reads were still outstanding; 8 of them took 42 to 184 µs to drain, the other 3 took 1 to 2 µs.

    `MMU_MEM_REQ` counts outstanding reads only (`CR_MEM_REQ_STAT_READS`); writes still in flight do
    not show in it, so a count of 0 does not exclude back-pressure.

- **Normal load around it.** Around a failure, the 3D job count and dropped frames matched the
  same step on a run that passed.
- **The vendor firmware failed the same way (vendor firmware).** Under the same composited load on
  the Dell, our firmware failed 8 pictures in 6 plays and the vendor firmware 6 in 6 (that run ended
  early in the [RENDEC-base HOLD](#hypothesis-and-confidence) described below). It stopped with the
  same CMD_FAILED and HW_PANIC sequence and did not retry.

    These counts cannot rank the two firmwares: the 95 % interval of the rate ratio is about 0.4 to
    4.7.

- **Oak Trail too.** The Q550/C has shown bit 26 under labwc and at 1080p60 without a
  compositor. Its composited rate has not been measured against Poulsbo's.

Three recorded S3 cases on the Dell give the time scale. Each followed an event's HW_PANIC, so the
firmware had parked and the MTX issued no commands.

In each, the sibling SYS command timeout (bit 24) rose around a host read of a VEC RENDEC register
that returned 0, and the SYS read timeout (bit 25) stayed clear, so a command timeout also covers a
read's request phase (inference).

- In one, the next read of that register took about 8 µs against about 1 µs for a core register and
  returned the programmed value; core reads stayed fast meanwhile.
- In another, two reads 20 µs apart returned 0 and the third the programmed value.

The VEC's register port can thus refuse transactions for microseconds to tens of microseconds; bits
24 and 26 mark a register-bus transaction held that long, not milliseconds (hypothesis).

### Hypothesis and confidence

**Hypothesis.** An MTX command on the decoder's internal register bus waits on a decoder unit
that is stalled behind memory requests, and the bus times out. Contention with SGX raster
traffic sets the rate.

- **High confidence** that memory contention with SGX drives the rate: the compositing gate, the
  doubled decode time, the rise with faster SGX and the vendor firmware's identical failure.
  The reads still outstanding at some resets fit it.
- **Observed in part:** our own request pattern at picture start adds to it. Loading the MPEG-2
  VLC tables once per context instead of per slice lowered the rate by about a third; a pause
  in the firmware's status polling and no early return for the first slice did not
  ([levers](#levers)).
- **Not shown:** which transaction times out. A record of the wait site, the
  slice state, whether a slice was pending and whether the first status read already saw the bit
  would separate slice 1's back end from slice 2's control stream.

**Narrower hypothesis: the VEC's register port.** The transaction that times out is an MTX access to
a VEC register while the VEC waits for memory ([HW-MSVDX-H004](../re/register.md#hw-msvdx-h004)).
What speaks for it:

- **Source.** The firmware polls VEC registers exactly while the VEC waits for memory. It reads
  `RENDEC_STATUS` in a loop until the RENDEC has written its data out, after every token push and at
  every front-end end of slice, and it reads the shift-register response in a loop while the first
  bitstream words arrive. An async MPEG-2 slice makes at least 19 VEC reads and 17 VEC writes
  besides its control stream's (counted on the host model, where every wait ends at once). The
  firmware's event waits read only the core block's `INTERRUPT_STATUS`.
- **Observed.** In the three S3 cases above the VEC refused the host's reads with the MTX parked; in the
  one where core reads were timed, those stayed fast.

What does not settle it:

- **The slice count.** An MPEG-2 1080p picture repeats these accesses 68 times, a single-slice H.264
  picture makes them once, which would explain why the events are mostly MPEG-2. But they are not
  spread evenly over the slices: in the small set above they cluster in the first 16, and single-slice
  H.264 pictures were hit too. So no rate per slice can be derived from these counts.
- **The status-polling pause.** The one that showed no gain was in the event wait, which reads the core
  block.

**Main alternative: the control stream's own transfers.** The slice's control stream and its tables
arrive by DMA, and the MTX writes the VEC registers that stream names. Loading the MPEG-2 tables once
per context removed that DMA from every later slice and about a third of the events with it
([levers](#levers)), which speaks for the transfers, or for the writes that queue behind them.

What would test it, cheapest first; all but the first need composited load runs on a board:

| Test | Supports the hypothesis | Contradicts it |
| --- | --- | --- |
| The slice of each event, from the `msg=` and `mtx=` fields the driver logs already. They name the slice, not the step inside it | Events spread like the slices that wait longest for memory | Events that follow slice 1 or 2 whatever the slices hold |
| H.264 cut into 68 slices per 1080p picture, beside the MPEG-2 clip | Events per slice near MPEG-2's | Still none or almost none over a comparable number of slices |
| A record of the first status read that shows the bit, with a status read after each step of the slice, sent in the HW_PANIC information word, which is zero for this reason | Mostly the flush waits, the shift-register waits or a step that writes the VEC | Mostly the event wait, with no VEC access since the last clean read |
| A pause between the reads of the flush and shift-register waits only | Fewer events | No change, with the record above still naming those waits |

If a flush wait's read is what times out, the read has no side effect and could be repeated in place
instead of resubmitting the picture. Such a read returns 0, as the host's did, and 0 also means a
finished flush: today the bit ends the picture at the next event wait before that matters.

**Second hypothesis: a time window, not a slice number.** The events may cluster because composition
starts at a fixed phase of the picture ([HW-MSVDX-H005](../re/register.md#hw-msvdx-h005)). None
after slice 30 of 68, in the 31 events above, and a replay's failures in its first burst fit such a
window of several milliseconds. The set is small: in a larger one, of mixed clips and firmware, more
than half of the events were in slice 9 or later.
The second replay, after a 5 ms pause, has too few cases to say whether the pause helps.

The kernel can test it without a firmware change: record the time from the job's feed and from the last
SGX start to each event, on clips whose time per slice differs several times over. 720p and 1080p
MPEG-2 do not: a slice takes about 0.4 ms in both under the compositor. Events that keep their time
after the SGX start while their slice number moves support it; events that keep their slice number
contradict it. If it holds, a short delay of the job's start is a lever.

A RENDEC base register read as zero while bit 24 rises after such an event is, by the same
hypothesis ([HW-MSVDX-H002](../re/register.md#hw-msvdx-h002)), the host-port side of the same stall:
a host read that timed out, not lost state. Every recorded case read the programmed value again
later with no writer in between.

The driver does not depend on that cause: [S3](video-firmware.md#failures-and-safety) re-reads the
register; before a reload's reset it reads it again after the reset's read drain; it holds on any
outcome its rule does not admit.

A read after the drain that returns another value, or 0 without bit 24, would contradict the
hypothesis; `s3_reread_recovered`, `s3_drain_reread_recovered` and `s3_unreadable_reset` count the
outcomes that fit it.

## Recovery: resubmit the picture

The kernel resubmits a picture that bit 26 alone ended (any MPEG-2 job, or an H.264, VC-1 or MPEG-4
job that starts its picture), up to twice, the second time 5 ms after the failure ([conditions and
counters](../internals/video/va-driver.md#completion-recovery-and-hold)).

The kernel replays the whole picture, not the failed slice: the reset clears the decoder's units,
the first slice carries the picture's address defaults and VLC tables, and with slice overlap the
previous slice may not have finished.

A replay from the first envelope, after a RENDEC wipe, rebuilds all of it. The resubmit hides the
failure from the player; it does not lower the rate.

**Observed result (composited load runs).**

- A replay that fails again does so in its first burst, within about 1 ms of the reset and feed,
  more often at 1080p than a first attempt, so a failed replay seems tied to the picture or to the
  state just after the reset.
- After both resubmits, 2 % of resubmitted pictures still failed on the
  [Dell](../devices/netbooks/dell-inspiron-1210.md#video) and 1 % on the
  [LOOX](../devices/umpc/fujitsu-loox-u-c50n.md#video); one resubmit alone left 7 % and 4 %.
- A completed resubmit costs a median of about 35 ms on the Dell and 30 ms on the LOOX (recorded as
  `video.msvdx.bit26-resubmit` in [Device metrics](../development/device-metrics.md)), about one
  frame period
  at 30 fps, and mpv dropped no more frames around the events than without the resubmit.
- The copy-back play stays on hardware decode for the whole file.

The first job after a resubmit's reset can stall on its first DMA, sometimes with an MMU fault on
its command page and no MSVDX interrupt; the kernel then services the pending status from the job
timeout or the post-reset watch (a fault fails that picture and resets again), and a stall the
firmware reports as an expired DMA wait with a job active is a HOLD. That class followed about 1 %
of resets.

The reset pauses and drains the decoder MMU before it stops the DMA channels
([S4](video-firmware.md#failures-and-safety)); why that order should prevent the stall is an [open
item](video-firmware.md#open-items) of the firmware page.

## Levers

What could change the rate, and what is known of each. Only the VLC table load is in the driver
for this purpose.

| Lever | What is known | Cost or risk |
| --- | --- | --- |
| Firmware status polling | **Observed: no gain.** Our slice engine reads `INTERRUPT_STATUS` in a tight loop while it waits. A pause between those reads did not lower the rate on the Dell or the LOOX. | Waiting on the MTX interrupt instead: not measured. |
| MPEG-2 VLC tables per slice | **Observed: about a third fewer events.** Loading the VLC tables once per context (`CONDITIONAL_SKIP`, as H.264 does) instead of on every slice (68 table transfers per 1080p picture) lowered the events per 1,000 MPEG-2 pictures by 29 % on the Dell and 34 % on the LOOX, with no change in decode time per picture. | In place ([VA driver](../internals/video/va-driver.md)). |
| Pause between the firmware's VEC reads | **Not measured.** The flush and shift-register waits read VEC registers in a tight loop while the VEC waits for memory; the [narrower hypothesis](#hypothesis-and-confidence) predicts fewer events with a pause there. | A longer wait per slice, up to one pause per flush. |
| No early return for the first slice | **Observed: no gain.** Slice overlap lets slice 1's back end run while slice 2's control stream is written, where most events are detected. Disabling the early return for a picture's first slice did not lower the rate. | — |
| SGX pixel-task cap while decoding | **Source.** Fewer pixel tasks or partitions in `DMS_CTRL` while a decode job runs would bound SGX's outstanding memory traffic (hypothesis). | Slower composition during decode. |
| Holding SGX starts during the first slices | **Hypothesis.** Full exclusion cannot fit: at 1080p30 on the Dell, decode (25–30 ms per picture) and composition (about 26 ms) together exceed the 33 ms frame. A short window at picture start might. | Cross-engine scheduling. |
| Per-job decoder TLB invalidate | **Source.** Each job binds the other of two page-directory sets and its command pages at the same virtual address, then invalidates the decoder's translations, so slice 1 walks page tables cold. The directory changes on every job by design, so skipping the invalidate would use stale translations. | Needs another scheme than two alternating directory sets. |
| `G_DEBUG` bit 11 | **Observed:** no clear drop in a small sample ([above](#arbitration-above-the-controller)). | Set on Poulsbo for the display anyway. |
| Decoder `MMU_CONTROL1` | **Observed:** no change ([above](#arbitration-above-the-controller)). | — |

**How to judge a lever.** Alternate composited load runs with and without the one change on the same
board, at least three of each: at about 17 events per load run on the Dell, three give about 50
events, enough to see a halving.

Check that the change ran (a register read-back or a counter), that decode and composited frame
times hold, and that decoded output stays bit-exact. Count events with `retries`, in clips other
than VC-1, whose own decode errors it counts too; `failed` counts only pictures that no resubmit
saved.

## Reproduce and measure

1. Use a Poulsbo board (the Dell shows the highest rate) with XFCE and xfwm4 compositing on, the
   stock setting ([desktops](../using/desktops.md)).
2. Play MPEG-2 1080p30 and 720p30 clips fullscreen with mpv on VA-API, both zero-copy
   (`--hwdec=vaapi`) and copy-back (`--hwdec=vaapi-copy`); H.264 plays of the same length serve
   as a control. The load runs on this page play 450-frame clips of both codecs at 720p and
   1080p, zero-copy and copy-back.
3. Repeat with compositing off. Expect none or almost none: bare X has shown a few events at
   1080p (about 2 in 36,000 pictures in the performance runs).
4. Count the events:

    ```sh
    sudo dmesg | grep -c 'MSVDX CMD_FAILED.*irq=0x04000000'
    ```

    Count the resubmitted pictures:

    ```sh
    sudo dmesg | grep -c 'MSVDX resubmit'
    ```

    Read the counters:

    ```sh
    sudo cat /sys/kernel/debug/dri/0/poulsback_video
    ```

    Use the card's DRM debugfs directory if it is not `dri/0`.

    - `completed`, `failed` and `resets` count pictures and resets;
    - `retries` counts resubmits and `retry_again` those after a picture's first;
    - `retry_ok` and `retry_failed` count resubmitted pictures;
    - `retry_storms` counts refusals.

    The `MSVDX resubmit` line is one per resubmitted picture, whether it then completed or failed.
    The log lines are rate-limited and can undercount a burst. `retries` is exact, but counts the
    resubmits of every codec, those after a VC-1 decode error too, and no event that was not
    resubmitted: a picture's third failure, a refusal by the storm guard (`retry_storms`), or a later
    part of a split picture.

    `busy_ns` divided by `completed` is the decoder's busy time per picture (the `video.*` keys of
    [run metrics](../internals/kernel/diagnostics.md#run-metrics) carry the same counts). mpv's own
    dropped-frame counts show the visible cost.

    A status the kernel found pending with no interrupt logs
    `pending without an interrupt; serviced` (job timeout) or
    `fault serviced by the post-reset watch`. `irq_missed` counts both, and also what the watch
    serviced without a fault, which has no log line.

5. Decode each event's position from its `msg` and `mtx` fields as
   [above](#what-the-firmware-and-kernel-report).

On the Dell, expect 10–25 events per load run (median 17), almost all in
MPEG-2 plays, and none or almost none with compositing off.

## Open items

| Item | What would settle it |
| --- | --- |
| Which transaction times out; a VEC register access (hypothesis) | The tests listed under [hypothesis](#hypothesis-and-confidence) |
| Whether the events follow the time since composition started (hypothesis) | Event times against the last SGX start, on clips with very different times per slice |
| The remaining levers' effects | The comparison described under [levers](#levers), one lever at a time |
| The post-reset first-DMA stall (about 1 % of resets, a HOLD) | The rate of that stall with the drain-first reset; the mechanism is a [firmware-page open item](video-firmware.md#open-items) |
| Oak Trail bit-26 rate | The composited load on the Q550/C |
| A RENDEC base read as zero is a timed-out read (hypothesis) | The reads after the reset's read drain ([above](#hypothesis-and-confidence)) |

## How we know this

[Shared controller](../re/register.md#hw-bus-001--one-in-order-memory-controller),
[decode under load](../re/register.md#hw-bus-002--decode-slows-and-fails-under-composited-load),
[bit-26 observations](../re/register.md#hw-msvdx-006) and
[bit-26 mechanism](../re/register.md#hw-msvdx-h002).
