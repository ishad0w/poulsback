# Kernel GPU engine

The execution engine runs every 3D and 2D job on the
[SGX core](../../architecture/gpu-cores.md). It sits between the
render-node ioctls (`SUBMIT`, `SUBMIT_2D`) and the hardware: it checks each job once, builds its
register programs, schedules its passes and handles interrupts, out-of-memory events and faults.

This page describes how the engine claims and powers the GPU, how it brings it up and tears it
down, what a job may contain, how passes overlap, how a scene that runs out of parameter memory
is split, and the resident microkernel.

Terms such as TA, DPM, ISP and USE are in the
[glossary](../../reference/glossary.md#other-terms); [HOLD](../../reference/glossary.md#hold) is
the state the engine enters when a GPU outcome is unknown.

<a id="p3-engine"></a>

## GPU engine

The execution engine (`kernel/engine/`) is the only GPU path. This section follows
the engine's life from claim to unload, then the job types and how they run.

### Claim and unload

The first `CONTEXT_CREATE` claims the SGX through `sgx535_epoch_executor_claim`.
The engine keeps that claim until successful unload. Its own idle power-down
(below) and system sleep keep it; the device has no runtime PM.

- A claim after a failed system sleep or removal closed the source returns `-EBUSY`.
- Bring-up allocates host memory (the microkernel's pages, the DPM pages and tables, the
  work queues, the schedulers) before it writes any SGX register. A refused allocation
  frees what it took, gives the claim back and returns its error (`-ENOMEM` when memory
  ran short); it is not a loss, and the next `CONTEXT_CREATE` tries again. The engine is
  published only after its memory is in place.
- KMS clients do not claim the SGX.
- Probe resets the 2D requester to the private SGX VA base in
  [the memory layout](memory.md#buffer-objects-and-per-file-address-spaces),
  independent of the physical display aperture; bring-up validates that binding.

**Unload runs the teardown.** [System sleep](execution.md#system-sleep) preserves a
drained engine instead. An unload callback cannot reject `rmmod`, so refusal is by
module reference. These hold the module:

- open files, exported BOs and display owners, as usual;
- every hardware fence, from its job's run to its RCU-deferred free. A `sync_file`
  may outlive every file; `psb_exit` runs `rcu_barrier()` before the module text
  goes, so no free that dropped the last reference is still returning;
- the first wedge, for good: a lost engine never tears down, and a reload would
  reset a GPU in an unknown state;
- a bring-up that failed after it wrote a register, likewise.

With none of these, gma500's unload first runs the engine's quiesce, power-down and
free (below), while IRQs are still installed. The binding cannot be removed through
sysfs (`suppress_bind_attrs`).

Probe failures unwind only resources whose initialization completed. The original
firmware GTT control words stay unchanged across system sleep and are restored at
final teardown. When this binding advertised ASLE readiness, teardown withdraws that
readiness before interrupt removal and mailbox drain.

#### HOLD during an unload

A reference taken after the module's exit began stops nothing: the kernel frees the text once the
exit returns. But a decoder in HOLD, a held GEM object or a retained display or overlay leaves the
interrupt handler registered, and an engine that refuses its unload leaves the connectors' I²C
adapters. Each of them takes a reference to the device and one to the module. A GEM object takes its
two when it is held, so it counts also when that happens after the unload has looked for held ones.
`psb_exit` looks for a reference to the module after the driver's removal, and with one it does not
return:

- `rmmod` hangs, the text stays, and the log says `hardware kept at the unload`;
- the exit waits without a lock, so a restart goes its usual way. It cannot be killed, so whoever
  stops all processes first waits for it in vain;
- a system sleep fails, as the waiting task does not freeze.

A forced `rmmod -f` over a reference that is still held ends in the same wait.

### The core outside the engine

`poulsback_sgx.c` programs the SGX while no engine runs on it: at probe, after a power-up and
before a recovery's bring-up. The display side (`kernel/gma500/`) cuts and restores the power
island and routes the interrupt line; it writes no SGX register itself. The table gives SGX535's
values; they come from the [core profile](../../architecture/gpu-cores.md#the-core-profile).

| Step | Writes | When |
| --- | --- | --- |
| Clock gating | `CLKGATECTLOVR` ← 0 on Poulsbo and Tunnel Creek (on Oak Trail it keeps the firmware's value), then `CLKGATECTL` ← `0x00111111`, every unit's clock on | Before the reset, whatever the BIOS or an earlier unload left |
| Reset | BIF banks 0 and no MMU bypass, the BIF paused and a pending fault cleared ([HW-BOOT-005](../../re/register.md)), `SOFT_RESET` `0x7F` for 1 ms, the BIF unpaused, the 2D request base | Probe and every wake |
| Bases | Context 0's directory, `INVALDC`, the PDS and 3D request bases | After the identity check at probe; after the reset on a wake |
| Host events | 2D complete and BIF fault on, or none | With the interrupt handler's installation |

The probe checks `CORE_ID` and `CORE_REVISION` against the profile before it takes the display over,
and leaves the device unbound on any other core.

Context 0's directory is one zeroed page, flushed from the CPU cache because the BIF reads
directories without snooping, and nothing writes it: a request that names no client's address
space faults. Display objects and stolen memory are reachable only through the display GTT. The
unload clears the base before it frees the page.

`poulsback_sgx_service` reads the pending events under the engine's IRQ lock and hands them to the
engine, which acknowledges them. Events that come without an engine are a loss of the
[source](memory.md#the-source-epoch): they are reported and acknowledged here.

### Idle power-down

The engine can power the SGX down when it has been idle for a while.

The module parameter `gpu_idle_off_ms` sets the delay after the last job:

| Value | Effect |
| --- | --- |
| -1 (default) | 1000 ms on Oak Trail, where the island can be cut; never on Poulsbo, Tunnel Creek and Cedar Trail, which have no island the driver can cut; stopping only the clocks there is not measured (a delay set there does nothing, and the kernel log says so once per value) |
| 0 | Never powers the SGX down, for the most performance |
| Above 0 | On Oak Trail the delay in ms; a value below 100 acts as 100 |

The engine powers down when the delay ends and all of these hold:

- no job is in the engine or counted by either scheduler (a job between its slots);
- the power-down's idle readout (below) is clean. An event pending keeps it on
  (`kept_on`);
- no CPU is offline. On Oak Trail the engine holds the island on while a CPU it saw go
  offline is away ([CPU hotplug](#cpu-hotplug)).

Power-down then runs in this order:

1. the engine performs the power-down writes below;
2. gma500 masks the SGX interrupt (the handler then reads no SGX register; a latched
   bit is cleared) and waits out a handler in flight;
3. on Oak Trail, it cuts the island (PUnit `APM_CMD` bits 1:0, confirmed in `APM_STS`).

The next job's `run_job` powers it again under the same lock: island, clock gating,
then the state probe left (BIF, soft reset, requester bases, context 0) and register
programming steps 1-6 below, as at bring-up. The soft reset holds
1 ms twice, and the DPM tables are zeroed; the
[Q550/C page](../../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power) has the wake time and
what the island saves.

A cut or a wake that fails is the loss. Its unload keeps the SGX claim, so gma500's
teardown leaves the SGX alone. Unload wakes the SGX first and closes the power-down,
so quiesce and the teardown see it powered. While it is off, debugfs reads no SGX
register.

### CPU hotplug

The Q550 hangs when three things meet: a CPU is offline, another one idles in a deep C-state, and
the graphics island is cut.

Linux puts an offline CPU into its deepest MWAIT state, outside the idle driver's table, and
hibernation takes CPUs offline after the devices are frozen. Windows parks CPUs and never takes them
offline.

Measured on the Q550 (CPU offline at runtime, island cut by the idle power-down): it hangs every
time. It passes with the island kept on, with the other CPU held to C1E, and without the driver.

On Oak Trail the engine registers a CPU hotplug state once it is ready:

1. Before a CPU goes offline, its teardown powers the island of an engine that is off. The SGX stays
   deinitialised; the next job programs it as after any power-down.
2. While any CPU is offline, the idle power-down waits.
3. When the last one returns, the island is cut again if the engine is still off and the hold
   powered it, and the power-down is armed otherwise.

A CPU already offline when the engine starts counts too: `nosmt` parks the sibling the same way. If
the state cannot be registered, the idle power-down stays off for the boot.

The kernel log names the hold once per episode, when it is what keeps the GPU on:
`GPU idle power-down held: CPU 1 offline (...)`, and `GPU idle power-down resumed: all CPUs online`
when the last CPU returns.

A failure to power or cut the island loses the engine (HOLD), and a lost engine gets no island step.

The CPUs suspend to RAM takes offline itself pass by: cpuidle is paused by then and the firmware
takes over right after. Hibernation's offline goes through the hold.

When a CPU is already offline at a sleep entry (SMT turned off before), the other CPU may still idle
deep until cpuidle pauses:

- Hibernation's entry then keeps the island on, and the hold owns it afterwards.
- Suspend to RAM cuts it as always: an island left on into S3 hung the Q550 when the offline CPU
  came back after the wake, and without the driver that return passes. Instead the CPUs stay out of
  idle states deeper than C1E from the cut until the resume completes, the measured cure for the
  hang.

The idle power-down stays off as long as a CPU is offline
([limits](../../using/limits.md#sleep-and-hibernation)).

### Bring-up

**Bring-up (once per boot)** separates allocation from register programming.

**Allocation** touches no register. It creates:

- the two device areas, zeroed and flushed: the parameter buffer (32 MiB) at
  `0x30000000` and the DPM tables (256 KiB) at `0x48000000`, mapped by nine page tables
  of a kernel directory;
- the work queues and the CPU latency request;
- the two `drm_sched` schedulers, with a 2 s job timeout, which on SGX545 the 3D one's timer reaches
  in [looks of 100 ms](execution.md#a-core-without-a-fault-event). A split scene's timeout
  counts again from each completed partial render; see [out of memory](#out-of-memory).

**Register programming** needs the GPU as probe left it: core `0x01130000` rev
`0x00010201`, reset released, no event pending, `BANK0` 0. The steps are:

1. use the freshly zeroed areas, or zero and flush the DPM tables again on
   reprogramming (the pool's pages are reused uncleared while running anyway). A core whose
   [profile](../../architecture/gpu-cores.md#the-core-profile) asks for links gets them in place of
   the zeros, the first time too;
2. program the USE code windows (bank 3 + 2*w* vertex, 4 + 2*w* pixel, *w* = 0–5,
   from `0x40000000`), the unused banks 0 to 2 (address 0, unmapped) and `PDS_EXEC_BASE`;
3. run the profile's start-up words, on SGX535 the 17 actions of `sgx535_engine121_bootstrap`;
4. put the kernel directory in `DIR_LIST_BASE15`, route every requester there
   (`BANK0` `0x000FFFFF`), set `TA_REQ_BASE`, pulse `INVALDC` with readback;
5. write the pool sharing compare bits `0x664` = 5 (as EMGD's pool loads do before
   each load task), then run the 21-action DPM program with its thresholds (TA and
   global beyond the pool, ZLS = pages − 477, PDS = ZLS − 473);
6. bind the engine's IRQ route (once) and set the static enables, `HOST_ENABLE2` `0x10` first:
    - with the default resident microkernel (`mk=1`): `HOST_ENABLE` `0x1200700E`, and, once the
      microkernel's [start-up](../../hardware/microkernel.md#start-up) finished, `EVENT_PDS_ENABLE`
      `0x08040001` (disjoint host/MK event masks); on SGX545 `0x0200700E` and `0x00040001`;
    - with `mk=0`: `HOST_ENABLE` `0x1A04300F`, on SGX545 `0x0204300F`.

A refused allocation returns everything ([claim](#claim-and-unload)); the microkernel's 16
pages are allocated with `mk=0` too. A failure of a programming step keeps what was
allocated or written and leaves the engine wedged (HOLD), which is
[the loss](execution.md#the-loss).

Each context has a 3D scheduler entity and a 2D entity; creating one also links the
device mappings into the file's directory.

A job timeout is a loss: the core is reset ([recovery](execution.md#recovery)) or the engine is
held, and no job is retried. A timeout of a job whose fence already signalled is spurious:
the job stays for the scheduler's cleanup and nothing stops.

**Owner change.** The DPM's free list is a chain of links, one 4-byte entry for each of the 8192 pool
pages, at the start of the DPM tables. Each address space that runs a TA has links of its own: 8 pages,
allocated at its first job with a TA (`ENOMEM` if there is no memory) and freed with it. The page table
that maps them is the engine's and stands in every directory, so all requesters see the same links,
whichever space each of them runs for. The engine turns its first eight entries:

| Entries map | When |
| --- | --- |
| The links of the space whose list is loaded | From the start of its TA that runs alone |
| The engine's own eight pages, which no list in use needs | While a raster-only job of another space runs, and until the owner's next 3D job |

A raster-only job takes no page, so it needs no links, and its USE and PBE stores, whose addresses the
client chooses, cannot reach another space's list. For it the turn costs eight words before the
`INVALDC` which that start makes anyway. The owner's next TA, which brings its list back into view,
pays four register reads, a look at two links in memory and an `INVALDC` of its own.

A TA joins a raster, or a chain of the microkernel, only when its space's list is loaded; else it starts
alone. No DPM context is held then, and no TA, raster or 2D job runs, so nothing follows the links while
they change. Before the ZLS restore and the root clear, the engine:

1. keeps the loaded list with its space: head and tail (`0x700`), the page before the tail (`0x710`) and
   whether every page is back in it (`0x724`, `0x72c`). No event says that the DPM has stored the last
   link, so the engine looks in memory whether the last two pages name each other, and waits up to 1 ms
   for it;
2. turns the entries to the links of the TA's space and pulses `INVALDC`;
3. loads that space's list into the TA's and the 3D's view, and looks whether the registers name it.
   If the list was only out of reach, it is still loaded, and this step falls away.

The list is made anew instead at the space's first TA, when pages were missing, when its last two pages
do not name each other, when the space's list was loaded at a loss or a power-down, and when the
registers name another: the links' pages are written and flushed as for bring-up, `0x664` is set to 5
and the 21-action DPM program runs, which puts ZLS back at its base. A failure of a load or of the
program is the loss, as in bring-up.

Bring-up, a wake and a recovery make the list of the space that ran last, or the engine's own when there
is none or a loss holds that space. The lists of the other spaces stay as they were.

With `POULSBACK_SELFCHECK` the engine also follows every link of the list in step 1, after the load in
step 3, and at a turn back too. One that does not lead through all pages is reported once, counted, and
made anew.

debugfs counts what happened (`dpm_lists`, [diagnostics](diagnostics.md)). The parameter pool itself is
shared and stays uncleared ([limits](../../using/limits.md#isolation-between-clients)).

### Teardown

**Teardown (unload, before gma500's)** has three phases: quiesce, power-down and
release.

**Quiesce** refuses a lost engine or a held job. It parks both schedulers and waits
for the jobs already in the engine; those still queued behind the schedulers stay
there. System sleep and unload share it:

- **Each job keeps its own 2 s.** A parked scheduler frees nothing, and the
  scheduler's timeout looks only at the oldest job on its list. The drain therefore
  frees finished jobs itself and restarts the timer for the next one, so a job that
  hangs is lost 2 s after it became the oldest, wherever it stood in the queue.
- **A recovery is part of the drain.** When it leaves the engine ready, the sleep goes
  on. An unload still powers the engine down, but keeps its memory: the fence of a job
  the recovery held stays alive, and the release below is refused.
- **No progress is a HOLD.** When no job ends, no
  [split scene](#split-scenes) finishes a render and no timeout serves an
  [event without an interrupt](execution.md#a-core-without-a-fault-event) for two job timeouts and 100 ms, the
  timeout has failed to judge a job. The GPU's state is unknown and the engine wedges.
- **System sleep has a limit of 10 s.** A client's four frames in flight normally take
  at most 8 s; its image copies and split scenes can add to that. The engine can hold
  27 3D jobs, 54 s at the timeout, which is too long with user space frozen. Past the
  limit the sleep is refused with `-EAGAIN`: the schedulers run again, no job is lost,
  and a later attempt can pass.
- **Unload has no such limit**, because it cannot be refused. It waits for as long as
  jobs end.

**Power-down** runs after quiesce, in one IRQ-lock section. It reads:

- `EVENT_STATUS`, `EVENT_STATUS2`, `BLIT_STATUS`, `BIF_INT_STAT`;
- each USSE pipe's `USE_DM_SLOT` (`0xaaaaaaaa` with no task in any USSE slot, the
  microkernel's own included);
- the microkernel ring's unconsumed commands;
- on SGX545 `CLKGATESTATUS` (`0x008`), which shows the clock of every unit that works. The bit
  of the DPM (5) does not count: its clock never stops.

An unacknowledged event, a busy 2D core, a BIF fault, a USSE task, a pending command or a
running clock refuses it with nothing written. Otherwise it writes the EMGD deinit sequence:
`0xa58`, `0xa68`, `0xa6c`, `0xa70`, `0xa48`, `HOST_ENABLE`, `HOST_ENABLE2`,
`CLKGATECTL` ← 0, and on SGX545 `CLKGATECTL2` ← 0 after it. With no event raised no microkernel task can start after the
readout, so its pages are free once the power-down writes are done.

**Release** runs after quiesce, with the engine ready and no hardware fence alive. It
stops the schedulers, unbinds the IRQ route, frees the work queues, the latency
request and all engine and microkernel pages, releases the claim and logs one line.
(DRM removed the debugfs file with the minor's directory at unplug, before unload.)

**A refusal at `rmmod` is a bug**: nothing pins the module, so the engine is idle. The
[PCI shutdown](execution.md#reboot-and-power-off) runs the same teardown and can find
jobs of files that have closed; it drains them, and a lost one is a refusal. On a
refusal:

- the engine's software stops, but its claim, pages, MMU, GTT, stolen memory, scratch
  page, islands and mappings remain until reboot;
- the SGX gets no further write;
- PCI enable and bus mastering remain retained;
- if no video, GEM, display or overlay owner prevents it, the display side, the IRQ
  handler and the GMBUS and HDMI [I²C adapters](execution.md#bus-transfers-at-unload)
  are released; the connectors' own adapters stay;
- the driver logs `GPU engine kept at unload`, and `rmmod`
  [does not return](#hold-during-an-unload).

The decisions are `kernel/engine/poulsback_teardown.c` (host suite `teardown`).

### Per-file state

**Per-file state (`kernel/engine/poulsback_file.c`).** The driver's `.open` creates the
file's address space and its context table. `.postclose` drops the table's contexts
and then the address space, without waiting: queued and running jobs keep their
context's entities, address space and buffers with their own references and run
normally.

A context's users are the file's table and each `SUBMIT` or `SUBMIT_2D` from its
lookup until its job is pushed (or refused). The last user drops the context's scene
reference.

Its two scheduler entities, its memory and a module reference stay until the last
pushed job's release as well: in Linux 6.1 `drm_sched_entity_fini` waits only for
queued jobs, while the scheduler uses the entity until the last popped job's
`run_job` returns. The module reference goes in an RCU callback. A held job (GPU
loss) keeps them until reboot.

A job is armed and pushed under the context's lock, so jobs reach its entities in the
order of their fences (`drm_sched_entity_push_job`'s contract). The lock is taken with
the job's reservations held, and nothing waits for a reservation under it.

### Jobs

**Jobs.** `SUBMIT` validates once and builds the whole job; the executor runs it
without re-checking. `SUBMIT` and `SUBMIT_2D` fail only before they arm the job, so a
handler error publishes no job. `-EFAULT` at the syscall boundary can instead be a
copy-out failure after a push. A concurrent loss may retain existing storage during
unwind.

A 3D job is built from three parts, described below: its buffers, its registers and
the kernel's own programs.

#### Buffers

The BO list names every buffer the job reads or writes. Each is resolved to its VA in
the file's space, and the job waits for and then fences their reservations (read or
write), plus an optional in-syncobj. An optional out-syncobj gets the job's finished
fence. `kernel/engine/poulsback_sched_resv.h`, which video jobs share, leaves out the fences
that cannot hold the job up: signalled ones and those of its own entity, whose jobs run in
order. The scheduler would drop them too, but only after its list had taken memory for them.

#### Registers

TA and raster registers come only from the register table
(`kernel/engine/poulsback_regtable.c`, host-tested):

| Phase | Registers from the job |
| --- | --- |
| TA | TE/MTE state and the VDM stream base |
| Raster | ISP, ZLS, TSP, background object and pixel-event state |

Rules for particular registers:

- Address registers (`0x238`, `0xA5C`, the ZLS bases) take a BO plus offset and get
  its VA or its 28-bit/high part.
- `BGOBJTAG` (`0x4C4`) takes a 16-byte-aligned PARAMETER BO address: bits 23:0 are its
  offset from `3D_REQ_BASE` in 16-byte units, and the supplied value may contain only
  `TSPDATASIZE` in bits 29:24. Zero without a BO disables the background.
- `TE_PSG` bit 24 stays 0.
- Single-sample scene storage requires `TE_AA` (`0x204`) and `3D_AA_MODE` (`0x42C`) to
  be exactly zero; enabling samples or setting reserved bits is refused before the job
  is queued.
- The prefix's MTE/ISP centre sample-position words remain `0x88`.
- The pixel event's data size (`0xA60`, in groups of four dwords) must be 4 and its task
  word (`0xA64`) `0x4FFF`, a pixel task: the user driver writes one event program shape,
  and any other value is refused with `EINVAL` before the job is queued.

The [core's profile](../../architecture/gpu-cores.md#the-core-profile) names the table, and a job with
the other core's words is refused. The rules above are SGX535's. SGX545 differs in this:

- `TE_PSG` is `0x01400000` and nothing else: bit 24 set, and the scene ends with its only start.
- The sample positions, `TE_AA`, `3D_AA_MODE`, `0x494` and `0x800` are not in the table. The start-up
  words set them, for one sample.
- The box of tiles (`0x40C`, `0x410`) belongs to the kernel's raster program, and `ISP_RENDER` (`0x404`),
  too. A raster-only job may name it to turn the order of its tiles: 3, with bit 4 for columns from the
  right and bit 5 for rows from the bottom. No other value is taken, and none in a job with a TA.
- `ZLSCTL` has [other bits](#depth-word-of-the-sgx545), and only the format 0 passes: a depth is 32
  bits, a stencil a plane of its own.
- The four bases are distances from `0xCB0`, in steps of 16 bytes. `0xCB0` takes the BO address's top
  four bits here, so a distance is the address's low 28 bits. A bound stencil base always has bit 31.
- The task word `0xA64` is 1, the number of temporaries in groups of four.
- `BGOBJTAG` takes a number of coordinate sets in bits 26:25, at most two, and no other bit beside the
  address.
- `0x4BC` is `0x300`, or `0x200` in a job without a TA; `0x414` is `0xF0000`, `0xF0100` (the empty tiles
  too) or `0x100`; the background's depth `0x4B8` is a float from 0 to 1.
- `0x23C` (`0xA2`), `0x240` and `0x244` (`0x358637BD`), `0x400` (`0x80`) and `0x4DC` (0) take one value
  each. What another would do is not known.

The depth bias (`0x41C`, `0x420`, `0x424`) alone takes any word: it moves the job's own triangles.

The kernel derives tile, macrotile and scene words from the job's size. Kicks, resets,
routing, DPM, code banks and enables are kernel-owned.

#### Kernel programs and the scene buffer

The kernel appends the core's [TA and raster programs](../../hardware/3d.md#engine-plans)
(scene, DPM state, caches and kicks). The raster frees the parameter pages in the DPM context the TA
used, without a state-table store/load.

Each execution context lazily allocates its scene buffer on its first 3D submit:

- sized for 2048 × 2048 with two region-header arrays, the [raster-only
  area](#raster-only-jobs), then one page whose start is the DPM state table a partial
  render stores and loads;
- placed in the lowest free 1 MiB slot of `[0x4C000000, 0x50000000)`
  (`kernel/engine/poulsback_scene.c`, host suite `scene`), so a recreated context
  whose old scene still retires takes the next one;
- built outside the file's context lock and published under it;
- zeroed and flushed.

**Root clears.** Before a TA the CPU clears the root pages the TA uses (its
tail-pointer area) only when they may hold words:

- the scene's first use;
- after a TA on it that ran out of memory, split or did not end ordinarily;
- after an engine program (bring-up, wake, resume) or a loss;
- for a root larger than the area the last ordinary TA left zero.

An ordinary TA end (terminate, then the TPC flush) leaves the area zero (observed on Poulsbo).
The engine debugfs `root` line counts skips and clears by reason.

With `POULSBACK_SELFCHECK` a skipped root is read, and a word in it counts as a violation, logs
once and is cleared.

**Scene allocation failures and budget.** A failure returns everything it took and
refuses the submit with its errno:

- `-ENOSPC` for the budget or with all 64 slots taken;
- `-ENOMEM` for an allocation.

Its full page-rounded backing shares the BO budget, with no single-sample exception.
Lookup caches a valid scene before later SUBMIT BO/register validation. If that job is
refused, its reference drops but the context's cache remains owned, charged and
reusable. Context/final reference destruction unmaps then releases the charge; HOLD
retains it.

### SUBMIT limits and ZLS bases

`SUBMIT` accepts:

- dimensions 1–2048;
- 1–128 BOs;
- per phase, exactly the registers of that phase's table, each once: 7 for the TA and 26 for
  the raster on SGX535, 5 and 18 on SGX545, whose raster-only job may also name `ISP_RENDER`.

A job inherits no register state from an earlier job, so an incomplete set is refused
before anything is queued. A register's `bo` is a one-based index into the BO list,
not a GEM handle; `bo_offset` must be inside that BO. A plain register has `bo = 0`
and `bo_offset = 0`.

**ZLS extent.** A ZLS base (`0x484`-`0x490`) bound to a BO has the frame's ZLS extent
behind it:

- rows of `ZLSCTL`'s extent plus one tiles of 16 pixels, on SGX545 of 32 (at least the width rounded
  to 32);
- the height rounded to 32;
- 2 bytes per element for 16-bit depth and 4 otherwise.

That is the backing the user driver allocates for each base. SGX545's stencil plane has one byte per
element and needs a quarter of it.

That size holds because every render is one sample per pixel over the job's own tiles: `TE_AA`
(`0x204`), `3D_AA_MODE` (`0x42c`) and, on SGX535, `ISP_RENDER` (`0x404`) admit only 0, and the kernel writes
the TE screen words from the job's size. (4x would double the grid in both axes and needs this
size changed with its admission.)

A base with less behind it is refused, since a ZLS write past its BO faults the GPU, a loss.

**ZLS addressing.** A ZLS address is `0xcb0`'s top 4 bits over a base's low 28. The
stencil bases `0x48c` and `0x490` also take their ENABLE, bit 31, for separate stencil
planes; no other value bit, and only with a BO. Therefore:

- every bound base needs `0xcb0` bound to a BO and must lie, with its extent, in
  `0xcb0`'s 256 MiB window (on `0xcb0`'s BO or on another BO there, as a split's
  scratch depth);
- a load or store `ZLSCTL` enables (Z/stencil load, store, force; `LOADMASK` and
  `STOREMASK` count as Z load and store) needs its base bound.

Otherwise the access lands below the address space or in another range.

<a id="depth-word-of-the-sgx545"></a>
**The depth word of the SGX545.** `ZLSCTL` (`0x480`) on this core:

| Bits | Meaning |
| --- | --- |
| 1, 2 | load, store every tile, not only those with a triangle (inferred: always set with 14 and 18). Without 1 and 15 the bits 13 and 14 load nothing (measured) |
| 11:3 | the rows' length in units of 32 pixels, less 1 |
| 12, 16 | the planes of the loads, of the stores are tiled: 16 × 16 pixels to a tile, the tiles in rows, and in a tile the pixel's number has Y's bits in the even places and X's in the odd ones |
| 13, 17 | load, store the stencil |
| 14, 18 | load, store the depth |
| 15, 19 | load, store the draw mask as bit 31 of each depth, set where a pixel may be drawn |
| 20 | planes are given |
| 23:21 | the format, 0 |

Bit 0, for a job without a colour target, is refused. The rules above hold with these bits: 1, 14
and 15 need the base `0x484`, 2, 18 and 19 `0x488`, 13 `0x48C`, 17 `0x490`.

**Fences on ZLS bases.**

- A store base (`0x488`, `0x490`) names a BO the job writes, by its own stores or a partial
  render's, so that BO must be listed WRITE or the request is refused (it would get only a read
  fence).
- The load bases and `0xcb0` may name a read-only BO.
- Addresses the kernel does not see (pixel-event, texture and vertex data) are bounded by the user
  driver only.

### Occlusion queries

**Occlusion queries.** `query_mask` names the ISP's visibility counters (VISREG 0–7)
the job's draws count into (ISPB VISTEST).

1. The kernel clears them (`ISP_VISTEST_CTRL`) after the raster's ISP reset, before
   the job's raster registers.
2. When the raster ends, and before the job's fence signals, it writes each named
   counter (`ISP_VISTEST_VISIBLE0`–`7`) as a u32 at `query_offset` + 4 × counter into
   `query_bo`. That BO is one-based in the BO list, listed WRITE, CPU write-back, with
   its 32 bytes from the offset inside it.
3. The next raster starts only after that.

Without a query all three are 0. Across partial renders the counters are cleared before
the scene's first render only.

`mask_bo` and `mask_stencil` are the struct's last fields. A caller may pass a shorter struct
without them, and DRM reads the missing tail as 0.

### Raster-only jobs

**Raster-only jobs.** `SUBMIT` with `POULSBACK_SUBMIT_RASTER_ONLY` is a raster pass with
no TA pass. It has no TA registers, no occlusion query and no continuation, and it
needs `ZLSCTL` = 0 and `ISP_IPFMISC` PROCESSEMPTY (bit 8). The job takes no DPM context
and no parameter pages.

Its raster program is the TA → 3D job's (`sgx535_engine121_raster_build`) with two differences:

- `DPM_3D_DEALLOCATE` = 0;
- `ISP_RGN_BASE` at a region table in the scene's raster-only area.

`SUBMIT` keeps only the client's raster writes. The raster's start builds the program after them,
because the table's address exists only then.

**Region tables.** The raster-only area follows both region-header arrays and has room
for one header per tile of the largest render. It keeps up to eight tables, one per
tile box, each on a 64-byte boundary. A table holds one EMPTY header per tile of its
box, in rows, with X and Y in 8-pixel units, and marks the last LASTREGION.

Before the kick, the raster's start looks up its box's table for `ISP_RGN_BASE`. On a
miss the raster's work item starts it, and first writes that table after the last one (back at the
area's start when it would not fit) and forgets every table whose bytes it overwrites, the oldest
record giving way to a ninth box. So only the background object and the pixel program draw.

The raster ends at pixel end alone: no 3D memory free comes with DEALLOCATE 0. Under `mk=1` the
host tells the MK first ([microkernel](../../hardware/microkernel.md#event-ownership)).

**Ordering.** The job waits in submission order with the context's other 3D jobs. At
the head of the wait, it joins the raster queue whenever no TA runs (a running TA's job
is ahead of it). The queue starts its head's raster whenever no raster runs, so rasters
stay in submission order. Its raster writes no `0x630`.

**Beside a TA.** A TA may start while raster-only jobs ahead of it are still queued, but not
while a TA job is queued. So the only rasters that start during a TA are raster-only ones (each
in the TA's directory, checked at the TA's start against every queued job), and its own raster
comes after them.

A TA job's raster, with its `0x630` DALLOC write, never starts during a TA.

A raster-only raster that starts while a TA runs writes neither `BIF_BASE0` (it
already holds the shared directory) nor the ISP reset pulse
([HW-BOOT-002](../../re/register.md)). The `BANK0` route and its directory-cache
invalidate stay, as at every raster's end beside a TA. With no TA running it writes
`BIF_BASE0` and the ISP reset pulse.

It also leaves out the raster program's USE cache invalidate (`0xA08`), which needs the vertex tasks
idle. The cache holds no stale code for it, whatever the TA is doing (out of memory included):

1. Shader code is in CODE BOs, which the CPU writes only through `BO_CODE_WRITE`, and a client writes
   the code of a job before its `SUBMIT`. The job keeps its BOs, so their addresses are not reused
   before it ends. Whether the read-only page bit keeps the GPU's own writes out of a CODE BO is not
   measured ([other writers](memory.md#checked-code)); this order does not cover such a write.
2. A raster-only job joins the raster queue only while no TA runs. So a raster that starts during a
   TA was in the queue before that TA started.
3. That TA's start, which finds the queue filled, runs on the host and invalidates the USE cache
   with the USSE idle ([TA start](#job-starts-and-register-waits)), before the queue's next raster
   can start.

A job with newer code, at a reused address too, reaches the queue only after the TA's end: its raster
then invalidates the cache itself or starts beside a later TA, whose start did. No state is kept
between jobs, so a reset, a power-down or a change of address space needs nothing here.
`tests/kernel/test_poulsback_engine.c` checks the host's TA and raster kicks against this order,
except the partial renders of a [split scene](#split-scenes).

**Texturing TAs.** A TA job submitted without `POULSBACK_SUBMIT_TA_NO_TEXTURES` (its vertex
program may sample a listed BO; the default for a client that does not know the flag) starts its
TA only with no raster queued or running and is never chained: the scheduler does not order a TA
after the rasters ahead of it on the same engine.

With the flag (the user driver sets it for every job whose draws sample no texture in the vertex
stage) the TA may run beside them.

The job chain never arms a raster-only job, a job behind one that still waits, or a TA with any job
in the raster queue.

**Metrics.** Debugfs metrics count these jobs and their overlap:

| Metric | Counts |
| --- | --- |
| `gpu.jobs_3d_raster_only` | Raster-only jobs; part of `gpu.jobs_3d` |
| `gpu.ta_beside_ro` | TA passes started beside a queued or running raster-only raster |
| `gpu.ro_beside_ta` | Raster-only rasters started beside a TA |
| `gpu.wait3d_max` | The most 3D jobs in the engine at once |
| `gpu.oom_drains` | TA out-of-memory events that waited for raster-only rasters to drain |
| `gpu.queue.3d_ready` | The raster queue |

### Split scenes

**Split scenes.** A scene that runs out of parameter memory can be rendered in parts
(partial renders) when the job supplies a continuation and has planes to carry
between the parts.

**Continuation.** `continuation` (0 for none) names a PARAMETER BO whose offset 0 holds
a background object that loads the target (bits 7:0, one-based in the BO list) and its
`TSPDATASIZE` (bits 29:24). The kernel resolves it as `BGOBJTAG`.

**Planes.** A job's planes come from its own `ZLSCTL`'s store format, whether or not the
job stores:

| Store format | Planes |
| --- | --- |
| D24S8 | depth and stencil |
| D16 | depth |
| F32Z | depth and, when the stencil store base `0x490` carries `ENABLE` (bit 31, a separate stencil plane), stencil |
| store format 3 or load format 3 | none |

Each plane needs both ZLS bases its partial renders load and store bound to a BO
(depth `0x484` and `0x488`, stencil `0x48c` and `0x490`); without them the job has no
planes. On SGX545 a job that loads a stencil and binds no base to store it has none
either: each part would load the stencil from before the job again. Nor has one whose word lacks
bit 20 or names rows shorter than the frame, as the word 0 does, whose rows are 32 pixels: they
lie over each other, and what one part leaves is not what the next one reads (measured with the word
0; bit 20 alone was not). So a job there that is to be split and

- only reads its stencil binds `0x490`, too, to a BO listed `WRITE`. The plane that it loads will do
  if bits 12 and 16 are equal; otherwise the first part would load tiles and store rows, or the
  other way round, in the same plane;
- draws into a stencil that it neither loads nor stores binds both stencil bases: the kernel cannot
  see such a stencil, and the parts would lose it.

SUBMIT does not tell the client of a job that cannot be split: it runs, and is lost only when its
scene outgrows the parameter memory.

**Jobs without a store bit.** A bound store base may be written by the job's partial
renders even when its `ZLSCTL` has no store bit (such a job's final render still stores
nothing). Each partial render stores the planes as they stand and the next reloads
them. So:

- a job that loaded its planes and does not write them leaves the store base with the
  bytes it held;
- one whose planes are discarded leaves bytes nothing reads.

Mesa's jobs without a store bit (unchanged or discarded depth, depthless and Z-free
frames) bind both bases and rely on this. A job that leaves a store base unbound has no
planes and cannot be split: its second out of memory is a loss. Partial renders of jobs
without a store bit count as `nostore_partials` ([diagnostics](diagnostics.md)).

`BO_INFO` announces this behaviour as `POULSBACK_BO_FEATURE_NOSTORE_SPLIT`. A kernel
without it takes a job's planes only from `ZSTOREEN` (F32Z's stencil from `SSTOREEN`),
so a job without a store bit has none there, and Mesa keeps every store bit on such a
kernel.

**Jobs without planes.** On SGX545 a job with a continuation can be split without planes, too, when
its `ZLSCTL` is 0 and it binds no base. With that it says that no draw depends on the depth or the
stencil that an earlier draw left: nothing of either passes from one part to the next.

Otherwise only a job with planes and a continuation can be split by partial renders
([out of memory](#out-of-memory)); for the others the second out of memory is a loss that
[recovery](execution.md#recovery) covers.

### The draw mask across partial renders

`POULSBACK_SUBMIT_DRAW_MASK_CUT` says the job's draws cut the ISP draw mask, which the
packed D24S8 and D16 stores cannot keep
([HW-RASTER-006](../../re/register.md#hw-raster-006--the-draw-mask-across-a-partial-render)).

**The scratch.** `mask_bo` (1-based, with the flag only) names the scratch that keeps
it. It must be:

- a BO listed WRITE, neither 0xcb0's nor any ZLS base's;
- holding at offset 0 an F32Z depth plane of `poulsback_reg_zls_bytes` in format 0
  (4 bytes a pixel at the job's ZLS pitch, rows padded to 32);
- holding at `mask_stencil` (16-byte aligned, past the depth plane) a 1-byte stencil
  plane of a quarter of that;
- with both planes inside 0xcb0's 256 MiB window.

`mask_stencil` without `mask_bo`, or either on a raster-only job, is `EINVAL`.

**Renders with a scratch.** With a scratch:

- every partial render stores depth there as F32Z (`0x488`; with a stencil plane in
  the job, `0x490` = the stencil plane with ENABLE, bit 31);
- every render after the first (the later partial renders, the whole-scene render and
  the final raster after a partial render) loads it from there as F32Z (`0x484`,
  `0x48c`), with STOREMASK and LOADMASK from `sgx535_zls_render_bits`;
- the job's first render keeps its own load side, and the scene's last render (the
  final raster, or the whole-scene render after partial renders) its own store format
  and bases, so the job's attachment ends as without a split.

A job whose planes have no stencil loads and stores no stencil on the scratch's side.

**SGX545** keeps the mask in the job's own depth plane, so a job with one needs no scratch, and
`mask_bo` is `EINVAL`. A flagged job that can be split without a depth plane is refused with `ENOSPC`.

**Refusal and counters.** A flagged job that can be split (planes and a continuation)
without `mask_bo` is refused with `ENOSPC` before publication, as its partial renders
would lose the mask. Each completed partial render of a flagged job counts
`mask_partials`, and one without a scratch also `mask_noscratch`
([diagnostics](diagnostics.md)): the renders after it would draw outside the cut.

### Overlapping passes

A 3D job's TA pass may run beside another job's raster pass, and a 2D job beside a
raster pass, never beside a TA pass (`kernel/engine/poulsback_overlap.c`, host-tested).

**DPM contexts.** A job's TA allocates its scene in one of the DPM's two contexts and its
raster frees that context. The engine writes `0x630` (ALLOC and LS before the TA
program, DALLOC before the raster's). Consecutive jobs take the contexts and their
context's two region-header arrays in turn ([HW-DPM-002](../../re/register.md)); no DPM
state is stored or loaded.

A job whose TA is done waits in the raster queue holding its context until its raster
ends. At most two jobs hold a context (the running TA, queued TA jobs and a TA job's
raster): a TA starts only below two, and only with no TA job queued.

**When a TA may join rasters.** A TA joins the queued and running rasters only:

- for jobs in the same directory;
- for one that holds a context, with the other region-header array;
- never while an out-of-memory resume holds ZLS in the reserve (below).

Otherwise it waits until the queue is empty and no raster runs. Raster-only jobs (above)
hold no context.

**Scheduler credits.** 3D and 2D jobs have a scheduler each:

| Scheduler | Credits |
| --- | --- |
| 3D | `POULSBACK_OVERLAP_JOBS_3D` credits: three (a raster, a TA or waiting job, and the next one in the engine), and 24 for a frame's raster-only jobs, so that a TA behind them reaches the engine and runs beside their rasters. A waiting job holds no GPU resource |
| 2D | Up to four adaptive credits under `mk=1`; 1 under `mk=0`, and 1 while any pushed 2D job of any client waits on an unsignalled fence of another context, until it runs or is freed (one shared bound, not the last push's) ([2D flow](../../hardware/microkernel.md#flows)) |

The engine orders the 2D jobs itself, so four credits are always right: one only spares an early
wake of the scheduler. From [Linux 6.12](../../development/building.md#kernel-series) on the bound
cannot change while the scheduler runs, and a push wakes it whatever the bound: the 2D scheduler
then always has four credits (1 under `mk=0`).

### Job starts and register waits

With the microkernel ready, `run_job` starts these itself, in the scheduler's own thread (from
Linux 6.12 on, a work queue of high priority):

- a TA that may start while no raster is queued, starting or running, unless ZLS is still raised
  after an out of memory;
- a 2D job of a size the microkernel takes that may start, or that can follow the running 2D job.

The microkernel starts the raster of a TA it runs, and a chained TA
([flows](../../hardware/microkernel.md#flows)).

Any other raster starts [at once](#raster-start), under the IRQ lock of the event that lets it start,
mostly in the interrupt handler. The other starts run on the engine's work items. Two of them share
one ordered queue:

1. what a raster's start left (`raster_work`);
2. then a TA (`start_work`).

So a raster always kicks before the TA the same event lets start. The feeding work
item (`twod_work`), on an ordered queue of its own, starts the 2D jobs that `run_job` did not.

<a id="raster-start"></a>
**Raster start.** `engine_raster_now_locked` takes the raster slot. A raster-only job that is not
beside a TA shows the links for its own space (`engine_links_show_locked`): its own pages when that
space's list is loaded, else the engine's own, so another space's loaded list stays out of its reach.
When that show would turn the entries — the set loaded now is not the job's — the job is left to
`raster_work` (`turn`, below) rather than run in the event: nothing says the DPM has stored its last
link to the space that just ended by its memory-free event, and a turn in the same event could drop
that store from the old list. A job whose entries already stand right starts under the lock: it writes
DALLOC (a raster-only job: `DIR_LIST_BASE0`) and `BANK0`, pulses the ISP reset and runs the raster
program up to its kick.
The program's waits have 20 late reads together. If they do not suffice, `raster_work` goes on at the
wait that is not over; no step runs twice, and no TA starts before the rest ran.

These rasters are left to `raster_work` whole, which may sleep and starts them the same way:

| Reason | Why not under the lock |
| --- | --- |
| `ta`: a TA starts, runs or ends | Its program polls and acks the same cache events |
| `split`: the final raster after partial renders, or a scene that was rendered whole | It pauses and reloads the DPM lists; the other has no raster |
| `busy`: the raster before it works on after its end's wait (SGX545) | A little more time: the work item does not look again |
| `table`: a raster-only job whose region table is not written | Pages of stores and flushes |
| `mk`: a USE task runs, in two looks | It may be the microkernel's that counted the last completion: the raster program invalidates the USE cache it runs from, and before a raster-only job on the SGX535 its clear of `r3d_events` may still be on the way ([event ownership](../../hardware/microkernel.md#event-ownership)). The work item does not look again: there only its wake-up gives the task time to end |
| `turn`: a raster-only job whose start would turn the links to a set other than the one loaded now | Nothing says the DPM stored its last link to the space that just ended by its memory-free event; the work item runs after the event, by when the free list is done, so a turn never drops a trailing store; a list without its last link would be made anew |

debugfs counts them ([diagnostics](diagnostics.md#engine-debugfs)).

**TA start.** A TA points `DIR_LIST_BASE0` at the file's directory and `BANK0.TA`/`.3D`
at slot 0 (`0x000F0F0F`), pulses `INVALDC` and runs the TA program; beside a raster it
keeps the directory. After the program and before the kick the USE cache is invalidated. Beside a
raster the engine does both with the 3D's USSE idle:

1. `DMS_CTRL` stops the PDS issuing tasks;
2. the pipes' pixel queues drain and their task slots go idle;
3. the TA program runs up to its kick;
4. the USE cache is invalidated;
5. the PDS issues again;
6. the TA kicks.

A drain that does not end within 100 ms (a legal pixel task can run that long) is no loss.
`DMS_CTRL` goes back to the value read, so that the pixel task can end, before any of the TA
program, the USE cache invalidate or the kick. The start is undone:

- the TA slot and the overlap counts;
- the DPM context the TA took (the TA half of `DPM_CONTEXT_ID` as before);
- on the microkernel pipe, the armed MK TA (`HOST_ENABLE` takes the TA's finish again).

The job goes back to the head of the wait and starts alone once no raster runs or waits:
it joins no raster, and the overlap cannot start it beside one. Its scene root is cleared
again at that start (counted as `other`).

debugfs counts these as `ta_deferred`; the kernel log names the first.

**TA end.** A TA the microkernel runs is ended by the microkernel: it flushes the tail pointer
cache, waits for the flush and starts the job's raster
([flows](../../hardware/microkernel.md#flows)). For any other TA the IRQ handler starts that flush,
which writes back through the TA requester, and the TA keeps its slot. `ta_end_work`, on the queue
of the raster and TA starts, waits for the flush's event with IRQs on, acks it and ends the TA.

That end leaves `BANK0.TA` at slot 0 while a 3D job holds the directory: a TA-requester access
can follow the flush's event ([HW-ADDR-007](../../re/register.md)). The job's raster starts if
none runs.

**Register waits.** The engine's register waits (the flush, the USSE drain, the DPM
free-list loads) spin for 1 ms, then sleep between reads up to their bound (the flush
1 ms, the others 100 ms).

A program's waits sleep between reads from the first, except where a sleep costs more than the
wait: each of the TA program's first reads the register up to 20 times, and the raster program's
share 20 late reads under the IRQ lock. With four vertex partitions in `DMS_CTRL` the raster
hangs after some thousand jobs (seen on one Poulsbo machine), and sooner with a spin in its program;
with the [two that the driver sets](../../hardware/platforms.md) that machine runs, also with the
spin.

**Raster end.** `PIXELBE` end plus DPM memory free end a raster: the fence signals, a TA
that waited for memory restarts, and the next raster and TA may start. With no 3D job
left, `BANK0.TA`/`.3D` go back to slot 15.

**Interrupt ownership.** The IRQ handler acks only the events it owns (`HOST_ENABLE`,
and `EVENT_STATUS2` but its four DPM free-list load bits). A program's waits poll and
ack their own (DPM CLEARs and free-list loads, cache and MADD completions).

**2D beside 3D.** A 2D job holds `BANK0.TA` during a raster
([HW-ADDR-006](../../re/register.md)). The 2D core uses the TA and 2D requesters
([HW-ADDR-004](../../re/register.md)), so a 2D job never runs during a TA pass, and a TA
waits for a running 2D job. When both could start, at a TA's end, the 2D job goes first.

Each `BANK0` write follows the jobs on the GPU and is followed by `INVALDC`. An event
that does not fit the engine's state wedges it. The TA beside a raster needs Mesa's
vertex tasks to declare their maximum input instances
([HW-SHADER-013](../../re/register.md)).

<a id="out-of-memory"></a>

### Out of memory and partial renders

**Out of memory.** When a TA runs out of parameter pages, the engine either waits for
pages to be freed, resumes the TA once with more pages, or splits the scene into
partial renders. Which route it takes depends on what else is running and on whether
the job can split: it has planes and a continuation, or on SGX545 a continuation and no depth word.

#### Waiting for a raster

- **Beside a TA job's raster** (running or due: no TA job is queued during a TA), the TA
  restarts when that raster has freed its pages.
- **With only raster-only rasters ahead** (they free none), the TA waits until they have
  drained: a split would render its scene before them, and they read what jobs ahead of
  it wrote, which it may read as well.

#### No raster running or queued

- A job that can split splits at once.
- One that cannot takes one resume instead: ZLS raised into the reserve (N − 4), the
  free list reloaded and the TA restarted. ZLS goes back down at a TA that starts with no
  raster running or queued (no TA joins a raster until then), and its next out of memory
  is refused.

- SGX545 has no such reserve: a TA gets N − 4 pages from its start. A job that cannot split is lost
  at its first out of memory there, with `-ENOSPC`; dmesg names the limit (32,752 KiB) and the pages in
  use.

The [partial-render contract](../../re/findings/partial-render.md) distinguishes the DPM
requester states. When no other job holds a DPM context, the host waits on SGX535 for the
allocation state to settle and reads the requester; on SGX545 it reads the requester at once, to
learn whether [the global list is to run out first](#the-limit-on-sgx545).

#### The limit on SGX545

An SGX545 always renders before it raises the limit, by the [partial render](#partial-render-abort)
below; where its vertex unit alone asks for a page, after the second stop described here. It has no TE
steps, no idle abort and no search for a page.

- **Success is two pages.** A render after which the TA has at least two pages fewer in use than
  before it lets the TA go on.
- **The limit rises once.** After a render that freed less, the TA goes on all the same, and its next
  out of memory raises the limit to N − 2 (`0x624`; that of the global list, `0x628`, by one page) and
  restarts it. The limit then stays up until the scene's end, which is the
  [whole-scene route](#whole-scene-route), with the limit taken back once the flush of
  that end is over. debugfs counts a raise in `te_steps`.
- **A scene that stands still is lost**, with the message above: a render that frees fewer than two
  pages with the limit up, or more than 32 renders of one job that each leave more than half of the pool
  in use.

**The global list runs out first.** The TA of an SGX545 is not ended while its vertex unit alone asks
for a page (`0x734` bit 0 clear). Before the split:

1. the global list's limit (`0x628`) goes down to the pages that the list holds (`0x72C`, upper half,
   read before), with the vertex data master paused; the free list is reloaded, the master works again
   and the TA restarts;
2. the TA stops at once for the global list (`EVENT_STATUS` bit 2);
3. the limit goes back to where it was, with the master paused again, and the scene is split.

The second stop splits whichever unit it is for. A stop at which bit 0 of `0x734` is set and one that
raises the limit take no detour. If the TA finishes instead, both limits go back to their base once the
flush of the scene's end is over, before its raster and before another TA starts; after a loss the
recovery sets them. debugfs counts the lowered limits in `globals`.

The reason is a measurement. Ended at the first stop of one scene of random triangles, the TA kept one
page, for macrotile 0, and the GPU stopped in the raster of the next part, in macrotile 2. Ended at the
second stop it kept two, in the rows of macrotiles 0 and 2, and the picture was right. Why is not known.
At all 65 pairs of stops that were read, the pages in use, those of the global list and the free list
were the same at both, and the vertex unit still asked at the second: no page is handed out between
them. The host drove every step there.

A split scene can leave bit 12 of `EVENT_STATUS2` set, which the next TA program would take for its
own and which refuses sleep and unload. So the driver acknowledges it once the flush at the scene's end
is over, for a scene that ends with its own raster and for one drawn whole.

The TA's state goes to the other context by that context's own address register: `0x62C` for the
first, `0x674` for the second.

#### TE steps

**With the TE alone denied** the scene takes a TE step: one more page above ZLS, from its
base N − 477 to at most N − 2.

1. The host reloads the free list and restarts the TA with the vertex data master paused.
2. The TA finishes the work already issued, and if it then idles the idle abort below ends the
   steps.
3. The partial render's end, the whole route or the CSM find resumes the master.

**With both denied** the free list's head (the MTE's last page) is recorded first and the same
step follows. That page is then found as the tail of one region in the scene's stored state (at
the TE's next out of memory, else at the handoff).

The handoff keeps it alone in its region in the TA's context while the other context loads the
state without it (the host edits the stored state and the page table, debugfs `both` and `moves`;
the record is cleared at the render's end).

#### Whole-scene route

A TA that finishes after TE steps since the last render takes the whole-scene route:

1. ZLS back to its base with every data master on (on SGX545 after step 4 and the flush);
2. the handoff without the partial-render flag;
3. the whole scene rendered from the other context;
4. then the state, control and OTPM clears.

The TA's ordinary end (TPC flush) follows and the job completes with no raster of its
own (debugfs `wholes`).

#### Idle-abort route

On the idle-abort route, a TA idle for 10 ms after a TE step, while that scene's steps
are outstanding and no out of memory or TA end is pending, gets ABORTALL alone (debugfs
`idles`; the timer is cancelled when the steps end).

After its partial render, unless both were denied, ZLS goes to 0 so the MTE's next
allocation raises an out of memory at once.

The handling of that out of memory flushes the MTE's CSM into the scene's state-table page, takes
its valid entry's page and region, and with allocations paused moves that page from the TA free list
to the end of its region in the stored state (`finds`, `reissues`). The order is:

1. the host reads the list and counts first;
2. the shortened list is loaded into the TA's view and then, with the same prev and
   counts, into the 3D's, each with the pool sharing compare bits 0x664 written just
   before its load task (5 for the TA's and the 3D's pool one and no host pool);
3. the page joins its region and the state is loaded;
4. ZLS is restored, the TA's free list reloaded from its live registers, and the TA
   restarted.

The order matters when the moved page was the list's tail: with the counts read after the state
load and no live reload, or with the TA's load alone, the 3D's view keeps naming that page as its
tail, and the scene after two reissues is handed page 0xffff (observed).

A TA that finishes before that out of memory drops the search and restores ZLS the same
way before its ordinary end, so the next scene starts at the base. At the step ceiling
the TE is not stepped and the abort below renders instead. A both-denied page in no
region completes the handoff without the move and arms the same search.

#### Partial render (abort)

Otherwise ABORTALL. At `TA_TERMINATE` the TA's DPM state goes through the scene's state
table into the other context, and that context's scene renders:

- without the ISP reset of an ordinary raster;
- with the job's raster registers;
- with its planes stored (and loaded after the first);
- with empty tiles processed;
- with the continuation background after the first.

When the render has ended and freed its pages, the TA's pages must be below the ZLS
base (SGX545: [its own rule](#the-limit-on-sgx545)), ZLS goes back to its base after TE steps,
a control clear follows and the TA restarts.

The scene's own raster after partial renders loads the planes and uses the
continuation; its fence is the job's one fence. `raster_work` writes its registers, not the
microkernel: a 2D job may run beside it, and [the microkernel may be busy feeding
one](../../hardware/microkernel.md#flows).

**Reloading planes.** The renders after the job's first (the later partial renders, and the
whole-scene render and the final raster after a partial render) load what it stored, so their
load bases are the job's store bases (0x484 takes 0x488, 0x48c takes 0x490, ENABLE included) and
their load format its store format (`sgx535_spm_render_build`).

That is the same BO and format for a job that keeps one, and the scratch of a split chain's depth
otherwise; a base the job does not write stays. A whole-scene render with none before it is the
job's first and loads as the client asked.

A job with store format 3 has no planes (`poulsback_reg_planes`), so no render reloads it; the
builder refuses one that would.

#### Failures

These are a loss that resets the core ([recovery](execution.md#recovery)):

- an out of memory of a job that cannot split and has had its resume, if its core has one;
- on SGX545 a scene that stands still, or ZLS out of memory;
- an out of memory of a split scene's TA after its end;
- a scene that goes on after 1024 partial renders;
- a BIF fault;
- a job timeout.

These wedge the engine (HOLD, [the loss](execution.md#the-loss)):

- a `TA_TERMINATE` outside the abort;
- ZLS out of memory on SGX535;
- an out of memory that needs a split while another 3D job is in the engine;
- a DPM fault;
- a TA's end during a split, or a render event that comes twice;
- too little progress on SGX535;
- a failed wait.

In both cases the job's fences complete with `-EIO` so that waiters return, and the job's
buffers, scene and address space are never released.

**Out of memory after the TA's end.** Once a split has ended the TA, it should ask for no page until the
next part. If it raises an out of memory all the same, as during the part's raster, dmesg says
`the TA of a split scene ran out of memory after its end`. This is a loss with recovery on both cores.
Whether such a scene raises that event or its raster only stands until the job's timeout is chance, and
the timeout is recovered, too. The reset makes the lists of pages anew.

**Timeouts.** Each completed partial render re-arms the job's 2 s timeout
(`drm_sched_resume_timeout` in `oom_work`), so a scene that needs several renders is timed per
fill and render, never in total. One that does not finish within 2 s of the last render still
times out.

**A scene that never ends.** A command stream that links back into itself fills the pool again and
again, each time within its 2 s. So a job has 1024 partial renders at most; the end of one more is a loss
with `a scene goes on after 1024 partial renders` in dmesg. If each render empties the pool, such a scene
has filled 32 GiB of parameter memory, at 74 bytes for the smallest triangle more than 400 million
triangles; pages that stay in use make it less. The bound counts parts, not time: one whose parts each
take nearly 2 s keeps the GPU for about 34 minutes.

A job timeout during a split, with TE steps outstanding or with the global list's limit down, first
reads, without writing anything, the event, ISP, DPM, DMS and TE registers of the split and the first
words of the region-header array the ISP reads. dmesg shows them for each such timeout as `split-snapshot`,
debugfs those of the last one. A job that completed meanwhile is no loss and leaves them alone.

### CPU latency limit

While jobs run, and for 100 ms after the last one ends, the engine holds a CPU latency
limit of 10 µs (PM QoS), so the CPUs idle in C1E at most. On this Atom the LAPIC timer
stops in C2 and deeper; the latency limit avoids relying on HPET broadcast wakeups
during engine work ([HW-IRQ-003](../../re/register.md)).

### 2D jobs

**2D jobs.** `SUBMIT_2D` lists up to 256 fills, copies and Overs, with up to 16 surfaces and 16
BOs, for the 2D core on a context.

#### Planning and encoding

The planner (`kernel/engine/poulsback_twod.c`, host-tested) checks them in the ioctl:

- every BO in the 2D class, each listed once with `flags` 0;
- every surface (BO index, offset, stride, size, format) under the encoder's layout
  rules;
- every operation's fields.

It encodes operations through the [2D encoder](../../../src/raster/sgx535/sgx535_2d_encoder.h), one
function a kind: `sgx535_2d_raster_fill`, `_copy` and `_between` for a turned copy and an Over. A
rectangle is clipped to its surfaces and an optional clip, so a no-op encodes nothing.

**Unaligned destinations.** The 2D core writes a destination that starts off a 64-byte boundary
about half as fast ([HW-2D-006](../../re/register.md)). So an operation that does and keeps at
least 192 bytes of 8 rows after clipping becomes two commands: a head up to the boundary and an
aligned body.

Inside one surface a copy toward larger x runs the body first, so neither command overwrites what
the other still reads. Smaller operations stay one command to avoid the second command's
overhead. An Over and a turned copy split alike; each half reads its own part of the source.

**Large operations.** The 2D port holds 128 words. When an operation and what follows it in the job,
scratch tail included, are more, and it writes over 2²¹ pixels after clipping, it becomes strips of
as many whole rows as that holds. Each is split at the boundary as above; a copy toward larger y
inside one surface runs from the bottom. The largest operations, 4064 × 4095 at 32 bpp and
4095 × 4095 in RGB565, are eight strips, and one up to 1920 × 1080 stays whole.

The [microkernel](../../hardware/microkernel.md#waits-and-failures) gives the GPU up after about 151
ms without room in the port, and one running command can keep it full. On a GMA 500 large copies
take 9 to 16 ns a pixel, depending on the stride, the largest at 32 bpp 205 to 233 ms. With 40 small
copies behind it and no strips, the GPU was given up under the job and reset; in strips the same job
ends, and a strip takes up to about 34 ms. On a GMA 600 that copy takes 111 to 114 ms. An operation
that fits the port with what follows needs no strips: no word waits behind it, and strips would only
keep the microkernel feeding for longer. The strips limit one wait for room, not the time the
microkernel feeds a long job.

**Errors.**

| Request | Result |
| --- | --- |
| Any request, on a GPU [without a 2D core](../../architecture/gpu-cores.md#without-a-2d-core) | `-EOPNOTSUPP` |
| A copy between formats, an Over whose source is not ARGB8888 or whose target is RGB565 | `-EOPNOTSUPP` |
| An Over or a turned copy within one BO | `-EINVAL` |
| A malformed request | `-EINVAL` |
| An Over or a turned copy that would write more than `POULSBACK_2D_MAX_SLOW_PIXELS` (2¹⁶) pixels after clipping | `-EINVAL`: a limit far below a strip's. At the [measured rates](../../hardware/2d.md#measured-turned-copies) a command takes about a millisecond, and the slowest of the [narrow and tall ones](../../hardware/2d.md#narrow-and-tall-commands) took 1.8; one would need 2,300 ns a pixel to reach the 151 ms |
| A job that would write more than `POULSBACK_2D_MAX_PIXELS` (2²⁵) pixels after clipping (each command's count from `sgx535_2d_raster_clipped`) | `-EINVAL`; this is about half a second of the core, a quarter of the job timeout |

#### Fences and the scratch page

The kernel derives each BO's fence usage from the operations: a destination writes,
everything else reads. One surface onto itself copies as if through a temporary, and the
kernel picks the copy order. Two different views of one BO are refused.

A job that encodes anything ends with a 1×1 fill of the file's scratch page at
`TWOD_REQ_BASE` (`0xD0000000`, mapped in the address space of every file on a core with a 2D core). This is because
the 2D core touches the last page a job wrote again when the next 2D job starts, under
that job's directory ([HW-2D-004](../../re/register.md)).

#### Clients

- The X server's DDX submits the Present copy of each windowed GL frame as a 2D job on
  its own context ([graphics](../mesa/index.md)). Mesa's images are 2D-class BOs, so the
  copy reads the client's buffer in X's file.
- The DDX's own jobs are EXA's fills and copies, [plain Overs and turned
  copies](../mesa/x-rendering.md#composites-on-the-2d-core), and the copies to and from its stages.
- Mesa's 2D jobs on its engine context are `pipe->blit`'s copies between its own images, the copies
  and clears of a [drawable over 2048](../mesa/frames.md#wide-window-stage), and [staged
  reads](../mesa/index.md#staged-reads-of-write-combined-images).
- The VA-API driver's are [staged reads](../video/va-driver.md#staged-reads-through-the-2d-core) and
  the copy of a [skipped VC-1 picture](../video/va-driver.md#vc-1-skipped-pictures).

#### Running a 2D job

2D jobs ride the context's 2D entity on the 2D scheduler. A context's 3D and 2D jobs are
ordered by their buffers' reservations, not by the context.

A 2D job never overlaps a TA pass: the 2D core writes through `BANK0.TA` and reads
through `BANK0.2D` ([HW-ADDR-004](../../re/register.md)). It starts at once when no TA
pass runs, else when that pass finishes, before the next waiting TA. Its 2 s timeout
counts from that start ([on 6.1 and 6.6](execution.md#deciding-the-loss)); a timeout while it waits
is spurious.

The start:

- drains CPU write-combining with `mb()`; WB BOs need no cache maintenance
  ([HW-CACHE-002](../../re/register.md));
- refuses to start unless the core is idle with an empty slave port (`SOCIF` `0x80`);
  a refusal wedges the engine with no register written;
- points `DIR_LIST_BASE1` at the file's directory and TA and 2D at slot 1 (`BANK0`
  `0x0001FF1F` alone, `0x00010F1F` during a raster pass);
- reads the `BLIT_STATUS` count.

A work item then feeds the words to the slave port (`0x4000`), at most `0x60` per burst
and no more than `SOCIF` has room for. Each bit-27 interrupt either requeues the feeding
or completes the job: the count must have advanced by 2 per command and the
core must not be busy. A count past the plan wedges the engine.

A job whose operations were all clipped away starts nothing: it signals when the 2D job run before
it signals (at once when that one has), so 2D fences signal in order and a clipped job's fence never
stands in a reservation for a job still writing.

### Resident USSE microkernel

**Resident USSE microkernel (`mk=1`, default).** On SGX535, at bring-up and at every wake the engine
loads its [resident microkernel](../../hardware/microkernel.md) into 16 pages linked into
the kernel directory. `HOST_ENABLE` and `EVENT_PDS_ENABLE` (`0x0a58`) then split the
events disjointly. The microkernel:

- starts a job's raster pass when its TA pass finishes (standalone, or pipelined beside
  the previous job's raster);
- merges the two 3D completion events into one `EV_SW_EVENT` interrupt;
- starts up to two waiting 3D jobs of the same address space at the previous job's 3D
  completion ([job chain](../../hardware/microkernel.md#job-chain));
- feeds and chains up to four 2D jobs of at most 1024 words.

On the SGX545 its [own image](../../hardware/microkernel.md#the-sgx545s-image) does the first two: a scene
raises one interrupt instead of two there. It also runs the register
steps of a [split scene](#split-scenes), four commands for a part without a raise of the limit.

The host keeps out of memory, faults and every decision. A 2D job over that size and a
partial render hand the events back to the host for their duration; the register steps of a
partial render and of a whole-scene render still run in the microkernel, those of the scene's
own raster after partial renders on the host.

Each microkernel register poll gives up after about 151 ms (SGX545: 55 ms), below the host's 200 ms
synchronous wait and 2 s job timeout. The abort is a loss, which
[recovery](execution.md#recovery) covers once the engine is ready.

`poulsback.mk=0`, a read-only parameter set at load, runs the host-driven
`EV_TA_FINISHED` / `EV_DONE` / `EV_TWOD_COMPLETE` paths with one 2D credit, for debugging
and comparison.

### Engine debugfs file

`dri/N/poulsback_engine` shows the engine's state, counters and key registers
([diagnostics](diagnostics.md#engine-debugfs)), and `dri/N/poulsback_mk` the
[microkernel's](../../hardware/microkernel.md#debugfs) ring and counters.
