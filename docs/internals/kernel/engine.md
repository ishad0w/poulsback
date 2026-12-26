# Kernel GPU engine

The execution engine runs every 3D and 2D job on the SGX535 graphics core. It sits between the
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

### Clock gating at load

Before the probe's reset, every load programs the SGX clocks, whatever the BIOS or an
earlier unload left:

1. `CLKGATECTLOVR` ← 0, on Poulsbo and Tunnel Creek; on Oak Trail it keeps the firmware's value;
2. `CLKGATECTL` ← `0x00111111` (every unit's clock on).

### Idle power-down

The engine can power the SGX down when it has been idle for a while.

The module parameter `gpu_idle_off_ms` sets the delay after the last job:

| Value | Effect |
| --- | --- |
| -1 (default) | 1000 ms on Oak Trail, where the island can be cut; never on Poulsbo and Tunnel Creek, which have no island the driver can cut; stopping only the clocks there is not measured (a delay set there does nothing, and the kernel log says so once per value) |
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
- the two `drm_sched` schedulers, with a 2 s job timeout. A split scene's timeout
  counts again from each completed partial render; see [out of memory](#out-of-memory).

**Register programming** needs the GPU as probe left it: core `0x01130000` rev
`0x00010201`, reset released, no event pending, `BANK0` 0. The steps are:

1. use the freshly zeroed areas, or zero and flush the DPM tables again on
   reprogramming (the pool's pages are reused uncleared while running anyway);
2. program the USE code windows (bank 3 + 2*w* vertex, 4 + 2*w* pixel, *w* = 0–5,
   from `0x40000000`), the unused banks 0 to 2 (address 0, unmapped) and `PDS_EXEC_BASE`;
3. run engine121's 17-action enable program;
4. put the kernel directory in `DIR_LIST_BASE15`, route every requester there
   (`BANK0` `0x000FFFFF`), set `TA_REQ_BASE`, pulse `INVALDC` with readback;
5. write the pool sharing compare bits `0x664` = 5 (as EMGD's pool loads do before
   each load task), then run the 21-action DPM program with its thresholds (TA and
   global beyond the pool, ZLS = pages − 477, PDS = ZLS − 473);
6. bind the engine's IRQ route (once) and set the static enables, `HOST_ENABLE2` `0x10` first:
    - with the default resident microkernel (`mk=1`): `HOST_ENABLE` `0x1200700E`, and, once the
      microkernel's [start-up](../../hardware/microkernel.md#start-up) finished, `EVENT_PDS_ENABLE`
      `0x08040001` (disjoint host/MK event masks);
    - with `mk=0`: `HOST_ENABLE` `0x1A04300F`.

A refused allocation returns everything ([claim](#claim-and-unload)); the microkernel's 16
pages are allocated with `mk=0` too. A failure of a programming step keeps what was
allocated or written and leaves the engine wedged (HOLD), which is
[the loss](execution.md#the-loss).

Each context has a 3D scheduler entity and a 2D entity; creating one also links the
device mappings into the file's directory.

A job timeout is a loss: the core is reset ([recovery](execution.md#recovery)) or the engine is
held, and no job is retried. A timeout of a job whose fence already signalled is spurious:
the job stays for the scheduler's cleanup and nothing stops.

**Owner change.** The DPM tables are mapped in every file's directory, so any job's USE or
PBE stores can reach them. Each address space has a serial that is never 0 and never reused
(not its pointer). The engine records the tables' owner:

- 0 after a DPM load (bring-up, wake, reload);
- the serial S while every 3D job since then (TA or raster-only) came from S;
- mixed once jobs of two spaces ran.

A TA of S uses the tables as they are only while the owner is 0 or S. Otherwise it joins
no raster and the MK chain refuses it (`NO_VM`), so it starts alone, with no DPM context
held. There, before the ZLS restore and the root clear, the engine:

1. zeroes and flushes the table pages the free lists use (pages 0–7: 8192 entries of 4 bytes for the
   8192 pool pages);
2. writes `0x664` = 5;
3. runs the same 21-action DPM program as bring-up step 5.

The owner becomes S and ZLS is back at its base. A failure is the loss, as in bring-up.

debugfs reports the count and the longest reload (`dpm_reloads`). Jobs of one space never
reload; the parameter pool itself stays uncleared
([limits](../../using/limits.md#isolation-between-clients)).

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
- **No progress is a HOLD.** When no job ends and no
  [split scene](#split-scenes) finishes a render for two job timeouts and 100 ms, the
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
- `USE0_DM_SLOT` and `USE1_DM_SLOT` (`0xaaaaaaaa` with no task in any USSE slot, the
  microkernel's own included);
- the microkernel ring's unconsumed commands.

An unacknowledged event, a busy 2D core, a BIF fault, a USSE task or a pending command
refuses it with nothing written. Otherwise it writes the EMGD deinit sequence:
`0xa58`, `0xa68`, `0xa6c`, `0xa70`, `0xa48`, `HOST_ENABLE`, `HOST_ENABLE2`,
`CLKGATECTL` ← 0. With no event raised no microkernel task can start after the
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
- if no video, GEM, display or overlay owner prevents it, the display side, IRQ
  handler and [I²C adapters](execution.md#bus-transfers-at-unload) are released;
- the driver logs `GPU engine kept at unload`.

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
fence.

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

The kernel derives tile, macrotile and scene words from the job's size. Kicks, resets,
routing, DPM, code banks and enables are kernel-owned.

#### Kernel programs and the scene buffer

The kernel appends engine121's TA and resident raster programs (scene, DPM state,
caches and kicks). The raster frees the parameter pages in the DPM context the TA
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
- per phase, exactly the registers of that phase's table: all 7 TA and all 26 raster
  registers, each once.

A job inherits no register state from an earlier job, so an incomplete set is refused
before anything is queued. A register's `bo` is a one-based index into the BO list,
not a GEM handle; `bo_offset` must be inside that BO. A plain register has `bo = 0`
and `bo_offset = 0`.

**ZLS extent.** A ZLS base (`0x484`-`0x490`) bound to a BO has the frame's ZLS extent
behind it:

- rows of `ZLSCTL`'s extent plus one tiles of 16 pixels (at least the width rounded
  to 32);
- the height rounded to 32;
- 2 bytes per element for 16-bit depth and 4 otherwise.

That is the backing the user driver allocates for each base, as the vendor stack's surface rounds
both axes to 32.

That size holds because every render is one sample per pixel over the job's own tiles: `TE_AA`
(`0x204`), `3D_AA_MODE` (`0x42c`) and `ISP_RENDER` (`0x404`) admit only 0, and the kernel writes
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

Its raster program is the TA → 3D job's with two changes:

- `DPM_3D_DEALLOCATE` = 0;
- `ISP_RGN_BASE` at a region table in the scene's raster-only area.

**Region tables.** The raster-only area follows both region-header arrays and has room
for one header per tile of the largest render. It keeps up to eight tables, one per
tile box, each on a 64-byte boundary. A table holds one EMPTY header per tile of its
box, in rows, with X and Y in 8-pixel units, and marks the last LASTREGION.

Before the kick, the raster's work item points the job's `ISP_RGN_BASE` at its box's table. On a
miss it first writes that table after the last one (back at the area's start when it would not
fit) and forgets every table whose bytes it overwrites, the oldest record giving way to a ninth
box. So only the background object and the pixel program draw.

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
planes.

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

Only a job with planes and a continuation can be split by partial renders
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
([flows](../../hardware/microkernel.md#flows)). The other starts run on the engine's work items.
Two of them share one ordered queue:

1. a raster (`raster_work`: DALLOC, the ISP reset, the raster program; their waits
   poll, so not in hard IRQ);
2. then a TA (`start_work`).

So on this queue a raster always kicks before the TA the same event lets start. The feeding work
item (`twod_work`), on an ordered queue of its own, starts the 2D jobs that `run_job` did not.

**TA start.** A TA points `DIR_LIST_BASE0` at the file's directory and `BANK0.TA`/`.3D`
at slot 0 (`0x000F0F0F`), pulses `INVALDC` and runs the TA program; beside a raster it
keeps the directory. After the program and before the kick the USE cache is invalidated. Beside a
raster the engine does both with the 3D's USSE idle:

1. `DMS_CTRL` stops the PDS issuing tasks;
2. both pipes' pixel queues drain and their task slots go idle;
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

A program's waits sleep between reads from the first, except the TA program's, which first read the
register up to 20 times: the clears it starts are expected within a few reads, and a sleep costs
more. The raster program never spins: a spin there hung the GPU on ordinary jobs (seen on one
Poulsbo machine).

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
the job can split (planes and a continuation).

#### Waiting for a raster

- **Beside a TA job's raster** (running or due: no TA job is queued during a TA), the TA
  restarts when that raster has freed its pages.
- **With only raster-only rasters ahead** (they free none), the TA waits until they have
  drained: a split would render its scene before them, and they read what jobs ahead of
  it wrote, which it may read as well.

#### No raster running or queued

- A job that can split (planes and a continuation) splits at once.
- One that cannot takes one resume instead: ZLS raised into the reserve (N − 4), the
  free list reloaded and the TA restarted. ZLS goes back down at a TA that starts with no
  raster running or queued (no TA joins a raster until then), and its next out of memory
  is refused.

The [partial-render contract](../../re/findings/partial-render.md) distinguishes the DPM
requester states. When no other job holds a DPM context, the host waits for the
allocation state to settle and reads the requester.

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

1. ZLS back to its base with every data master on;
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
base, ZLS goes back to its base after TE steps, a control clear follows and the TA
restarts.

The scene's own raster after partial renders loads the planes and uses the
continuation; its fence is the job's one fence. The host writes its registers, as for every raster
`raster_work` starts: a 2D job may run beside it, and [the microkernel may be busy feeding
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

- an out of memory of a job without planes or continuation that has had its resume;
- a BIF fault;
- a job timeout.

These wedge the engine (HOLD, [the loss](execution.md#the-loss)):

- a `TA_TERMINATE` outside the abort;
- ZLS out of memory;
- a DPM fault;
- a render event or out of memory that does not fit;
- too little progress;
- a failed wait.

In both cases the job's fences complete with `-EIO` so that waiters return, and the job's
buffers, scene and address space are never released.

**Timeouts.** Each completed partial render re-arms the job's 2 s timeout
(`drm_sched_resume_timeout` in `oom_work`), so a scene that needs several renders is timed per
fill and render, never in total. One that does not finish within 2 s of the last render still
times out.

A job timeout during a split, or with TE steps outstanding, first reads, without writing
anything, the event, ISP, DPM, DMS and TE registers of the split and the first words of the
region-header array the ISP reads. dmesg shows them for each such timeout as `split-snapshot`,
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

It encodes operations through the [2D encoder](../../../src/raster/sgx535_2d_encoder.h), one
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
`TWOD_REQ_BASE` (`0xD0000000`, mapped in every file's address space). This is because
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

**Resident USSE microkernel (`mk=1`, default).** At bring-up and at every wake the engine
loads its [resident microkernel](../../hardware/microkernel.md) into 16 pages linked into
the kernel directory. `HOST_ENABLE` and `EVENT_PDS_ENABLE` (`0x0a58`) then split the
events disjointly. The microkernel:

- starts a job's raster pass when its TA pass finishes (standalone, or pipelined beside
  the previous job's raster);
- merges the two 3D completion events into one `EV_SW_EVENT` interrupt;
- starts up to two waiting 3D jobs of the same address space at the previous job's 3D
  completion ([job chain](../../hardware/microkernel.md#job-chain));
- feeds and chains up to four 2D jobs of at most 1024 words.

The host keeps out of memory, faults and every decision. A 2D job over that size and a
partial render hand the events back to the host for their duration; the register steps of a
partial render and of a whole-scene render still run in the microkernel, those of the scene's
own raster after partial renders on the host.

Each microkernel register poll gives up after about 151 ms, below the host's 200 ms
synchronous wait and 2 s job timeout. The abort is a loss, which
[recovery](execution.md#recovery) covers once the engine is ready.

`poulsback.mk=0`, a read-only parameter set at load, runs the host-driven
`EV_TA_FINISHED` / `EV_DONE` / `EV_TWOD_COMPLETE` paths with one 2D credit, for debugging
and comparison.

### Engine debugfs file

`dri/N/poulsback_engine` shows the engine's state, counters and key registers
([diagnostics](diagnostics.md#engine-debugfs)), and `dri/N/poulsback_mk` the
[microkernel's](../../hardware/microkernel.md#debugfs) ring and counters.
