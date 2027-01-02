# Resident SGX microkernel

The [GPU engine](../internals/kernel/engine.md#resident-usse-microkernel) loads a small USSE
program, the resident microkernel (MK), into the GPU at bring-up. It runs as Event data master
tasks inside the GPU and takes over the hardware events that would otherwise each cost a host
interrupt:

- it starts a job's 3D pass when its TA pass finishes;
- it merges the two 3D completion events into one;
- it feeds and chains 2D jobs (SGX535);
- it runs register programs the host hands it.

The host keeps scheduling, memory, out-of-memory handling and every error decision.

The same sources give an [image for the SGX545](#the-sgx545s-image), which has no 2D jobs and no job
chain. What differs between the images on the host's side is a record
(`struct poulsback_mk_image`) that the [core's profile](../architecture/gpu-cores.md) names.

This page owns the MK's contracts: memory map, event ownership, ring and packet
protocol, flows, ordering, failure and power rules, its debugfs file and the
developer workflow. The instruction set, the assembler syntax and the Event data
master facts the MK relies on are in the [MK assembly reference](microkernel-isa.md).

## Sources

| File | Role |
| --- | --- |
| `kernel/engine/mk/resident-main.use` | The event task: every event and host kick runs it (header: registers, scratch words, continuation codes) |
| `kernel/engine/mk/init-emit.use`, `resident-init2.use` | The two init tasks of the first kick |
| `kernel/engine/mk/launch.pds`, `secondary.pds`, `event.pds` | PDS programs that start those tasks |
| `kernel/engine/mk/manifest.json` | Byte length and SHA-256 of the resident USE and PDS images and of the assembly of `event.pds`, `launch.pds`, `resident-init2.use` and `resident-main.use`; the SGX545's below `sgx545/` |
| `kernel/engine/poulsback_mk_image.h` | Generated: the resident USE and PDS images of both cores as byte arrays, and the PDS entry addresses |
| `kernel/engine/poulsback_mk_layout.h` | The 16 pages, their virtual addresses and page-table entries |
| `kernel/engine/poulsback_mk_ring.h` | Control and scratch page layouts, commands, quad packets and the packer |
| `kernel/engine/poulsback_mk.{c,h}` | Host side: pages, re-arm, ring producers, completions, debugfs |
| `kernel/engine/poulsback_sgx_regs.h` | Event bits and the host's `HOST_ENABLE` masks |
| `tools/check-mk.py` | Builds and checks the image ([workflow](#developer-workflow)) |

## The SGX545's image

A line `.core sgx535` or `.core sgx545` in a source starts lines for that core alone, `.core all` ends
them; `tools/check-mk.py` builds an image for each core. The event task is the same program but for:

| Part | SGX535 | SGX545 |
| --- | --- | --- |
| Start of a program | Its first instruction | A [phase word](microkernel-isa.md), then an empty instruction |
| Addresses of the ring, the scratch page and the payloads | Secondary attributes that the init tasks load | Immediates in the program |
| Init tasks of the first kick | `init-emit`, the secondary one, `resident-init2` | `resident-init2` alone |
| Task words | Two; the temporaries' number in the second | Three; the temporaries' number in the first, 2 in the second |
| Last attribute of the event program | Once | Three times |
| Data of a PDS program (`0x0A6C`) | 3 × 16 bytes | 16 bytes |
| 2D jobs, `HWR_SAMPLE`, the [job chain](#job-chain) | Yes | No: their registers are not there or elsewhere. The commands count as unknown |
| `CORE_ID` | `0x010`, `0x014` | `0x01C`, `0x020` |
| The task's events | IR0 and IR1 | [`EVENT_STATUS`](#which-event-started-a-task); IR1 for a kick alone |
| Event tasks that come together | One after the other, by `0x0A70` | One after the other, by a [mutex](#one-event-task-at-a-time) |
| Resident USE and PDS bytes | 5624 and 440 | 2696 and 408 |

Values below that name no core are the SGX535's. The SGX545's image takes `EVENT_PDS_ENABLE` =
`0x00040001` between jobs and `0x00042001` for a TA pass, beside `HOST_ENABLE` = `0x0200700e`. Its
Phase 2 has no ISP reset pulse, which that core does not need.

### One event task at a time

All event tasks change the same words: the ring's `read_idx`, the pending Phase 2, `r3d_events` and
the counts. Two at once could lose one of a raster's two end events, and its job would time out.

On the SGX545 those two events can come apart: a raster then takes a task for its pixel end and one
for its 3D memory free, and `r3d_irqs` grows by two for one completion in `r3d_done`, or by one if
the first of them found both ends. The task that completes the raster raises the interrupt, one that
found only the first end does not. Tasks that the host kicks run one after the other there; whether
the two tasks of a raster's end do has not been watched, and the image does not rely on it. A task takes
mutex 0 before its first look at memory or a register and gives it back behind its last fence; a
second one waits at its start. Only `SW_EVENT` is raised after that.

- A task has one way out, also after an abort, so none ends with the mutex.
- A client's shader cannot take it: the
  [check of its code](../internals/kernel/memory.md#checked-code) refuses the instruction.
- The core is reset below a task with the mutex only if that task itself hangs, or if a fault or
  another loss of the job is handled in just that moment: a task's waits end long before the job's
  time-out. What a reset does to a taken mutex has not been measured, so the init task takes it once and gives it back before it writes `init_done`: if it stayed
  taken, the re-arm would fail after its 200 ms and the engine would go to HOLD, with no job sent.

### Which event started a task

On the SGX545 a task can get an IR1 that names no event. It was seen once: a scene of one rectangle
timed out with pixel end counted and 3D memory free not. All four tasks of the job had run, the last
one, the raster's second, with IR1 = `0x67000000`, and 0.6 s later 3D memory free stood in
`EVENT_STATUS`. So that event probably started the task. Whether IR1 was read too early or never had
the bit, and whether `EVENT_STATUS` had it by then, is not known.

So the SGX545's task reads `EVENT_STATUS` (`0x12c`) and `EVENT_PDS_ENABLE` (`0xa58`) once, right after
its look at `act_abort`. The bits that stand in both are its events: TA finished, pixel end and 3D memory
free. What the host owns, as in a split scene, is not in the second register and stays.

- It acknowledges only what it read. An event that comes later keeps its bit and has a task of its own.
- If both ends stand, the first task takes both. The second finds nothing: it writes `kicks` and `ir`
  and may look at the ring, but it counts no end and cannot end the next raster by mistake. For that
  reason IR1 is not believed for a raster's end even when it has the bit.
- A kick has no bit in `EVENT_STATUS`. A task whose IR1 has no kick and that found no event looks at the
  ring, too, in case the kick's bit is what IR1 lacks.

This costs two register reads a task, eight in a job with a TA. An event that reached `EVENT_STATUS`
only after its task's look would still be lost.

The SGX535's task takes its events from IR0 and IR1. No job is known to have been lost there in this way.

## Memory map

The engine allocates 16 zeroed 4 KiB pages below 4 GiB before it claims the SGX
(`poulsback_mk_alloc_pages`). Pages 1 and 2 are page tables that
`poulsback_mk_link` enters into the kernel directory (`DIR_LIST_BASE15`) at
PDEs `0x380` and `0x381` (valid, `| 1`). Code entries use flags
`0x9` (valid and snooped). Data entries use `0x19`, adding the
[Event data master protection](memory.md#resident-program-protection)
([HW-ADDR-008](../re/register.md#hw-addr-008--edm-protected-pages)).

| Page | Virtual address | Content |
| --- | --- | --- |
| 0 | none | A standalone directory with the same two PDEs; only the layout test reads it |
| 1 | PDE `0x380` | Code page table (`0xe0000000`–`0xe03fffff`) |
| 2 | PDE `0x381` | Data page table (`0xe0400000`–`0xe07fffff`) |
| 3 | `0xe0000000` | USE code: startup tasks and the first part of `resident-main` |
| 4 | `0xe0008000` | PDS code: secondary, two initial primary tasks and event program (440 bytes) |
| 5 | `0xe0400000` | Control page (`struct poulsback_mk_ctrl_page`) |
| 6 | `0xe0401000` | Scratch page (`struct poulsback_mk_scratch_page`) |
| 7–10 | `0xe0404000`–`0xe0407000` | 2D payload slots 0–3, up to 1024 words each |
| 11–14 | `0xe0408000`–`0xe040b000` | Action payload slots 0–3, up to 256 quads each |
| 15 | `0xe0001000` (code PTE 1) | Continuation of the resident USE image. Uses 1528 of 4096 bytes. |

The [manifest](../../kernel/engine/mk/manifest.json) gives 5624 bytes
of resident USE code, including 5368 bytes for `resident-main.use`.
The chain path lies past the first 4 KiB, on the continuation page.

The control page:

| Offset | Field | Writer |
| --- | --- | --- |
| `+0x000` | `sa_init[48]`: the MK's secondary attributes (`sa0`–`sa7`: control page, ring control, ring slots, scratch page, event PDS address, event PDS data size, 2D and action payload bases) | host, before the init kick |
| `+0x0c0` | `init_done` | MK init task 2 |
| `+0x100` | ring `write_idx`, `read_idx`, `ring_mask` (63) | host / MK / host |
| `+0x110` | `kicker`, the word `EVENT_KICKER` names | host |
| `+0x140` | `ta_notify_seq`, the TA hand-off doorbell, alone on its 64-byte line | host |
| `+0x1c0` | `chain_gen`, the job chain's cancel generation, alone on its 64-byte line | host |
| `+0x200` | 64 slots `{opcode, flags, arg0, arg1}` | host |

The scratch page holds the MK's state and counters. The MK writes it; the host
reads it, clears it at every re-arm and writes one word, `r3d_events`, before a
[raster-only job's kick](#event-ownership). `resident-main.use` lists its word
indices beside the field names of `struct poulsback_mk_scratch_page`; `tools/check-mk.py` refuses a
difference.

## Start-up

`poulsback_mk_rearm` (from `engine_program`: at bring-up, at every idle power-down
wake, at system resume and in a recovery) clears and reloads pages 3–15, writes the
control page, flushes the pages from the CPU cache and then, under the engine IRQ
lock, writes:

| Register | Value |
| --- | --- |
| `USE_CACHE` (`0xa08`) | 1, read back |
| `USE_CODE_BASE15` (`0xa48`) | `0x07c00000`: `0xe0000000` in 128-byte units, Event data master |
| `EVENT_KICKER` (`0xac4`) | `0xe0400110` |
| `EVENT_OTHER_PDS_EXEC` / `_DATA` / `_INFO` (`0xa68`/`0xa6c`/`0xa70`) | primary 1 at `0xe0008180`, 3, `0x3d01` |
| `EVENT_PDS_ENABLE` (`0xa58`) | 0, read back |
| `EVENT_KICK` (`0xac8`) | 1 |

`PDS` control (`0xabc`) is not among them: its one writer is
`sgx535_engine_bootstrap`, earlier in `engine_program`, with `0x4c` (attribute chunk start 12,
DOUT timeout off), as EMGD's capture uses.

The kick runs primary 1 → `init-emit.use`, which emits the secondary PDS (it copies the control
page's first 48 words into `sa0`–`sa47`) and then primary 2 → `resident-init2.use`. That task points
`0xa68`/`0xa6c` at the event PDS, writes `init_done` = 1, fences and raises `SW_EVENT`.

The host waits for `init_done` (a 1 ms spin, then up to 200 ms in one-jiffy sleeps that its
`SW_EVENT` ends early; a miss is `-ETIMEDOUT`), then sets `EVENT_PDS_ENABLE` to its base mask and
marks the MK ready.

From then on every routed event and every kick runs `event.pds` → `resident-main.use` with IR0 and
IR1 in `pa0` and `pa1`. The SGX545's task then reads
[`EVENT_STATUS`](#which-event-started-a-task) itself.

At cold bring-up and wake the revision-121 sequence pauses the BIF
with control bit 1 before soft reset. If fault status is pending,
it pulses CLEAR_FAULT with pause still set, then leaves pause set
until the reset is complete.

[Engine bring-up](../internals/kernel/engine.md#bring-up)

## Event ownership

| Event domain | Status | Acknowledge |
| --- | --- | --- |
| EVENT1 | `0x12c` | `0x134` |
| STATUS2 | `0x118` | `0x114` |
| PDS cache | `0x138` | `0x140` |

Equal bit numbers in different domains represent different events. EVENT1 masks include TA_DONE
`0x2000`, PB_END `0x40000` and FREE `1`.

Stale status or the master interrupt bit alone gives no fresh completion credit.

To invalidate the BIF directory cache, the host reads its control register, sets
bit 3, orders the write, then clears bits 3 and 2 while preserving the other
bits. It reads the register back and checks the expected value. The low eight
bits at `0xca8` count reads. Write retirement needs its own observation.

`HOST_ENABLE` (`0x130`) selects the events that interrupt the host;
`EVENT_PDS_ENABLE` (`0xa58`) selects those that start an MK task. The two masks
never enable the same event: whether the hardware delivers an event enabled in
both is not established. A host kick reaches the MK with `EVENT_PDS_ENABLE` = 0
(the init kick and the partial-render steps the MK runs go that way).

| State | `HOST_ENABLE` | `EVENT_PDS_ENABLE` | MK owns |
| --- | --- | --- | --- |
| Steady (`ENGINE_HOST_ENABLE_MK`) | `0x1200700e` | `0x08040001` | pixel end, 3D memory free, 2D complete |
| A TA pass the MK will finish | `0x1200500e` | `0x08042001` | also TA finished |
| A host-fed 2D job (`twod_host_fallback`) | `0x1a00700e` | `0x00040001` | pixel end, 3D memory free |
| A partial render (split) | `0x1a04700f` | 0 | nothing; kicks still run |
| `mk=0` | `0x1a04300f` | 0 (bring-up program) | MK not loaded |
| SGX545, steady | `0x0200700e` | `0x00040001` | pixel end, 3D memory free |
| SGX545, a TA pass the MK will finish | `0x0200500e` | `0x00042001` | also TA finished |
| SGX545, a partial render (split) | `0x0204700f` | 0 | nothing; kicks still run |
| SGX545, `mk=0` | `0x0204300f` | 0 | MK not loaded |

A raster with `DPM_3D_DEALLOCATE` = 0 (a raster-only job) frees no pages, so it ends at pixel
end alone.

The host kicks that raster only with no raster on the GPU. Before the kick it sets `r3d_events` to
the 3D memory free bit (`r3d_free` of the core's image, `poulsback_mk_r3d_no_free`), so the MK counts the
completion at pixel end. The MK clears that word just before it counts a completion. The SGX545's
image fences the clear before the count. The SGX535's has no fence between, and the host may see the
count first. So the host starts such a raster at once, under the lock of the event that lets it
start, only with every USE task slot idle (`use_slots` of the core's record; `0xaa4` and `0xaa8` on
the SGX535, on the SGX545 also `0xb80` and `0xb84`): each task ends with a store fence, and a task
that starts later writes the word only for an event of a raster. The SGX545 needs the idle slots,
too: a raster's program invalidates the USE cache, which a task runs from. With a busy slot the
start goes to [the raster's work item](../internals/kernel/engine.md#raster-start). A later chained or pipelined
TA may follow that completion as after any raster.

The host keeps the out-of-memory, TA terminate, ZLS and DPM fault events in every state; the MK
reports through `SW_EVENT` (bit 14), which the host enables in every MK state.

Ownership moves under the engine IRQ lock, the giving side first: a split turns `EVENT_PDS_ENABLE`
off before it widens `HOST_ENABLE`, and its end narrows `HOST_ENABLE` before it restores
`EVENT_PDS_ENABLE` (`engine_spm_set_locked`). The interrupt handler acknowledges only events in the
current host mask, so it never clears an MK-owned bit.

## Command ring

The host publishes a command by filling the slot at `write_idx & 63`, then, under the engine IRQ
lock and only while the MK is ready, advancing `write_idx` and `kicker`, flushing their cache line
and writing `EVENT_KICK` = 1 (`mk_ring_kick_locked`).

The MK drains every slot up to `write_idx` in one task and advances `read_idx` as it retires each
command.

Producers serialise on the MK mutex and refuse with `-EIO` (engine not ready), `-ENODEV` (MK not
ready) or `-EBUSY` (64 commands outstanding, or the command's payload slot still in use).

Slot flags: bit 0 asks for `SW_EVENT` when the command retires; bits 13:12 select
payload slot 0–3. A payload slot is free again once the MK completed the job that
used it: 2D slots when `twod_done_seq` passed it, action slots when `ta3d_jobs`
plus the host's cancelled count did.

| Op | Command | Sent by | `arg0` | `arg1` | Done when |
| --- | --- | --- | --- | --- | --- |
| 1 | `NOP` | nothing | | | retires |
| 2 | `CORE_ID` | nothing | | | `CORE_ID` and `CORE_REVISION` stored in scratch |
| 3 | `PING` | nothing | value | value | `arg0 ^ 0x5a5a0000`, `arg1` stored |
| 4 | `TWOD_STREAM` | `poulsback_mk_enqueue_twod` | the job's `BLIT_STATUS` count advance | word count (≤ 1024) | `twod_done_seq` + 1 and `SW_EVENT` |
| 5 | `EXEC_ACTIONS` | `poulsback_mk_exec_spm_segment` | 0 | quad count (≤ 256) | retired (`read_idx`), flag bit 0 set |
| 6 | `HWR_SAMPLE` | nothing | | | TA, 3D and 2D progress words stored |
| 7 | `EXEC_TA3D` | `poulsback_mk_enqueue_ta3d` | Phase 1 quads | Phase 2 quads | `ta3d_jobs` (hand-off), then `r3d_done_seq` |
| 8 | `ARM_NEXT_3D` | `poulsback_mk_enqueue_pipe_ta3d` | Phase 2 quads | `r3d_done_seq` of the 3D pass to wait for | as 7 |
| 9 | `CHAIN_TA3D` | `poulsback_mk_enqueue_chain_ta3d` | Phase 1 quads (2 head quads included) \| Phase 2 quads << 16 | `r3d_done_seq` to start at | decided: `chain_result[id & 3]`, then as 7 ([job chain](#job-chain)) |

The driver sends none of commands 1, 2, 3 and 6. An unknown opcode is counted
(`unknown_cmds`) and skipped.

## Quad packets

A packet list is an array of 16-byte quads `{w0, w1, w2, w3}`
(`struct poulsback_mk_quad`); register operands are dword indices (byte offset / 4).

| Form | Words | Effect |
| --- | --- | --- |
| Write pair | `w0` and `w2` below `0x80000000` | register `w0` ← `w1`, then register `w2` ← `w3` |
| Single write | `w2` = `0x80000000` | register `w0` ← `w1` |
| Extended | `w0` = `0x80000000 \| op << 16 \| index` | `op` 1 `READ`; 2 `WAIT_EQ` until `(reg & w1) == w2`; 5 `SET_BITS` (`reg \|= w1`); 6 `CLEAR_BITS` (`reg &= w1`, the packer stores the inverted mask); 7 `USE_INV`: `USE_CACHE` ← 1, read back and wait, within one 128-byte instruction-cache line |

Other extended operations are skipped. `struct poulsback_mk_packer` turns `sgx_engine` and `sgx_spm`
actions into quads: writes pair up, readbacks become `READ`, waits `WAIT_EQ`, a `USE_CACHE` write,
with its readback if it has one, becomes `USE_INV`.

`SUBMIT` packs a TA → 3D job's two phases once, into at most 72 quads
(`POULSBACK_MK_JOB_MAX_QUADS`): its register tables and programs have a fixed length that fits, and
a failure of the packer would refuse the request. A start copies the quads into a 256-quad slot.

A TA → 3D job's **Phase 1** is its TA part: the TA program, a `USE_INV`, `EVENT_PDS_ENABLE` ←
`0x08042001` (TA finished to the MK) and the TA kick.

**Phase 2** is its raster part:

1. acknowledge TA finished;
2. TPC flush and its wait;
3. the raster DPM context;
4. the ISP reset pulse;
5. the occlusion query mask if any;
6. the raster program ending in the 3D kick;
7. `EVENT_PDS_ENABLE` ← `0x08040001` and `HOST_ENABLE` ← `0x1200700e`.

The host patches the DPM context into Phase 2 at start time.

## Flows

**Standalone TA → 3D** (`engine_start_ta`: the MK ready, no raster running, starting or queued, a
raster-only one included). No TA starts beside a 2D job or a split scene, so neither needs a rule
here.

1. The host marks the job as the MK's (`ta3d_active`, expected `ta3d_jobs`), drops TA finished from
   `HOST_ENABLE` and sends `EXEC_TA3D`.
2. The MK runs Phase 1 and retires the command; Phase 2 waits in scratch (`ta_pending_va`,
   `ta_pending_count`).
3. On TA finished the MK checks that `EVENT_PDS_ENABLE` bit 13 is still set (the host clears it to
   cancel) and runs Phase 2, then counts `ta3d_jobs`.
4. The host sees the hand-off on the next `SW_EVENT` or poll and moves the job to the raster slot
   (`engine_mk_promote_ta_locked`), so the next TA or a 2D job can start beside the raster. With one
   3D job at a time (SGX545) nothing can, and the job stays in the TA's slot until its raster ended;
   the TA's out-of-memory events (`EV_OOM_MT`, `EV_OOM_GBL`) no longer concern it, and a loss names it as
   rasterising.
5. On pixel end and 3D memory free the MK acknowledges each, and when both arrived it counts
   `r3d_done_seq` and raises one `SW_EVENT`; the host completes the job
   (`poulsback_mk_poll_r3d_done`).

**Pipelined TA(N+1) beside 3D(N)** (one raster runs, none is starting or queued, and it has no
query).

The host programs the TA itself, with the event, vertex and pixel data masters held and the USSE
drained for its cache invalidate, and sends `ARM_NEXT_3D`: Phase 1 is a single quad
(`EVENT_PDS_ENABLE` ← `0x08042001`, the TA kick) and `arg1` names 3D(N)'s completion.

If TA finished arrives after 3D(N) completed, Phase 2 starts at once; otherwise the MK acknowledges
it, sets `pipe_ta_ready` and starts Phase 2 from 3D(N)'s completion, after the same bit 13 check.

**Doorbell.** When another job waits for the hand-off, the host writes the
expected `ta3d_jobs` into `ta_notify_seq` (`poulsback_mk_request_ta_notify`), and
the MK raises `SW_EVENT` when its count reaches it.

**Out of memory on an MK TA.** The host owns the out-of-memory events. It cancels
the MK's part (`poulsback_mk_cancel_ta3d_locked`: `EVENT_PDS_ENABLE` back to its
base, which clears bit 13; a kicked job's action slot counts as done), returns TA finished
to `HOST_ENABLE` and handles the job as without the MK. The MK then drops Phase 2.
The SGX545's does so only if the cancel comes behind its look at the events; before it, the task does
not see the event, and the next job overwrites what is left of Phase 2.
A refused `EXEC_TA3D` or `ARM_NEXT_3D` takes the same cancel and the host path.

**2D** (MK ready, at most 1024 words and a count advance of 1–1024).

1. The host copies the words into a 2D slot and sends `TWOD_STREAM`.
2. The MK starts the job if it runs no 2D job (target count = `BLIT_STATUS` count + advance), else
   queues it in its four-entry 2D FIFO; it feeds the words to the slave port (`0x4000`) as `SOCIF`
   has room.
3. On 2D complete the MK compares the count with the target, waits out `TWOD_BUSY`, counts
   `twod_done_seq`, raises `SW_EVENT` and starts the next queued job.
4. The host completes one job per increment (`poulsback_mk_poll_twod_done`).

The MK does not check its FIFO for overflow: the host's four 2D payload slots
allow at most four jobs between `TWOD_STREAM` and completion, one running and
three queued.

The 2D scheduler gets four credits, and one with `mk=0`. On Linux 6.1 and 6.6
([scheduler credits](../internals/kernel/engine.md#overlapping-passes)) it also gets one:

- while a pushed 2D job waits for an unsignalled fence of another fence context
  (`poulsback_engine_twod_prepare_push`);
- while the MK is not ready on a powered engine.

A larger job is fed by the host as with `mk=0`, with 2D complete moved to the host until it
completes.

**Partial render.** While a scene is split the MK owns no event. The split
program's register steps go to the MK as `EXEC_ACTIONS` segments of up to 256
actions; its DPM pause and free-list reload steps run on the host. Each segment
is synchronous: the host waits up to 200 ms for `read_idx`, then checks
`act_abort`.

The scene's own raster after them is the host's: its TA has ended, so a 2D job may
run beside it. The MK runs one task at a time and stays in the feed of a 2D job until
its last word has room at the port, by calculation over 400 ms for the largest; a
segment behind it would run out of its 200 ms, which is a HOLD.

### Job chain

A 3D job that waits behind the only 3D job on the GPU (an MK TA or
a raster whose completion the MK counts) is *armed*: the host sends `CHAIN_TA3D`
and the MK starts its TA at that job's 3D completion, with no host interrupt in
between (`engine_chain_arm`, from `run_job` and `start_work`). At most two jobs
are armed (`POULSBACK_MK_CHAIN_DEPTH`), the second behind the first.

- *Refusals* (host, each counted in `chain_no_*`). A raster-only job is never armed,
  nor is a job behind a raster-only job that still waits; neither counts. A job behind a
  running raster-only raster can be armed.

    | Counter | Refused when |
    | --- | --- |
    | `vm` | The job is in another address space than the one before it, or its space's free list is not loaded ([owner change](../internals/kernel/engine.md#bring-up)) |
    | `2d` | A 2D job runs or waits, including one the overlap admitted that `engine_start2d` has not yet handed to the MK |
    | `split` | A split is on, or the job on the GPU was split |
    | `oom` | An out-of-memory event, ZLS raised, a resumed TA, a deferral or a raster-queue drain before it |
    | `query` | The job before it has an occlusion query |
    | `dep` | The job had an unsignalled fence of another context at push (`poulsback_engine_prepare_push3d`), or its TA samples textures |
    | `root` | The scene root is not known zero: the job before on the same scene, still in its TA, must cover the job's clear range; any other scene must be a root skip |
    | `full` | Four undecided entries, no free action slot or no free ring slot |
    | `send` | The ring refused: engine or MK not ready, or lost |
    | `gpu` | No single 3D job is ahead of it on the GPU (a pipe pair or a start pending) |
    | `busy` | The MK is not ready or a command is being sent |

    The overlap state decides "single": one
    of TA, ready and raster; a TA only as the MK's own TA job with its `EXEC_TA3D`
    in the ring (`ta3d_kicked`). A TA the host took but `engine_start_ta` has not
    yet named (its root clear), or one whose enqueue may still fail and fall back
    to a host TA, so counts `gpu`; such a fallback also cancels the chain.

- *The command.* The host fixes the id (`chain_seq`), the cancel generation, the
  completion to start at (`r3d_seen_seq` + 1, or the armed job's + 1), its DPM
  selectors (the other context than the job before) and invalidates the directory
  cache (`INVALDC`).

    The slot holds two head quads (`BIF_BASE0` ← the directory,
    `DPM_CONTEXT_ID` ← `DALLOC(before) | ALLOC_LS(job)`; `HOST_ENABLE` ←
    `0x1200500e`), then Phase 1 and Phase 2. Flags: id << 16, generation << 4, the
    slot in bits 13:12, no `SW_EVENT` bit. The TA hand-off doorbell of the job
    before is quietened (`poulsback_mk_quiet_ta_notify`): the head starts after its
    raster.

- *The MK* keeps a four-entry FIFO in scratch:

    - a command whose generation differs from `chain_gen` is dropped (`chain_decl_cancel`,
      `SW_EVENT`);
    - one whose completion is one or two (the depth) ahead of `r3d_done_seq` waits at the tail;
    - any other has passed and is decided at once (`chain_late` counts those that start).

    At a 3D completion, before it publishes
    the new `r3d_done_seq`, the MK
    drops cancelled head entries and decides the head if it waits for this
    completion. It starts only with `EVENT_PDS_ENABLE` = `0x08040001`, no MK 2D job
    (`chain_decl_state` otherwise) and the USSE idle as the host's drain reads it:
    `USE0`/`USE1` task slots idle except the MK's own `USE0` slot, both pixel
    queues empty (`chain_decl_busy`).

    A decline drops the candidate and every entry
    behind it (`chain_dropped`). A start writes `chain_result` and `chain_run` and
    keeps Phase 2 for TA finished as `EXEC_TA3D` does. At a 3D completion it then
    publishes `r3d_done_seq` and runs Phase 1 in `pkt_loop` with continuation 5
    (Phase 1's `USE_INV` runs before any 3D kick of this task). A late start counts
    `chain_late` instead and runs Phase 1 with continuation 2, which retires its command.

- *Interrupts.* Every completion raises one `SW_EVENT`, a chained start too. Each
  completion step the host takes behind the MK's count is a late fence
  (`chain_fence_late`, its most completions behind in `chain_fence_late_max`).
- *The host* takes every `r3d_done_seq` step in one loop under the IRQ lock
  (`engine_mk_complete_locked`): it completes the raster and, at the completion an armed head waits
  for, reads its decision before the route (`engine_chain_take_locked`).

    - Started: the job is the TA job (an MK TA, root skipped) and BANK0 never goes idle.
    - Dropped: the host starts the job itself and the entries behind it end.
    - Undecided (the MK has not run the command yet): `start_work` waits up to 200 ms on the MK wait
      queue for the decision, and none is an unknown GPU state: wedge `-ETIMEDOUT` (HOLD).

    Every interrupt, after its BIF-fault and abort checks, settles
    an undecided head the MK has decided since (`engine_chain_settle_irq_locked`),
    so an out-of-memory event of its TA finds it the TA job. A started head
    the overlap rules did not admit (no TA start at that completion) is an unknown
    state: wedge `-EIO`.

    At install, a 2D job or an unarmed 3D job waiting for the
    hand-off asks for the TA doorbell again (arming quietened it); so does a command
    never sent. A dropped command's action slot counts as done (`act_canceled`).

- *Cancel.* An out-of-memory event of the TA job (k or a chained k + 1) or a
  split cancels every armed job: the host clears their ids and, when one is still
  undecided, bumps `chain_gen`; the MK drops those entries at its next ring pass
  or completion, before any could start. A wedge bumps it too, best effort; armed
  and chained jobs are then held like any other.
- *2D.* A 2D job that arrives while a job is armed waits in `wait2d` until none
  is armed; while it waits, the next arm is refused (`2d`).

An interrupt may settle the decision, finish the job and free it while the start
worker waits for a late decision. The worker therefore rechecks the chain ID and
`start_ta` under the IRQ lock and launches nothing when they changed
([deciding the loss](../internals/kernel/execution.md#deciding-the-loss)).

## Memory ordering

- All MK pages are snooped. The host writes them through the CPU cache and
  flushes the written lines (`clflush_cache_range`) before the kick; a `wmb()`
  orders those flushes before `EVENT_KICK`.
- Ring control and `kicker` share one 64-byte line and are flushed together;
  `ta_notify_seq` and `chain_gen` have their own lines (asserted at compile time).
- A chain decision (`chain_result`, the FIFO head, Phase 2 in scratch) is fenced
  before the `r3d_done_seq` it was taken at and before the chained TA's kick; the
  host reads the result word, then `rmb()`, then the rest. The host bumps
  `chain_gen` with a flush and `mb()` before it could release anything.
- The MK accesses memory with cache-bypassing loads and stores. A value the host
  must see before another is followed by a data fence (`idf drc0, st` and
  `wdf drc0`): the 2D FIFO entry, `init_done` before `SW_EVENT`, `act_abort` and
  `last_seq` before `read_idx` on an abort, on the SGX545 the cleared `r3d_events` before
  `r3d_done_seq`, and every task's stores before its `SW_EVENT`.
- The doorbell is a two-sided handshake: the host stores `ta_notify_seq`, flushes,
  issues `mb()` and reads `ta3d_jobs` again; the MK stores `ta3d_jobs`, fences and
  reads `ta_notify_seq`. Either the host sees the new count or the MK sees the
  request.
- The host reads scratch with `READ_ONCE`, after `rmb()` where a second field
  depends on the first (`act_abort` after `read_idx`, the scratch after `init_done`).
- The host writes `USE_CACHE` in re-arm before the init kick, in a TA it programs itself, which
  idles the USSE first beside a raster, and in a raster it programs with no TA running. A split
  scene's renders write it after the TA's abort or end; that the vertex tasks are idle then is not
  checked. A raster-only raster that starts beside a TA
  [leaves it out](../internals/kernel/engine.md#raster-only-jobs). The standalone path's
  invalidate is the MK's own `USE_INV`.
- The MK must read `USE_CACHE` back and wait, on both cores: its next instructions come from the cache
  that it clears. The host's own list for an SGX545 raster writes it without a readback: writes reach
  the core in order and the raster's start comes last, so no pixel task runs from the cache before.
  A raster-only job there may follow a task of the MK. The host normally learns of the task's work from
  `SW_EVENT`, after which only the task's last instruction runs. What a clear does to a task that still
  runs has not been measured on that core.

## Waits and failures

Each MK register poll (`TWOD_BUSY`, `SOCIF` room, `WAIT_EQ`) gives up after `0x40000` iterations,
about 151 ms at 576.5 ns per iteration (idle USSE, measured on the
[Dell](../devices/netbooks/dell-inspiron-1210.md#graphics) and the
[LOOX](../devices/umpc/fujitsu-loox-u-c50n.md#graphics); `gfx.mk.poll-iter` in [Device
metrics](../development/device-metrics.md)). Not measured on GMA 600. On the SGX545 an iteration of a
like loop took 208 ns, which makes about 55 ms.

The budget is per loop; `tools/check-mk.py` holds the SGX535's three loops to 100–200 ms and the
SGX545's one to 50–200 ms at those rates. The
host's register, synchronous MK and job limits are 100 ms, 200 ms and 2 s. The 2D port's (`SOCIF`)
time-out is not reached in a normal run; that path has been run on the host model only
(`tests/unit/test_mk_program.py`).

A timed-out poll aborts: the MK sets `EVENT_PDS_ENABLE` = 0, writes `act_abort` =
`0xdead0001`, advances `read_idx` if the abort happened inside a ring command
(after a fence) and raises `SW_EVENT`. A kick latched before that still starts a task; every
task reads `act_abort` first and leaves at once when it is set, writing no register and retiring no
command, until the re-arm clears it. The host treats a non-zero `act_abort` as
an unknown GPU outcome:

- The interrupt handler, after any BIF fault, reports a loss with `-ETIMEDOUT`.
  [Recovery](../internals/kernel/execution.md#recovery) covers it: it resets the core and
  re-arms the MK, which clears `act_abort`. With `gpu_recovery` off, or when recovery
  refuses, the loss is a HOLD.
- A synchronous `EXEC_ACTIONS` returns `-ETIMEDOUT`: at once if it aborted itself, at its 200 ms
  limit if the abort came before it, as its command then stays in the ring.

From the loss on the MK is not ready and lost, and no command is sent. After a loss that was not the
MK's own abort, work it already holds may still run until the core is reset. After a HOLD it is
never re-armed.

The pages are allocated first in `poulsback_engine_get`, before the claim, any MMIO or the
IRQ route. If one allocation fails, `CONTEXT_CREATE` fails with `-ENOMEM`, nothing
is claimed, written or held, and the next claim tries again. This holds with
`mk=0` as well: the pages are allocated in both modes.

The host checks readiness under the lock that records a loss before each write burst,
kick or directory invalidate
([deciding the loss](../internals/kernel/execution.md#deciding-the-loss)).

## Power and re-arm

`poulsback_mk_disarm_locked` changes only host state (not ready, no MK TA or 2D
job) and is idempotent. It runs under the engine IRQ lock, inside
`engine_deinit_writes` before the writes that turn `EVENT_PDS_ENABLE`, the event PDS
registers and `USE_CODE_BASE15` off, and in a recovery.

- **Idle power-down** (Oak Trail; [engine](../internals/kernel/engine.md#idle-power-down)):
  `engine_power_work` takes the idle readout and the deinit writes in one IRQ-lock
  section and refuses while a USSE task slot is busy or a ring command is pending.
  The wake powers the island on and runs `engine_program`, which restores
  `DIR_LIST_BASE15`, the DPM state and `HOST_ENABLE`, then
  `poulsback_mk_rearm`.
- **Re-arm** re-flushes the page tables and the kernel directory, resets the host's kick, slot and
  sequence counters, reloads code and control pages and runs the start-up above. The pages stay
  allocated for the engine's lifetime.

    A HOLD before the register block returns `-EIO` with no SGX access; one before the final
    `EVENT_PDS_ENABLE` write returns `-EIO` with no further write. A wedge does not wake the init
    wait, so a fault during re-arm ends as its `-ETIMEDOUT` after 200 ms; the engine keeps the first
    cause.

- **No runtime PM.** gma500 holds a runtime-PM reference from load to unload
  (`gma_power_init`), so the device never runtime-suspends; `psb_pm_ops` has no
  runtime callbacks.
- **[System sleep](../internals/kernel/execution.md#engine-drain-and-power)** uses the same
  power-down and re-arm and keeps the pages. Resume re-arms while the interrupt route is
  still masked, so the init's `SW_EVENT` wakes nobody and the init wait polls in one-jiffy
  sleeps.

    Whether `INT_IDENTITY_R` latches an SGX event
    raised under the full `INT_MASK_R` has no source, so publication does not
    rely on it: once the route is open and validated, `gma_irq_publish` services
    the pending SGX events once through the handler's own path (read
    `EVENT_STATUS`/`2` under the engine IRQ lock, route, the engine acknowledges
    its host events in `HOST_CLEAR`). A latched bit then finds them acknowledged;
    any later event rises on an open route.

- **Unload**: the same power-down readout includes the USSE task slots and the
  ring's pending count; with no event raised no MK task can start after it, so
  the pages are freed after the power-down writes.

## Module parameter (`mk=0`)

`poulsback.mk` is read-only at runtime (`0444`); `mk=0` at load is a diagnostic switch. The engine
then never loads or kicks the MK: the host owns every event (`HOST_ENABLE` `0x1a04300f`, `0x0204300f` on the SGX545), finishes
TA → 3D and feeds 2D itself with one 2D credit, `SUBMIT` packs no quads and partial-render steps run
on the host.

The pages are still allocated. `PDS` control holds the bootstrap's `0x4c` as under `mk=1`.
This mode has run with that word on a GMA 500.

## Debugfs

`dri/N/poulsback_mk` (mode `0444`) prints one line from host state and the
scratch page, without MMIO:

| Field | Meaning |
| --- | --- |
| `enabled`, `ready` | The `mk` parameter; the MK initialised and not lost |
| `kicker`, `write`, `read` | Kicks sent (the init kick included); ring indices |
| `completed`, `kicks` | Commands retired; event tasks that reached their end |
| `sw_irqs` | `SW_EVENT` interrupts the host took |
| `twod_jobs`, `twod_done`, `twod_irqs`, `twod_busy` | 2D jobs fed in full; completed; 2D complete tasks; completions that waited out `TWOD_BUSY` |
| `ta3d_jobs`, `ta_irqs` | Action lists run to the end (each Phase 2 and each `EXEC_ACTIONS`); TA finished tasks |
| `r3d_done`, `r3d_irqs` | 3D passes completed (both events); tasks that took an end of a raster |
| `ir` | IR0 and IR1 of the last event task |
| `spm_runs` | `EXEC_ACTIONS` segments the host saw complete without abort |
| `act_abort` | 0, or `0xdead0001` after an abort |
| `unknown` | Unknown opcodes |
| `chain_started`, `chain_late` | Chained jobs the MK started; of those, the ones decided at their command (late) |
| `chain_decl_busy`, `chain_decl_state`, `chain_decl_cancel` | Declines: USSE busy; event state or an MK 2D job; cancelled generation |
| `chain_dropped`, `chain_irq_skipped` | Entries dropped by a decline; chained starts that raised no `SW_EVENT` (always 0: every completion raises one) |
| `chain_run` | Flags of the last chained job started (id, generation, slot) |
| `chain_armed`, `chain_cancels` | Commands sent; generation bumps |
| `chain_no_oom` … `chain_no_busy` | Host refusals by reason (`oom split query 2d dep root vm full send gpu busy`, [job chain](#job-chain)) |
| `chain_fence_late`, `chain_fence_late_max` | 3D completions the host took behind the MK's count; the most completions behind |

The engine file's `partials` counts partial renders; its `spm` is the split's
current phase, 0 outside a split. After a partial render it reads `partials 1
spm 0`, while `spm_runs` here counts that render's segments.

## Developer workflow

1. Edit a source in `kernel/engine/mk/`. Assembly syntax and the supported subset:
   [MK assembly reference](microkernel-isa.md).
2. This command assembles the sources, places them in the resident USE and PDS images and rewrites
   `manifest.json` and `kernel/engine/poulsback_mk_image.h`:

    ```sh
    python3 -I -B tools/check-mk.py --write-manifest
    ```

3. This command (part of `make check`) rebuilds and compares:

    ```sh
    make check-mk
    ```

    It covers:

    - every instruction decodes and re-encodes to the same words;
    - for each core, the PDS programs take their routes (secondary: DMA then task with IR0 = 0, task only
      otherwise; event: IR0 and IR1 to `pa0`/`pa1`, then the task);
    - the wait budgets: three, one in the SGX545's image;
    - a single `USE_CACHE` invalidate within one 128-byte line;
    - no two branches in one instruction pair ([constraints](microkernel-isa.md#resident-constraints));
    - regions that neither overlap nor leave their window (8 KiB for `resident-main.use`, 4 KiB for
      the others);
    - the table of scratch words in `resident-main.use` against
      `struct poulsback_mk_scratch_page`;
    - the digests and the header.

    `tests/unit/test_check_mk.py` tests the checker.

4. The host suite (`tests/kernel/test_poulsback_engine.c`) plays the MK with a C
   model (`mk_mock_*`) of `resident-main.use`'s scratch updates; keep it in step.
   `tests/unit/test_mk_program.py` runs `resident-main.use` itself as each core's image has it, one
   task at a time, on a model of memory and registers without timing.
   `tests/kernel/test_poulsback_mk_image.c` runs the assembled words of `poulsback_mk_image.h` in
   the same way, with the driver's own packets and page layouts and a decoder apart from the
   assembler's. It takes each core's image from one table (`images`) and covers no 2D command.
5. A change to the image programs the hardware: it follows the procedure for
   hardware-programming changes in [AGENTS](../../AGENTS.md#boundaries) before it
   runs on a device.

### Adding a ring command

1. `poulsback_mk_ring.h`: the next opcode (`POULSBACK_MK_CMD_…`), its argument
   meaning and, for a result, a new field at the end of
   `struct poulsback_mk_scratch_page`; add its word index to the table in
   `resident-main.use`.
2. `resident-main.use`: a `check_…` test in the dispatch chain (each test's `!p0 br` goes to the
   next one; the last goes to `cmd_unknown`).

    End with `br cmd_ok` to retire it, or set `r16`, `r17`, `r5`, `r22` and `r7` = 0 (the quads done)
    and enter `pkt_loop`. Write results with `stad.bpcache` and fence before `cmd_ok`.

    A register poll takes the budget pattern (`limm rN, #0x40000`, `xor.tzero p0, rX, rN`,
    `p0 br …timeout`) and raises `WAIT_LOOPS` in `tools/check-mk.py`; leave the `USE_INV` triple
    where check-mk accepts it.

3. Regenerate and check (steps 2 and 3 above).

    The resident USE code spans two code pages (pages 3 and 15, code PTEs 0 and 1): 8192 bytes, of
    which `resident-main.use` may use 7936 from `+0x100`; check-mk refuses a region that crosses
    that window (4 KiB for the other regions). Keep hot paths in page 3 and put cold code at the end
    of the source.

4. `poulsback_mk.c`: a producer as `poulsback_mk_enqueue_twod` does it: the MK
   mutex, `mk_ring_begin_locked` for the refusals, the payload copied and flushed,
   `mk_ring_kick_locked`. Completion is a scratch sequence read with
   `mk_poll_seq`, or a synchronous wait for `read_idx` as in
   `poulsback_mk_exec_spm_segment`.
5. The C model in the engine suite, a test for the command and its refusals, a
   counter in `poulsback_mk_show` if the result needs one, and the tables on this
   page.

## How we know this

[BIF pause](../re/register.md#hw-boot-005--bif-pause-before-the-soft-reset),
[event domains](../re/register.md#hw-irq-001--status-domains) and
[completion fields](../re/register.md#hw-comp-001--event-and-cache-fields).
