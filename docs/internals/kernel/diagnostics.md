# Kernel diagnostics

This page lists what the kernel module reports about itself and how to read it. Use it
when a device run fails, when you need to know what the GPU engine is doing, or when you
measure where time goes. The kernel observations are:

- error-site records in dmesg;
- the cached lifecycle log behind the `debug` parameter;
- engine debugfs;
- run metrics and engine transition records;
- the hang dump, the record of what the GPU was doing when it was lost;
- the [display state and timing files](display.md#static-source-and-cache-custody).

These observations do not select a different execution path.
[Diagnostics](../../development/diagnostics.md) owns the common rules for observations;
[tests](../../development/tests.md) own check procedures. The last two sections say how
to build the module from current sources and how host tests run kernel code.

## Error-site records

An error-site record names the source line where a kernel error was produced, so a
failed device run can be traced to its first error without a new status field.

### Errors: `POULSBACK_ERRSITE()`

Error origins are wrapped in `POULSBACK_ERRSITE()` from
[`poulsback_errsite.h`](../../../kernel/debug/poulsback_errsite.h). In a Kbuild object
each wrapped site that produces its error logs one constant
`poulsback errsite <error> <file>:<line>` record to dmesg at `KERN_NOTICE`.

- Each site is rate-limited on its own (`printk_ratelimited`), so a site's first
  records still reach dmesg while a client failing at ioctl rate cannot fill it.
- Whatever reaches dmesg, each site also keeps its cumulative hits and first time in
  [run metrics](#run-metrics), so a flood that overruns dmesg loses neither.
- The record adds no device access or allocation.

### Refusals: `POULSBACK_REFUSE()`

A refused request is wrapped in `POULSBACK_REFUSE()` instead. The main groups are:

- a caller's arguments, handles, syncobjs or registers that the render-node ioctls
  (`SUBMIT`, `SUBMIT_2D`, BO, context and PRIME) refuse;
- a full display domain (`-ENOSPC`), which the caller may retry;
- a framebuffer, or a commit on the primary plane, that the display checks refuse (the overlay
  plane's check writes a DRM debug line instead);
- a picture or its buffers that the video ioctls refuse.

It logs the same record, only while the `submit` category is set, so the product's
default (0) logs no refusal. A refused shader instruction has one more line under the same category and
limit: the buffer's handle, the byte offset and both words. `tools/usse_decode.py --core sgx535`, or
`--core sgx545`, names them, and [checked code](memory.md#checked-code) says what each core lets
through. No category turns the check off.

Builds without Kbuild, including host tests that compile kernel sources directly, use
the plain error value for both. A record names where an error was produced; it does not
classify completion or a hardware fault.

## Debug parameter and lifecycle log

The `debug` module parameter turns optional logging and counting on by category. This
section lists the categories, then describes the lifecycle log they control.

### The `debug` parameter

`debug` is the module's logging/metrics parameter
([`poulsback_debug.c`](../../../kernel/debug/poulsback_debug.c)):

| Property | Value |
| --- | --- |
| Type | a mask of the categories in [`poulsback_debug.h`](../../../kernel/debug/poulsback_debug.h) |
| Default | 0 |
| Mode | `0600`, writable at runtime by `CAP_SYS_ADMIN` |
| Set | `/sys/module/poulsback/parameters/debug`, or `poulsback.debug=` at load |

`debug` changes logging and counting only. For device runs, `debug=0x28` (submit,
dmesg) is a useful setting, not everything:
[modes and outputs](../../using/troubleshooting.md#modes-and-outputs) lists each mode,
severity and cost. Everything on is `debug=0xff`.

A separate parameter, `poulsback.mk` (boolean, default `1`, read-only at runtime),
selects the [resident microkernel](../../hardware/microkernel.md) or `mk=0`'s
host-driven event paths.

| Bit | Category | Effect |
| --- | --- | --- |
| `0x1` | core | Deliver every epoch and lease record, not only errors and reasons |
| `0x2` | mmu | BO/VM/context/job/hardware-fence lifetime at opt-in `pr_debug` sites; requires the standard dynamic-debug callsites enabled |
| `0x4` | engine | Keep the [engine transition records](#engine-transitions) (`poulsback/transitions`); the ring is allocated at the first `SUBMIT` or `SUBMIT_2D` with it set |
| `0x8` | submit | Log refused requests (`POULSBACK_REFUSE`) |
| `0x10` | display | Keep the vblank and flip timing records (`dri/N/poulsback_flips`); without it the vblank interrupt reads no pipe position for them |
| `0x20` | dmesg | Also print delivered lifecycle records to dmesg, rate-limited |
| `0x40` | metrics | Count [run metrics](#run-metrics) and print them in `poulsback/metrics` |
| `0x80` | spm | At each partial render's handoff, print the state the render loads (after both were denied, inside the page move, before the TA's state replaces it): each region's count and tail page and that page's last words (`spm tails`). Not a termination check: a tail page holds many tiles' stream ends and reused words from older streams; the header's `both` and `idle` are the route on entry; reads only |

### The `mmu` callsites

The `mmu` callsites are privileged, root opt-in kernel diagnostics and may contain raw
object-pointer identity tokens (`%px`). They are not a public userspace protocol or part of a
normal application flow. Enable the existing dynamic-debug callsites as well as the category
before interpreting their presence or absence.

They use existing object/accounting fields, without a new resource counter or diagnostic
endpoint.

A job-release checkpoint binds its still-owned hardware fence before putting that reference; the
fence's last-owner callback may follow it. Reaching these logical release boundaries does not
establish physical slab or page-cache reclaim.

### Lifecycle log

The source epoch ([`poulsback_source_epoch.c`](../../../kernel/source/poulsback_source_epoch.c))
is the lifecycle log's only producer.

- Bind, unbind, PM entry, quiesce and loss produce epoch records.
- The engine's claim (`poulsback_epoch_executor_claim`) and its release
  (`poulsback_epoch_executor_release`) produce a lease record each.
- A record carries the epoch, the claimed flag (as `state`), the error and the loss
  reason.
- Records with an error or a reason are delivered whatever the mask.
- Module load starts the log and module exit stops it.

**Removal records.** On an ordinary removal of a bound device, the epoch records
(`kind=1`) with reason 4 (`POULSBACK_EPOCH_REMOVE`) describe quiesce, loss and unbind. With
`debug=0x20` they appear as `poulsback: diag seq=… kind=1 … reason=4` lines.

| Record | Ordinary removal |
| --- | --- |
| Quiesce | reports `-EBUSY` while the engine holds its claim |
| Loss | after a successful engine release, reports `-ESTALE` |
| Unbind | records success with the claim clear |

These records describe removal, not a fault. If engine teardown retains the SGX claim,
both quiesce and the subsequent loss record retain claimed state. Epoch close cannot
unbind; do not expect the ordinary three-record sequence. See
[unload and retention](engine.md#p3-engine).

**Delivery and the cache.** Delivered records enter a 64-entry ring and leave it from a
worker, outside the producer's locks, to the `poulsback:poulsback_cached_lifecycle` tracepoint
and, with `dmesg`, to dmesg.

While the module is loaded, `/proc/poulsback_cached_lifecycle` (`CAP_SYS_ADMIN`) prints a
snapshot of the cache without MMIO:

1. a header line (`schema=poulsback-cached-lifecycle-v3`, the parameter as `debug=0x…`, and
   the seen, ring, delivered, dropped and error counts);
2. the last record of each kind;
3. the last error record;
4. the ring's records.

## Engine debugfs

The engine's debugfs file shows the [GPU engine](engine.md#p3-engine)'s state, counters
and key registers.

`dri/N/poulsback_engine` in the DRM debugfs directory (mode `0444`) appears with the
boot's first `CONTEXT_CREATE`, once the engine is ready or has wedged during bring-up.
Each read prints the engine's counters, taken under its lock.

The powered-off or failed-restore guard suppresses MMIO. An ordinary wedge still marked
powered can leave the listed read-only registers live
([`poulsback_engine.c`](../../../kernel/engine/poulsback_engine.c), `engine_show`).

The lines are:

| Line | Fields |
| --- | --- |
| `jobs`, `oom_resumes`, `zls_raised`, `ta_pages`, `max` | 3D jobs completed, raster-only ones included; TA out-of-memory resumes into the ZLS reserve; whether ZLS is raised now, or on SGX545 the global list's limit moved; the parameter pages (`DPM_PAGE_STATUS` bits 31:16 at TA finished) of the last TA pass that the host ended, and the most any of those took. TA passes the microkernel ends, the default route, do not update them |
| `partials` to `nostore_partials` | Partial renders and split scenes, [field by field](#the-partials-line) |
| `cpu_us_per_job submit`, `run`, `raster`, `(submits N)` | Mean kernel CPU µs in `SUBMIT` (per submit), in the host's TA starts (the start work item or `run_job`) and in its raster starts (at once, and in the raster work item; both per completed 3D job; a raster the microkernel starts adds nothing); the submit count |
| `submit_us_per_job begin`, `resolve`, `build`, `push`, `bos_per_job` | The `SUBMIT` mean split by phase, in µs per submit: the argument checks, the scene size and the job with its context (on the first call also the engine's bring-up); the BO lists, their resolve and the query checks; the register tables and the kernel's programs; the push (reservations, dependencies, queueing). Then the mean count of BOs a `SUBMIT` listed |
| `twod jobs`, `submits`, `words`, `irqs`, `busy_waits`, `cpu_us_per_job submit`, `run` | 2D jobs completed and `SUBMIT_2D` calls; words fed to the slave port; bit-27 events and completions whose count was reached while the core was still busy, both only for jobs the host feeds (for the microkernel's see [`poulsback_mk`](../../hardware/microkernel.md#debugfs)); mean kernel CPU µs per `SUBMIT_2D`, and in starting and feeding (the feeding work item or `run_job`) per completed 2D job |
| `polls` | The register waits, [field by field](#the-polls-line) |
| `state`, `error`, `bringup_us`, `irqs` | `ready`, `recovering` (an [SGX recovery](execution.md#recovery) between its loss and its end) or `wedged`; the first error (the cause; later ioctls and jobs fail with `-EIO`, [the loss](execution.md#the-loss)); the bring-up time; engine interrupts handled |
| `recovery` | [SGX recovery](execution.md#recovery), [field by field](#the-recovery-lines) |
| `power off`, `downs`, `wakes`, `kept_on`, `wake_us avg`, `max`, `idle_off_ms` | [Idle power-down](engine.md#p3-engine): 1 while the SGX is powered down (then the file ends after `dpm_lists`: the lines below it read registers); power-downs and wakes; power-downs an idle readout refused; the wake time, from power-up to programmed; the delay in effect (0: never) |
| `lost` | What the loss holds, [field by field](#the-lost-line) |
| `last_event`, `fault … at …` | The last two event status words; BIF fault status and address, set by a fault (0 before) |
| `fault_cause` | Only after a fault: [its cause in words](../../hardware/memory.md#fault-causes), from the status alone |
| `mk_protect_faults` | BIF faults inside the microkernel's address window: the page protection refused a requester |
| `faults`, `irqs_missed` | BIF faults since the engine started; events that raised no interrupt and that a job's timeout, or for the microkernel's event a look before it, served ([a core without a fault event](execution.md#a-core-without-a-fault-event)) |
| `root` | The scene root's CPU clears, [field by field](#the-root-line) |
| `dpm_lists switched`, `max_ns`, `made`, `max_ns`, `shown_again`, `taken`, `broken`, `late` | Software state, printed also while powered down. The free lists at an [owner change](engine.md#bring-up): lists loaded as their space left them, lists made anew (each space's first TA is one), and the longest of each in ns; lists that a raster-only job of another space had put out of reach and that were only mapped again; lists that were left with pages missing; lists whose last two pages did not name each other or, which only a build with `POULSBACK_SELFCHECK` looks for, whose links did not lead through all pages; lists whose last link reached memory only after a wait |
| `overlap twod_in_raster`, `ta_beside_3d`, `ta_deferred`, `base1` | 2D jobs the host started while a 3D job ran (in its raster pass; one the microkernel starts right after another is not counted); TA passes started beside another job's raster pass; TA starts beside a raster put back because the 3D's USSE did not drain within 100 ms, each started alone later ([TA start](engine.md#job-starts-and-register-waits)); `DIR_LIST_BASE1`, the last 2D job's directory |
| `bank0`, `base0`, `base15`, `directory` | `BANK0` routing, the directory bases of slots 0 and 15, the kernel directory's physical address |
| `host_enable`, `event` | `HOST_ENABLE` and `HOST_ENABLE2`; `EVENT_STATUS` and `EVENT_STATUS2` |
| `dpm 620`, `624`, `628`, `668` | DPM threshold registers at those offsets (`0x624` is ZLS) |
| `dpm context_id`, `shadow`, `next TA`, `pb_base`, `pages` | Live DPM context selector, its software shadow, the next TA's context, `0x664` (the pool sharing compare bits, 5 from bring-up) and the page-status word `0x724` |
| `diag isp_depthsort`, `dpm_pt` ... `boot`, `now` | Read-only probes: `0x4E8` (ISP depth sort, never written by the driver); the DPM page table's entries 0, 1, N − 2, N − 1, N and N + 1 (N = 8192 pool pages), read right after the DPM program and at read time |
| `core_id`, `revision` | Live SGX `CORE_ID` and `CORE_REVISION`, read with the request-base dump; bring-up admits only the supported identity |
| `req twod`, `ta`, `3d`, `pds` | 2D, TA and 3D request bases and `PDS_EXEC_BASE` |
| `twod blit_status`, `socif` | The 2D core's `BLIT_STATUS` (completed count, busy bit 24) and `SOCIF` (free slave-port slots) |
| `use dms`, `dm_slot`, `serv_pixel`, `pds`, `use_moe` | `DMS_CTRL`, every pipe's task-slot register, then every pipe's pixel-queue register (two pipes on SGX535, four on SGX545), the PDS status and the `USE_MOE` register |

### The `partials` line

| Field | Meaning |
| --- | --- |
| `partials` | Partial renders |
| `spm` | The split's current phase (0 outside a split, so 0 after a finished partial render) |
| `requesting`, `pages` | The DPM requester word read at the last out of memory that the split code handled (also one that only stepped the TE); the parameter pages still in use after the last split render |
| `te_steps`, `both`, `moves`, `wholes`, `idles`, `finds`, `reissues`, `globals` | The [partial-render](engine.md#out-of-memory) route counters; on SGX545 `te_steps` counts the [raises of the limit](engine.md#the-limit-on-sgx545), and `globals`, 0 on SGX535, how often [that of the global list went down](engine.md#the-limit-on-sgx545) before a split |
| `mask_partials` | The partial renders of jobs whose draws cut the draw mask |
| `mask_noscratch` | Those of them without the mask scratch, whose later renders lose the mask ([the draw mask](engine.md#the-draw-mask-across-partial-renders)) |
| `nostore_partials` | The partial renders of jobs whose own `ZLSCTL` has no store bit, which store their planes only for the split |

With the microkernel, `spm_runs` in `poulsback_mk` counts the register segments it ran for partial
and whole-scene renders; the raster that ends a split scene adds none.

After a job timeout during a split, or with TE steps outstanding, the file also has a
`split-snapshot` line with the registers read at the last such timeout ([failures](engine.md#failures)).

### The `polls` line

This line covers the register waits (one poll: a 1 ms spin, then sleeps between reads). The times
are wall time, including any interrupt taken meanwhile.

| Fields | Meaning |
| --- | --- |
| `tpc_flush count`, `late`, `max_ns` | The TPC flush of a TA the host ends (the microkernel does its own, not counted here): written at TA finished, waited for in `ta_end_work` (or the split's TA end) with IRQs on; the waits, those its first read did not end, the longest in ns |
| `usse_drain count`, `slept`, `max_ns` | The USSE drains before a TA beside a raster (the 3D's DMS stays disabled meanwhile; one per TA started beside a 3D job, also before its raster starts): the waits, those past the spin, the longest in ns |
| `dpm_load count`, `slept`, `max_ns` | The DPM free-list loads: the waits, those past the spin, the longest in ns |
| `rasters_now`, `rest`, `later ta`, `split`, `busy`, `table`, `mk`, `turn` | The host's rasters started [under the lock of their event](engine.md#raster-start); those of them whose program the raster work item finished; those left to it whole, by reason (`turn`: a raster-only job whose start would turn the links) |
| `raster_late count`, `max_us` | Only on a core whose raster can work on after its events (SGX545): how many did, and the longest in µs; 100 is the wait's limit |

### The `recovery` lines

| Field | Meaning |
| --- | --- |
| `recovery enabled` | The `gpu_recovery` parameter |
| `recoveries` | Recoveries that made the engine ready |
| `failures` | Recoveries that ended in a HOLD |
| `storms` | Losses a HOLD took because of the 60 s limit |
| `absorbed` | Loss reports a pending or running recovery absorbed |
| `failed_jobs` | Jobs failed and released at losses or in `run_job` for a held space |
| `retained` | Jobs held with their address space by recoveries that succeeded |
| `cause`, `ret` | The last recovery's cause and result |
| `late` | The last recovery: a loss the interrupt reported after its program enabled the host's interrupts |
| `pending` | BIF faults pending at a reset's start (counted over all recoveries) |
| `drain`, `drain_total` | Faults drained in the last recovery, and in all recoveries |
| `spank_clears` | Faults the wake path's own reset cleared (over all recoveries) |
| `reset_us`, `total_us` | The last recovery: the reset's time and the time from the loss to ready, in µs |
| `spaces` | The address spaces the boot's recoveries held (at most 16) |
| `ceilings` | The losses a HOLD took because they would have held more |

Then one `recovery drain N stat … addr …` line per drained fault (the first eight), and after a
recovery `recovery regs` with the registers read at the reset's start, each by its offset on this core.

### The `lost` line

| Field | Meaning |
| --- | --- |
| `lost held` | Jobs stopped with the engine (their fences read `-EIO`) |
| `kept_maps`, `kept_bytes` | Mappings and their bytes that closes kept after the loss (a BO kept in two address spaces counts twice) |
| `kept_spaces` | Address spaces kept whole |
| `held_bytes` | The bytes of the BOs the loss keeps alive, each once: an unreleased job's or a kept mapping's (pinned pages from the WC page pool or the colour pool, not shmem) |
| `fb_held` | Framebuffers whose retire failed and stay mapped (`framebuffers … held` in `poulsback_display`) |
| `fb_pending` | Destroyed framebuffers whose retire is still in flight (destroyed − freed − held, signed: not one snapshot) |

All are 0 until a loss, except `fb_held` and `fb_pending`: any failed or unfinished retire since
load, whatever the cause. The line reads software state only (no modeset, GTT or admission lock, no
MMIO).

### The `root` line

This line is software state, printed also while powered down.

| Field | Meaning |
| --- | --- |
| `root skips` | TA starts (engine ready) that skipped the [scene root](engine.md#kernel-programs-and-the-scene-buffer)'s CPU clear |
| `clears first_use` | Clears at the scene's first use |
| `partial` | Clears after a split or partial render |
| `oom_abort` | Clears after an out of memory or a TA that did not end ordinarily |
| `recovery` | Clears after an engine program or loss |
| `other` | Clears for a root larger than the area the last ordinary TA left zero or the restart of a TA start put back (`ta_deferred`) |
| `violations` | Skips whose root held a word anyway (`POULSBACK_SELFCHECK` builds only, then cleared; 0 otherwise, see below) |

**Self-check builds.** The `violations` count of the `root skips` line is 0 unless the
module is built with `POULSBACK_SELFCHECK`:

- the product module is built without it;
- a probe module is built with it through `tools/build-kernel.py --selfcheck`, recorded in
  the build report's `selfcheck`;
- the release packaging and the quality gate always build without it, the release
  kernel receipt's `kernel_selfcheck` false.

### Other debugfs files

`dri/N/poulsback_mk` in the same DRM debugfs directory (mode `0444`) reports
the resident microkernel's ring and counters without MMIO; it takes no commands.
Its fields are listed with the [microkernel](../../hardware/microkernel.md#debugfs). The `mk`
module parameter (read-only, `0444`) is a load-time diagnostic switch:
`poulsback.mk=0` runs the host-driven event paths ([`mk=0`](../../hardware/microkernel.md#module-parameter-mk0)).

`dri/N/poulsback_video` (mode `0444`) prints the video decoder's state, chip and ring sizes, the
counts of the `video.*` [metrics keys](#run-metrics) as `name: value` lines, and `fw_scratch`,
with any `debug` mask.

The read-only `poulsback_display` endpoint may clear a latched underrun bit on an enabled pipe
without a held owner; it preserves the bit on a held pipe. See [the display debugfs file](display.md#the-display-debugfs-file).

## MSVDX initialization note

The video decoder (MSVDX) logs these notes:

- With the `0x20` debug bit set, a successful Lincroft or Tunnel Creek VDC clock-gating change can log
  `MSVDX VDC clock gating`. Warnings with that prefix for skipped, unreadable or
  unlatched access are emitted regardless of the bit.
- With the `0x20` debug bit set, on the
  [Q550](../../devices/tablets/fujitsu-stylistic-q550.md#video) a successful `VIDEO_INFO`-driven
  firmware initialization can also log
  `MSVDX Oak Trail VDC clock gating` before the decoder accepts work. The read checks VDC
  `BAR0 + 0x2064` once while the display and decoder islands are on. If an ownership,
  power or mapping check prevents the read, or the read returns all ones, the note says
  `unavailable`.
- With the `0x20` debug bit set, the first matching hardware job completion in each firmware boot
  epoch also logs `MSVDX first completion` with its submitted and replied fence values. Without the
  bit a working decoder logs nothing here.
- With the `0x20` debug bit set, when the MSVDX interrupt route opens (after a firmware boot or
  reload, and after a system resume) with an `MSVDX_INTERRUPT_STATUS` bit of the host interrupt
  enable already pending, a rate-limited `MSVDX route open: pending status` line names the status
  that the opening services. With the debug bit clear the status is not read for it.

## Run metrics

Run metrics are counters for measuring a run: memory budget use, GPU busy time, fence
latency, queue depths and per-client usage.

`poulsback/metrics` in the debugfs root (mode `0444`, present while the module is loaded)
prints error-site counts always and everything else only with the `metrics` category.

- Set the category preferably at load (`poulsback.debug=0x40`); set later, the `gpu.*`
  time counters count from then on.
- Off, a job pays one branch at its TA finish and one at its release; budget charges
  keep plain per-class counters under the lock they already take.

**Reading the file.** A read prints `key value` lines and accesses no register, takes no
power reference and starts no engine. Each section is consistent under its own lock; the
file as a whole is not one instant. Counters are cumulative since load unless noted, so a
reader derives rates and percentages from `t_ns` and deltas.

| Keys | Meaning |
| --- | --- |
| `schema`, `enabled`, `t_ns` | Format version, the category, `CLOCK_MONOTONIC` at the read |
| `bo.budget_bytes`, `used_bytes`, `peak_bytes`, `remaining_bytes` | The one budget of BOs and scene pages; peak since load |
| `bo.display_reserve_bytes`, `display_used_bytes`, `ordinary_remaining_bytes` | Reserved display capacity within the total budget, live backing eligible for that reserve, and free capacity after withholding the unused reserve. Eligibility persists through sharing and HOLD ([display headroom](memory.md#buffer-objects-and-per-file-address-spaces)) |
| `bo.reclaim_waits`, `reclaim_fits`, `refusals` | Charges over the budget that waited for released jobs, those that then fit, and `-ENOSPC` refusals ([buffer objects](memory.md#buffer-objects-and-per-file-address-spaces)) |
| `bo.code_writes`, `code_write_bytes`, `code_write_ns` | `BO_CODE_WRITE` calls that stored everything, their bytes, and their time with the copy, the check and any wait for another thread's write ([checked code](memory.md#checked-code)). Over the rise of `gpu.jobs_3d` they give the cost per frame; a frame whose programs did not change writes nothing |
| `bo.<account>.bytes`, `.objects` | Now, per account: `general`, `pds`, `code`, `depth`, `2d`, `parameter`, `scene`. A charge kept in HOLD stays |
| `gpu.state`, `error`, `held` | `none` before the first context (the only `gpu`, `gtt` and `client` line then), `ready`, `recovering` or `wedged`; the first error; jobs held |
| `gpu.recoveries`, `recovery_failures`, `retained_jobs` | [SGX recoveries](execution.md#recovery) that made the engine ready, those that ended in a HOLD, and the jobs recoveries held with their address space |
| `gpu.jobs_3d`, `jobs_2d`, `oom_resumes`, `ta_pages`, `ta_pages_max` | As in the engine file |
| `gpu.jobs_3d_raster_only`, `ta_beside_ro`, `ro_beside_ta`, `wait3d_max`, `oom_drains` | Raster-only jobs and their overlap with TA passes ([metrics](engine.md#raster-only-jobs)) |
| `gpu.ta_busy_ns`, `3d_busy_ns`, `2d_busy_ns` | Time each core held a job: from the start work item to TA finished, to the done fence for raster and 2D. Software times, not hardware utilisation ([when they are added](#when-gpu-busy-time-is-added)) |
| `gpu.3d_core_busy_ns` | The 3D pipeline's time (TA and raster) on any route: the union over 3D jobs of their TA start (raster start without a TA) to the done fence, overlaps counted once. The busy share of a window is its rise over the window's length ([when it is added](#when-gpu-busy-time-is-added)) |
| `gpu.fence_3d.count`, `sum_ns`, `max_ns` and `fence_2d` | `SUBMIT` or `SUBMIT_2D` entry to the done fence's signal, of completed jobs without error; includes dependency and queue waits |
| `gpu.queue.3d_wait`, `ta`, `3d_ready`, `3d_raster`, `2d_wait`, `2d_run` | Now, jobs in each engine stage, counting those whose start work is due (`3d_ready`: the raster queue). `ta`, `3d_raster` and `2d_run` are 0 or 1. 2D jobs queued in the microkernel behind the running one are only in `hw_2d` |
| `gpu.queue.hw_3d`, `hw_2d` | Now, jobs each scheduler has handed to the engine |
| `video.state`, `completed`, `failed`, `resets`, `switch_reloads`, `s3_reread_recovered`, `busy_ns` | The video decoder's state (`down` without one, the only `video` line then) and its pictures, resets and busy time ([video](../video/va-driver.md#completion-recovery-and-hold)) |
| `video.retries`, `retry_ok`, `retry_failed`, `retry_storms`, `retry_us_max`, `retry_us_sum`, `retry_again` | Bit-26 and VC-1 resubmits, their outcomes, refusals after three in a row, their cost in microseconds, and resubmits after a picture's first ([resubmits](../video/va-driver.md#completion-recovery-and-hold)) |
| `replays` (in `dri/N/poulsback_video`, [self-check builds](#the-root-line) only) | Pictures the probe parameter `video_replay_every` replayed through the bit-26 resubmit ([configuration](../../reference/configuration.md)) |
| `video.irq_missed` | MSVDX statuses a job timeout or the post-reset watch found pending and serviced before any interrupt did (one in flight can count too) ([missed interrupt](../video/va-driver.md#completion-recovery-and-hold)) |
| `video.s3_drain_reread_recovered`, `s3_unreadable_reset` | S3 RENDEC registers left unread before a reset: read back programmed after the reset's read drain, or still unreadable and reset ([S3](../../hardware/video-firmware.md#failures-and-safety)) |
| `gtt.aperture_pages`, `stolen_bytes` | gma500's cached GTT geometry |
| `client.<id>.pid`, `comm`, `bo_bytes`, `bo_objects`, `display_pinned_pages`, `queued_3d`, `queued_2d` | Now, per open DRM file (`id` is not reused while loaded): the process that last created a context in it, else the opener (a DRI3 client's file is opened by the server); BO handles, so a shared BO counts in each holder, and pages of those a display holds; jobs in its entities not yet at the scheduler |
| `errsite.<file>:<line>.<err>`, `errsite_first_ns.…`, and `refuse.…`, `refuse_first_ns.…` | Always on: hits since load and `t_ns` time of the first hit of a `POULSBACK_ERRSITE` or `POULSBACK_REFUSE` site; only sites hit. Unlike the log, neither rate-limited nor dependent on the `submit` category |

### When GPU busy time is added

- `gpu.ta_busy_ns`, `3d_busy_ns` and `2d_busy_ns`: at completion. A job in progress is not yet in
  it, and an OOM wait stays in the TA's time.

    A TA the MK runs ends when the host sees its hand-off, which may be only at the job's
    completion: that raster's time is then in `ta_busy_ns` and none in `3d_busy_ns`.

- `gpu.3d_core_busy_ns`: when the scheduler frees the job, which follows done order (rasters
  complete in submission order and the scheduler frees only its head). A job freed after a later
  one, possible only around a timeout's requeue, adds only its part after the later job's end.

## Engine transitions

Engine transition records time-stamp each GPU job's passes, so a reader can split wall
time into busy and idle and name what ended each idle gap.

`poulsback/transitions` in the debugfs root (mode `0400`, present while the module is
loaded) prints the engine's transition records, oldest first. They place every GPU job's
passes on `CLOCK_MONOTONIC`, the same clock as:

- `t_ns` above;
- the `dri/N/poulsback_flips` records;
- userspace's `clock_gettime`.

**Cost.** The producer is [`poulsback_metrics.c`](../../../kernel/debug/poulsback_metrics.c)
behind the `engine` category (`0x4`). Off, each producer site pays one branch. On, a
record costs a clock read (its price depends on the clocksource), a spinlock and
16 bytes; the effect on a frame is not measured. Records stop when the category is
cleared; the ring stays until module exit.

**The ring.** The ring holds 65536 records and overwrites its oldest. A read copies it
under its lock with interrupts off, which takes up to about a millisecond: read it after
a measured window, not during one.

**Format.** The header gives:

- `schema` (1);
- `enabled` (the category now);
- `t_ns`;
- `records` (all written since the ring was allocated);
- `kept`. When `records` > `kept`, the oldest `records - kept` are gone.

Each following line is `seq ns kind job aux`. `job` is the job's serial, assigned in
push order at `SUBMIT` or `SUBMIT_2D` (`poulsback_job.serial`). Every record of a job
carries it.

| `kind` | Recorded | `aux` |
| --- | --- | --- |
| `irq` | Entry of the engine interrupt; `job` is `EVENT_STATUS` as read | `EVENT_STATUS2`, low 16 bits |
| `submit3d`, `submit2d` | The job enters its context's scheduler entity | The file's id, low 16 bits: the `client.<id>` of [run metrics](#run-metrics) |
| `run` | The scheduler hands the job to the engine (`run_job`): its dependencies are met | 0 |
| `ta_start` | After the TA kick is written (host) or sent in the ring (`EXEC_TA3D`, `ARM_NEXT_3D`); for a chained job, when the host installs it | Route: 0 host, 1 MK, 2 MK beside the raster before it, 3 MK at that raster's completion |
| `ta_end` | The host's `TA_FINISHED` interrupt; the host seeing the MK's hand-off | Route: 0 host, 1 MK, 2 MK seen only with the job's completion |
| `raster_start` | After a host raster kick. The MK's raster starts at its hand-off (`ta_end` route 1 or 2) or at the raster before it; a scene [rendered whole](engine.md#whole-scene-route) has none | 0 |
| `raster_end` | The job's done fence signals: its raster completed | 1 for a raster-only job |
| `chain_arm` | `CHAIN_TA3D` sent ([job chain](../../hardware/microkernel.md#job-chain)) | The `r3d_done_seq` it starts at, low 16 bits |
| `twod_start` | A 2D job becomes the running one: host-fed, sent to the MK, or started by the MK at the completion before it | Route: 0 host, 1 MK, 3 MK at the completion before |
| `twod_end` | Its done fence signals | 0 |

**Timing accuracy.** The `ns` of a record is when the host acted or learned of the
transition.

- A host kick is exact.
- An MK start at a completion and the MK's hand-off are seen by the host only at its
  next interrupt or poll (routes 2 and 3), and every completion only after its
  interrupt's delivery. Each idle gap measured from `ns` is therefore short by that
  delivery latency.
- The TA and raster times inside one MK job are not separated; their union is.

**Not recorded.** A 2D job whose operations were all clipped has `submit2d` and `run` only.
Partial-render steps are not recorded. Engine power-down and wake have the
[engine file's](#engine-debugfs) counters.

## Hang dump

The hang dump records what the SGX was doing when it was lost, so a loss can be examined after
the jobs are gone.

`poulsback/hang` in the debugfs root (mode `0400`, present while the module is loaded) is empty
until the first loss: a [recovery](execution.md#recovery) or a [HOLD](execution.md#the-loss), a
failed bring-up included. It then holds the record of the first loss since the module was loaded
and, from the second loss on, that of the latest: after a recovery a later loss may be the one that
stops the GPU. The records belong to the module, not to the engine: after a HOLD they stay until reboot, after a
recovery until the module is unloaded. A loss of the video decoder leaves none.

**Cost.** Nothing runs before a loss: there is no code in `SUBMIT`, in a job's completion or in
the interrupt's normal path. A loss copies a fixed set of words into static memory under the
engine IRQ lock, with eight register reads (28 on SGX545) and no write, allocation or wait. The recovery and the
HOLD decide as they would without it.

**When a record is taken.** At the loss, while the jobs are still in the engine's slots. Reports
that follow, during the recovery or after the HOLD, find the slots empty: they only raise
`absorbed`.

**Format.** `schema` (1), `t_ns` (now, on `CLOCK_MONOTONIC`) and `losses` (all since the module was
loaded), then per record:

| Line | Fields |
| --- | --- |
| `loss N` | The loss's number; `ns` on the clock of `t_ns`; `error` (`-110` a timeout, `-14` a BIF fault, `-28` the parameter memory ran out; `dmesg` names the source line of most others); `outcome`; `reset_error`, only when a recovery ended in the HOLD; `absorbed`; `off` (1: the SGX was powered down) |
| `fault … at …` | After a BIF fault only: its status and address |
| `fault_cause` | After a BIF fault only: [the cause in words](../../hardware/memory.md#fault-causes) |
| `last_event` | The last two event status words the interrupt read |
| `mk` | The microkernel's `act_abort` word (0: no abort) and `ta3d_jobs` count |
| `regs` | `offset=value`: `BANK0` (`c78`), the TE's and the ISP's region bases (`21c`, `408`), the DPM's free list, page and global status (`700`, `724`, `72c`), `EVENT_STATUS` and `EVENT_STATUS2` (on SGX545 bit 6 of the latter says that a raster made no progress, bit 7 that a TA made none). Missing when `off` is 1: no register is read then. SGX545 adds [its own](#the-sgx545s-registers) |
| `job` | One line per job on the GPU or due to start, below |

`outcome` is `recovering` until the reset ends, then `recovered` or `held`. A loss that goes
straight to the HOLD is `held` at once.

A `job` line starts with the job's slot:

- `ta`, `raster`, `twod`: the pass runs;
- `ta_start`, `raster_start`, `twod_start`: it is due to start;
- `raster_ready`: the first job waiting for the raster;
- `ta_chained`, `twod_chained`: the microkernel starts it after the job before it.

The slots are the host's view. A job the microkernel runs stays in `ta` until the host sees its
raster, and at the loss the microkernel may have ended the job in `ta` or `twod` already and started
the chained one. Then:

| Field | Meaning |
| --- | --- |
| `serial`, `kind` | The job's key in the [transition records](#engine-transitions); `3d`, `raster_only` or `2d` |
| `submit_ns`, `ta_start_ns`, `run_start_ns` | Its `SUBMIT`, its TA's start work and its raster's or 2D start work; 0: not started, or started by the microkernel |
| `words`, `fed` | A 2D job's command words, and those the host wrote to the slave port |
| `region_array`, `dpm`, `partials` | A 3D job's region-header array, its DPM context and its partial renders so far |
| `pde_flags`, `pte_flags` | After a BIF fault only: the low 12 bits of the page entries for the fault address in the job's address space (bit 0: valid) |

The dump holds GPU virtual addresses (the fault address, job buffers) but no physical address, shader code, buffer content or process name.

### The SGX545's registers

On SGX545 the `regs` line goes on with registers that move while a pass works. The values are those of
one moment; the busy tasks and `EVENT_STATUS2` say which unit stands:

| Registers | Meaning |
| --- | --- |
| `b80`, `b84` | The task slots of the third and the fourth USE pipe: `aaaaaaaa` with none busy. The first two pipes' stand in the [recovery's](#the-recovery-lines) `aa4` and `aa8` |
| `b0c`, `b18`, `b88`, `b94` | Pixel tasks, one register a pipe: bit 16 set with none busy, bits 15:0 count those that ended |
| `b10`, `b1c`, `b8c`, `b98` | Vertex tasks, the same |
| `b14`, `b20` | Event tasks of the first two pipes, the same |
| `308`, `30c`, `438`, `444`, `448` | They change while a raster gets on |
| `2a0`, `2a4`, `304` | They change while a TA gets on |

## Build from current sources

This section points to the kernel module build. Follow
[building](../../development/building.md#kernel-dependencies). The Linux dependency lock
pins source, headers and ABI inputs. The builder stages current source in new
directories and emits `poulsback.ko`. It never
installs or loads it.

## CPU fixtures

Kernel code is also exercised on the host CPU, without a device. The [kernel host
tests](../../../tests/kernel/README.md) compile kernel code and
the UAPI outside Kbuild without loading a module; `check-gem-policy.py` runs the
staged GEM bodies with CPU substitutes. There is no fixture module.
