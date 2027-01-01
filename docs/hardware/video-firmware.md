# MTX video firmware

The MSVDX video decoder contains an MTX, a small META-family microcontroller that takes the host's
messages, drives the decode hardware and answers. This page describes our own firmware for it: MIT
licensed, written as readable MiniM assembly in `kernel/video/fw/`, assembled by our own tool and
checked by `make check`, like the [resident microkernel](microkernel.md).

Its syntax and instruction subset are in the [assembly reference](video-firmware-isa.md); the host
side of the protocol is in [video](../internals/video/va-driver.md) and [video
protocol](../internals/video/protocol.md).

Imagination's Meta HTP GP instruction set manual (revision 2.1.235, see
[public documents](../reference/public-documents.md#instruction-sets-and-toolchains)) describes MiniM
encodings. The host contract, open sources, static analysis of Intel's MSVDX
firmware ([how it was used](../re/sources.md#vendor-msvdx-firmware)) and comparisons on our devices
supply the remaining evidence. The [publication page](../re/publication.md) describes how
the project reviews material for publication.

Comments in `kernel/video/fw/` and its tests tag behaviour with area numbers ("spec A6"):

- A1: [boot](#boot);
- A2: the message rings and status words ([intake](#message-intake));
- A3: render intake and the MMU;
- A4: the [control stream](#control-stream) and its [context save](#context-save-and-restore);
- A5: DMA;
- A6: the [slice engine](#slice-engine);
- A7: interrupts, watchdogs and reset safety;
- A8: [replies](#dispatch-and-replies);
- A9: the host kick ([intake](#message-intake)).

S1 to S4 are the rules under [failures and safety](#failures-and-safety).

## Sources

| File | Layer |
| --- | --- |
| `kernel/video/fw/msvdx-fw.s` | Build entry: includes the layers in dependency order |
| `kernel/video/fw/abi.s` | Host contract: address spaces, comms words, ring geometry, envelope layouts, the build switch, register roles |
| `kernel/video/fw/macros.s` | `LI`, `REGR`/`REGW`, `GLD`/`GST`, `CALL`/`RET`, `HOST_IRQ` |
| `kernel/video/fw/boot.s` | Reset entry and boot handshake |
| `kernel/video/fw/dispatch.s` | Main loop, RENDER (page directory check) and UNSUPPORTED handlers |
| `kernel/video/fw/dma.s` | DMA controller: channel start and completion wait (channels 0 and 2) |
| `kernel/video/fw/ctrl.s` | Control-stream interpreter, register-write guard S2, the commands' hardware steps |
| `kernel/video/fw/slice.s` | Slice engine: the per-slice events after COMPLETION, the reply case, the bit-21 pulse |
| `kernel/video/fw/context.s` | Context save and restore: the save at slice done, the restore replays, the VDEB flush-and-reset |
| `kernel/video/fw/ring.s` | To-MTX ring: wait and take |
| `kernel/video/fw/reply.s` | To-host ring: replies, the panic path |
| `kernel/video/fw/data.s` | Data RAM: firmware-owned state, buffers, control RAM, stack |
| `kernel/video/fw/manifest.json` | Byte lengths and SHA-256 of every source and both image variants |
| `kernel/video/poulsback_msvdx_fw_image.h` | Generated: the shipped variant, its text and its data ([loading](#loading)) |
| `tools/mtx_assemble.py` | Assembler ([reference](video-firmware-isa.md)) |
| `tools/mtx_decode.py` | Decoder: owns the encoding table (`FORMS`); lists an image or the generated header ([tools](video-firmware-isa.md#tools)) |
| `tools/check-msvdx-fw.py` | Builds and checks the image ([workflow](#developer-workflow)) |

Register offsets, message IDs, render flags, the signature and the ring geometry
are not restated in the sources: `abi.s` imports them from
`kernel/video/poulsback_msvdx_regs.h`, `src/video/msvdx_proto.h`,
`src/video/msvdx_firmware.h` and `src/video/msvdx_cmd.h` with `.cdefs`. The firmware
and driver share
one table of names.

## Memory map

| MTX address | What |
| --- | --- |
| `0x80900000` | Text (code); a unit at text byte offset `o` executes at `0x80900000 + 2·o` |
| `0x82882c00` | Data image (`DATA_ADDR`): ring indices, message and reply buffers, the previous job's context, control RAM (`ctrl_buf`, 2 KiB), stack |
| `0x82883c28` | `DATA_LIMIT`: data and stack end below it |
| `0x04800000 + R` | MSVDX register `R` (`MTX_REG_WINDOW`) |

The data window `0x82882c00..0x82883c27` lies inside the data RAM the host loads on
every chip. The build check refuses data outside the window, a text over the 32 KiB
code region and a text that reaches the data image: code and data share the MTX's one
local RAM at the same offsets.

Register roles (`abi.s`). The three bases `REGS`, `GLOBALS` and `SP` are written once, at reset,
from a constant (the build check holds this):

| Role | Register | Value |
| --- | --- | --- |
| `REGS` | `A1LbP` | `MTX_REG_WINDOW + 0x2000`: memory offsets −0x2000..+0x1ffc reach registers `0x0000..0x3ffc` |
| `GLOBALS` | `A1GbP` | `DATA_ADDR` |
| `SP` | `A0StP` | `stack_base` (reserved: no routine uses a stack) |
| `LINK` | `D1RtP` | Return address, written by `CALLR`; nested calls keep theirs in other data registers |

Routines take arguments and return results in the data registers their header
comment names; a "Uses" list there names registers the routine changes, not always all of them.
Callers keep live values in other data registers across calls (`ctrl_run` its stream pointer and
end in `D0Ar6` and `D0Ar4`), so check every caller before a routine changes one more register.

## Contract with the host

Before it starts the MTX the host has reset MSVDX, programmed the MMU (four
directory bases, invalidate) and RENDEC, reset the MTX, cleared the twelve comms words
`0x2fd0..0x2ffc`, seeded the watchdog compare registers (`0x066c`, `0x0678`), uploaded
text and data and set the PC to `0x80900000`.

Each side writes only the comms words it owns. The words that the table leaves out
(`0x2fd4`, `0x2fe4`, `0x2ff0`, `0x2ff8`) stay 0: this firmware does not use them.

| Comms word | Owner | Firmware use |
| --- | --- | --- |
| `0x2fd0` FW status | firmware | bit 0 idle: set while the to-MTX ring is empty, no job runs and no slice is pending ([slice overlap](#slice-overlap)) |
| `0x2fd8` scratch | firmware | the early-return count `ovl_early`, rewritten after each early return ([slice overlap](#slice-overlap)); debugfs `fw_scratch` |
| `0x2fdc` message counter | firmware | +1 per reply, after publishing the write index |
| `0x2fe0` signature | firmware | `0xa5a5a5a5`, written last at boot |
| `0x2fe8` to-host read index | host | read before every reply |
| `0x2fec` to-host write index | firmware | copy of `tohost_wr` |
| `0x2ff4` to-MTX read index | firmware | copy of `tomtx_rd` |
| `0x2ffc` to-MTX write index | host | polled for new work |

Both rings lie directly below `0x2fd0`, the to-MTX ring first (`0x2cc8`, 194 words), the
to-host ring below it (`0x2b44`, 97 words), above the VLR floor `0x2440`. Indices count
32-bit words; equal indices mean empty and one word stays free. The firmware's own
indices live in data RAM (`tomtx_rd`, `tohost_wr`); the comms words are copies the
host reads, so a stray host write there cannot move a firmware store.

The host's side, the preparation of the next picture's command pages and directory
included, is in [the VA driver](../internals/video/va-driver.md#hardware-decode-path) and the
[host protocol](../internals/video/protocol.md).

## Flows

### Boot

The firmware initializes its register roles and ring indices. The decoding image prepares the local
VEC state used by its slice paths and clears stale interrupt status before accepting work.

The firmware switches to interrupt level with `RTH`, verifies ISTAT and
enables the kick trigger. It writes the signature last.

A failed interrupt-level check halts before the signature, and the host's boot wait fails. There is
no boot reply. The MTX leaves the host's reset at background level on every chip, at first load and
at every reload, so the check passes on every boot ([source](../../kernel/video/fw/boot.s)).

### Message intake

The host writes envelope words, then its write index, then 1 to `MSVDX_MTX_KICKI`, which adds one to
the MTX's interrupt-level kick count.

`ring_wait` reads the host's write index; while it equals `tomtx_rd` it lets a pending slice finish
([slice overlap](#slice-overlap), point e), sets the idle bit and sleeps on a read of `TXSTATI`,
which waits until the kick count is not zero and takes one from it, then returns to the main loop,
which calls it again.

The indices
are the truth and kicks only wake the firmware: a kick that arrives during a job
stays counted, so the next sleep returns at once, and a surplus kick costs one
empty pass.

`ring_take` reads word 0 at the read index:

- ID 0 is padding: the host fills to the ring end, so the read index wraps to 0.
- A size outside 4..32 bytes, not whole words, or running past the ring end
  cannot come from the host's ring planner: the ring state is unknown, so the
  firmware enters the [panic path](#failures-and-safety).
- Otherwise it clears the idle bit, copies the envelope to `msg_buf` and moves
  the read index once, first in data RAM and then in the communications area.

### Dispatch and replies

| Message | Reply |
| --- | --- |
| RENDER (`0x81`, 32 bytes), page directory not the bound one | CMD_FAILED with the fence, with the host interrupt |
| RENDER (`0x81`, 32 bytes), built-in decoding variant | Executes the [control stream](#control-stream) and [slice engine](#slice-engine). On success, replies COMPLETED unless `NO_RESPONSE` is set. An MPEG-2 render with `NO_RESPONSE` can return with its slice pending. On failure, replies CMD_FAILED and, for fatal errors, sends HW_PANIC and parks. |
| RENDER (`0x81`, 32 bytes), diagnostic reply variant | Replies CMD_FAILED without executing the decode commands. |
| any other ID, or a RENDER of another size | UNSUPPORTED (`0xc6`, 4 bytes), the rejected ID in the header halfword, without the host interrupt (poulsback only; the host classifies it) |

The page directory check: the host binds its directory into all four
`MMU_DIR_LIST_BASE` registers and invalidates before it feeds a job
(`poulsback_msvdx_hw_bind_prepared`), and stamps the same address into each RENDER at
byte 4 (`msvdx_proto_stamp_renders`). The firmware compares that word with
`MMU_DIR_LIST_BASE0`, which it only reads.

The build assembles the image two ways (`RENDER_STUB_REPLY`):

- `MSVDX_COMPLETED_ID`, the decoding variant shipped by default: the render decodes; COMPLETED
  (`0xc0`, 12 bytes, the fence at byte 4, the render's flags word at byte 8) unless the render has
  `NO_RESPONSE`; the host interrupt only with `HOST_INT`.

    The kernel clears `NO_RESPONSE` and sets `HOST_INT` on every eighth render that is not the
    picture's last, so an intermediate COMPLETED feeds the next ones ([context
    save](#context-save-and-restore)).

- `MSVDX_FAILED_ID`, the diagnostic variant for error-path checks: CMD_FAILED
  (`0xc5`, 12 bytes, the fence at byte 4, status at byte 8) for every render, with
  the host interrupt. It checks the directory and starts no DMA or slice decode.

Bytes 2–3 of CMD_FAILED are 0. The PSB host defines a 16-bit flags field there
and does not read it; the driver carries it uninterpreted.

The status word at byte 8 is the render's flags word in COMPLETED. CMD_FAILED and a
paired HW_PANIC carry the current `MSVDX_INTERRUPT_STATUS` snapshot or the previously
captured, masked decode-error status. A non-job HW_PANIC uses the current snapshot.

`reply_send` works in this order:

1. waits while the to-host ring lacks room (it never overwrites words the host has not read);
2. writes the reply word by word, wrapping per word as the host's reader does (so it needs no
   padding);
3. moves the write index once;
4. counts the reply;
5. raises the host interrupt when asked: `HOST_IRQ` stores `MSVDX_IRQ_MTX` (0x4000) alone into
   `MSVDX_INTERRUPT_STATUS`, to raise the host interrupt.

The host clears it through `MSVDX_INTERRUPT_CLEAR`. On Poulsbo the store keeps the
other pending bits ([HW-MSVDX-008](../re/register.md#hw-msvdx-008)): on the
[Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#video), bit 26, pending before
the HW_PANIC reply's store, was still set when the host read the register after
clearing bit 14, and with the MTX parked nothing could have raised it again. On Oak
Trail this is a hypothesis ([open items](#open-items)).

### Control stream

`ctrl_run` first fetches the render's control stream into `ctrl_buf` (its byte count is the RENDER's
header halfword, low 12 bits), then walks it.

The fetch programs the MTX core DMA: `MTX_CDMAA` = the buffer's byte offset in the MTX's one local
RAM, and `MTX_CDMAC` = enable | length in words. Code and data share that RAM at the same offsets, so
the build check keeps the text below the data image. The fetch starts DMAC channel 0 on the
descriptor list
at RENDER byte 8.

A start (`dma_start`) marks the channel busy, sets `MSVDX_CONTROL` bit 12 (`DMAC_CH0_SELECT`) from
its own read-back (clear for a core-DMA transfer), writes `PER_HOLD` 7, `SETUP` the list's byte VA,
`PERIPH` the MMU group (0, or 1 for a context block that goes between MTX RAM and memory), then
`COUNT` the list interrupt and the list start.

`dma_wait` polls the busy channel's `IRQ_STAT` until `TRANSFER_FIN` or `LIST_FIN` and writes the
value back without those two bits.

The DMA wait takes at most `DMA_WAIT_POLLS` status reads (`0x40000`).
An expiry marks the failure fatal. The dispatcher reports CMD_FAILED,
then HW_PANIC with the DMA wait site, and stops taking messages.
The channel's transfer may still be active. The host retains the affected
BOs, VM and codec-state page in HOLD.

On the VAIO P with this firmware, the MTX's PC histogram during an MPEG-2 decode without other
memory load puts one pass of the wait loop at 37–42 cycles. Scaled by the event poll's measured time
per cycle ([slice engine](#slice-engine)), that is 0.18–0.22 µs, so the bound is about 47–57 ms per
wait ([HW-MSVDX-007](../re/register.md#hw-msvdx-007)). A slower read lengthens it.

A picture can wait more than once. The host's 2 s job timeout (`VIDEO_JOB_TIMEOUT`) applies to the
whole job.

Each command is a word with the opcode in bits 31:28 and its operand words after it, as
`src/video/msvdx_cmd.h` builds them.

The host validator (`src/video/msvdx_validate.c`) owns the full grammar; the firmware checks on its
own what keeps it safe.

Before it decodes the first command the firmware sends the job's RENDEC tokens, and from then on
every failure is [fatal](#slice-engine): CMD_FAILED, HW_PANIC and park. Only a wrong page directory
and `CTRL_E_SIZE` refuse a job with a plain CMD_FAILED. A DMA wait that expires before the tokens,
or a pending slice that fails to finish, is fatal too.

| Reason | Result code | Raised when |
| --- | --- | --- |
| 1 | `CTRL_E_SIZE` | The size is not whole words, is 0 or is over 2 KiB |
| 2 | `CTRL_E_BOUNDS` | A command's operands run past the stream |
| 3 | `CTRL_E_OPCODE` | The host validator would not accept the opcode (NEXT_SEG, an LLDMA outside SR_SETUP and the unassigned ones) |
| 4 | `CTRL_E_FIELD` | A reserved bit is set, a skip has another condition than 1 or an empty body, or SR_SETUP's flags, byte count, bit offset or list form are wrong |
| 5 | `CTRL_E_RANGE` | A register write lies outside the decode windows (rule S2 below) |
| 6 | `CTRL_E_END` | The stream does not end with COMPLETION as its last word |
| 7 | `CTRL_E_TIMEOUT` | A bounded wait expired ([wait sites](#slice-engine)) |
| 8 | `CTRL_E_NO_SR` | COMPLETION came without an SR_SETUP before it |
| 9 | `CTRL_E_DECODE` | An error bit rose in `MSVDX_INTERRUPT_STATUS` |
| 10 | `CTRL_E_TOKEN` | A RENDEC token came back that is not this job's |
| 11 | `CTRL_E_ORDER` | A VDEB event came before the steps it needs |
| 12 | `CTRL_E_NO_HEADER` | A save or restore in a job without a HEADER |
| 13 | `CTRL_E_RESTORE` | The restore block is not this context's, or is damaged |

| Command | Operands | Firmware action |
| --- | --- | --- |
| NOP (`0x0`) | 0 | none: one word, its low 28 bits ignored (the host validator accepts it) |
| HEADER (`0x7`) | 3 | the slice parameters and the context save/restore descriptor addresses, kept with the job (`job_*`); no register written. The back end takes `SLICE_PARAMS` from host RENDEC data. The command word's context id is not used |
| HEADER_VC1 (`0x9`) | 5 | the range-map luma base (flags in bits 7:0) and chroma base, kept with the job, then as HEADER |
| REGVALPAIR_WRITE (`0x1`) | 2 per pair (bits 19:0) | each pair's register is its MTX bus address (`MTX_REG_WINDOW` `0x04800000` + offset), as the host's validator checks it; every address checked first, then each value stored to it in order, a pair into the command window (`0x1000..0x1fff`) only once `MSVDX_COMMAND_SPACE` shows room; a refused command writes none of its pairs (a room timeout leaves the earlier pairs written) |
| RENDEC_WRITE (`0x2`) | bits 19:0 | each word in order into the RENDEC write port `MSVDX_RENDEC_WRITE_DATA` (`0x0894`), once `MSVDX_RENDEC_SPACE` (`0x062c`) bit 0 shows room |
| CONDITIONAL_SKIP (`0x8`) | bits 19:0 | skip the body when this job's context tag (RENDER byte 12, low 8 bits) is the last completed job's; otherwise run it |
| SR_SETUP (`0xb`) | 3 | Checks flags, byte count, bit offset and list form before arranging the bitstream DMA. Waits for setup before handing the stream to the front end. |
| SLLDMA (`0xc`) | 0 | bits 27:0 = the list's byte VA >> 4: wait for channel 0, then start it with `DMAC_CH0_SELECT` set and MMU group 0; COMPLETION first waits for that list. A bitstream LLDMA (`0xa`) is no command of its own: it stands only as SR_SETUP's list, and the host validator holds SR_SETUP's byte count to that list's total bytes |
| COMPLETION (`0x6`) | 0 | Waits for pending list DMA, consumes required context/codec state and aligns the bitstream before starting the front end; a synchronous slice that is not its picture's first leaves the front end to its restore point ([context save and restore](#context-save-and-restore)). |

The tokens are a codec-change token when the codec differs from the previous job's, then
always a back-end-start token. COMPLETION waits for the codec-change token and pulses the
back-end reset before it enables the front end for the new codec.

So the back end is not reset while a front end decodes. [Slice overlap](#slice-overlap) keeps that
rule: a job of another codec first resolves the pending slice, whose front end has already ended.

[Control implementation](../../kernel/video/fw/ctrl.s)

### Slice engine

COMPLETION starts the front end, except for a synchronous slice that is not its picture's first: the
slice engine starts it once the restore-point token is handled.

The slice engine prioritizes the return token, then services the other expected bits, acknowledging
the bit it takes. It waits at most `0x400000` status reads per event (`EVENT_POLLS`).

On the [VAIO P](../devices/umpc/sony-vaio-p-gen-2.md#video) with this firmware, MTX samples during H.264
and MPEG-2 decode without other memory load put one pass of the event poll (`.Lev_poll`, 24
instructions, one of them the `INTERRUPT_STATUS` read) at 281 ns and 55–57 cycles, taking a
16-bit ALU instruction as one cycle. That puts the MTX clock at about 200 MHz; the read costs about
11 cycles more than an ALU instruction ([HW-MSVDX-007](../re/register.md#hw-msvdx-007)).

On the VAIO P, one such wait therefore lasts at most about 1.18 s. A slower read, as under memory
contention, lengthens it; it stays under the host's 2 s job timeout (`VIDEO_JOB_TIMEOUT`) while a
pass takes under about 475 ns.

A job can have multiple waits; that timeout bounds the whole job. The front-end and back-end
watchdogs provide additional error signals.

[Slice event program](../../kernel/video/fw/slice.s)

| Event | Step |
| --- | --- |
| Bit 0, front-end end of slice | Front-end watchdog off, then any pending slice is resolved. At the render's last macroblock (picture end) five closing words go to the RENDEC. Then the RENDEC flush and shift-register command 4 with its response. MPEG-4 saves its front-end state here, at every front-end end |
| Bit 6, a token came back | Its words must be this job's, else `CTRL_E_TOKEN`. Back-end start: resolves a pending slice, resets VDMC/VDEB for a new context and arms the back-end watchdog. Restore point: replays the context when the job needs a restore, then enables the front end. A codec-change token is an error here: COMPLETION has taken this job's |
| Bit 18, VDEB slice done, with a slice pending (only before this job's back-end start) | It is that slice's: `prev_resolve` takes it ([slice overlap](#slice-overlap)) |
| Bit 18, VDEB slice done, otherwise | Back-end watchdog off. Needs the front-end end and the back-end start first, else `CTRL_E_ORDER`. With a picture end it waits for picture done; otherwise a sync job [saves its context](#context-save-and-restore) unless a RENDER of the same context is next in the ring, and waits for flush done after a save; any other job replies now |
| Bit 17 or 19, picture or flush done | needs this job's slice done with its picture ended or its context saved, else `CTRL_E_ORDER`; the job replies |

Every pass checks the error set first (`0x2f811f0e`). It covers VEC, RENDEC, MMU, VDMC and VDEB
failures and command or read timeouts. Bits 12 and 29 in it are the front-end and back-end watchdog
compare matches (`CR_FE_WDT_CM0` and `CR_BE_WDT_CM0` in `msvdx_core_regs_io2.h`).

The firmware arms the front-end watchdog when the slice engine starts and the back-end one at the
back-end start, each only when its host-seeded compare value is not 0, and disarms each at its
half's end of slice.

A synchronous slice after its picture's first enables its front end only at the restore point's end
([context save and restore](#context-save-and-restore)), so the front-end watchdog is armed through
the restore point:

- the token's tail check, or
- with a restore, a VDEB flush-and-reset on a new context, the load of the 0x198-byte state block
  (one core DMA) and at most 162 replayed command writes (the replay's OPERATING_MODE, 80 logged
  pairs, up to 78 of them again into the second bank, and the three closing writes).

The host seeds the front-end compare value `0x334` and the back-end one `0xBB80`
(`MSVDX_FE_WDT_CM0_INIT`, `MSVDX_BE_WDT_CM0_INIT`). Not measured: how long the restore takes against
the front-end compare. A restore that stalls past it trips bit 12 and fails the job like a front-end
stall.

A back-end stall on the [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#video)
reported bit 29
alone, with the back-end timer past its compare value and the front-end timer disarmed. The
watchdogs restart on progress, so a slow but progressing slice trips neither.

An error fails the job with `CTRL_E_DECODE` and keeps the masked status in `ctrl_error_status`.

Every failure from the first token on is fatal. A token may be left in
the RENDEC loop or the back end may be partway through the picture.
The dispatcher sends CMD_FAILED with the job fence and status
without a host interrupt, then sends HW_PANIC with that status and
an interrupt, and parks in `fw_halt`.

**Bit 26, MTX command timeout.** The error set includes INTERRUPT_STATUS bit 26
(`CR_MTX_COMMAND_TIMEOUT_IRQ` in `msvdx_core_regs_io2.h`). No register in the MSVDX headers
sets, scales or masks its timer, and no vendor driver programs one. Hypothesis: it is an
internal bus timeout under memory contention with SGX
([HW-MSVDX-H002](../re/register.md#hw-msvdx-h002)).
[Shared memory bus](memory-bus.md#msvdx-bit-26-mtx-command-timeout) owns the observations, and
the [VA driver](../internals/video/va-driver.md#completion-recovery-and-hold) the kernel's
resubmit of such a picture.

The panic's word at byte 4 is `info << 8 | reason`, the reason a result code of the [table
above](#control-stream). The host uses the reason and site to decide whether reload can be admitted.
Info carries the unexpected token shifted down by eight, or zero when there is no extra detail.

For a bounded wait expiry (`CTRL_E_TIMEOUT`, reason 7), info is
`prev_pending << 23 | slice_state << 16 | site << 12 | register`:

| Bits | Field |
| --- | --- |
| 11:0 | The register's byte offset below `0x1000` |
| 15:12 | The wait site |
| 21:16 | The job's slice state: FE end `0x1`, back-end start `0x2`, slice done `0x4`, picture end `0x8`, saved `0x10`, FE done `0x20` |
| 23 | A pending MPEG-2 slice |

The kernel log decodes the fields (`src/video/msvdx_proto.h`
`msvdx_panic_wait_reg`). A panic not from a job (`fw_panic`) sends 0.

| Site | Wait | Register | Bound |
| --- | --- | --- | --- |
| 1 | slice engine event wait (`slice.s` `.Lev_poll`) | `INTERRUPT_STATUS` | `EVENT_POLLS` |
| 2 | codec-change token (`.Lcodec_poll`) | `INTERRUPT_STATUS` | `EVENT_POLLS` |
| 3 | pending slice's slice done (`prev_resolve`) | `INTERRUPT_STATUS` | `EVENT_POLLS` |
| 4 | VDEB flush-and-reset (`context.s`) | `INTERRUPT_STATUS` | `EVENT_POLLS` |
| 5, 6 | FE end RENDEC flush: ready, done | `RENDEC_STATUS` | `EVENT_POLLS` |
| 7, 8 | token push RENDEC flush (`TOKEN_FLUSH`): ready, done | `RENDEC_STATUS` | `DMA_WAIT_POLLS` |
| 9 | shift-register response (`POLL_BIT`) | `VEC_SHIFTREG_COPRO_RESP_MSWRD` | `DMA_WAIT_POLLS` |
| 10 | command window or RENDEC port room (`SPACE_WAIT`) | `COMMAND_SPACE`, `RENDEC_SPACE` | `CMD_SPACE_POLLS` |
| 11 | DMA channel completion (`dma_wait`) | `DMAC0/2_IRQ_STAT` | `DMA_WAIT_POLLS` |

`tools/check-msvdx-fw.py` checks that the sites are distinct, 1..15 and used,
and that every `WAIT_FAIL` names one.

### Slice overlap

The next render of a picture can start while the back end finishes the current slice.

**Early return.** After its FE end and back-end start, whichever comes last,
the slice engine returns without the slice done (`.Lovl_try`) when all hold:

- the job is MPEG-2 (CODEC_MODE 3) with ASYNC_MODE not 0; MPEG-4, H.264 and VC-1 stay serial;
- `NO_RESPONSE` is set: no reply is due. The kernel clears it on every eighth render that is not
  the submission's last, and the validator requires the last one without it, so those stay serial;
- no picture end;
- the back-end start was taken;
- the whole FE end-of-slice sequence finished (flush, master select 1,
  command 4 and its response);
- no slice is pending.

The slice is then pending: `prev_pending` 1, `prev_tag` and `prev_fence` its
job's context tag and fence (`ring_take` overwrites `msg_buf`),
`ctx_prev_saved` 0, its BE watchdog still armed.

**Resolve.** One routine, `prev_resolve`, waits for the pending slice's VDEB slice done (bit 18): it
polls `MSVDX_INTERRUPT_STATUS` within `EVENT_POLLS` reads; on bit 18 it clears it, disarms the BE
watchdog and clears `prev_pending`.

An error bit (`CTRL_E_DECODE`), bit 17 or 19 first (`CTRL_E_ORDER`) or expiry (`CTRL_E_TIMEOUT`)
fails, fatally.

`prev_resolve` never touches MTXBLOCK or the FE end bit: those stay latched for the current job. It
runs at these points, so nothing else meets a busy back end:

| Point | Where | When |
| --- | --- | --- |
| a | `ctrl_run` entry, before the fetch | unless the job is an MPEG-2 async render with `prev_tag` and `prev_fence` (the same picture); so a codec change, the VC-1 reset, a restore or a new context always find the back end idle |
| b | the current job's back-end start | resolves pending slice before programming the back end |
| c | the current job's FE end | after the FE watchdog is off |
| d | before every reply: COMPLETED, CMD_FAILED off the fatal path (refusals before the first token), UNSUPPORTED | a failure makes the reply the fatal path (CMD_FAILED, then HW_PANIC); the fatal path itself does not wait |
| e | `ring_wait`, before the idle bit | the host gates clocks on it; a failure sends CMD_FAILED with `prev_fence`, then HW_PANIC |

A slice done seen in the current job's own event loop while a slice is pending, before the job's
back-end start, is the pending slice's: `prev_resolve` takes it there too. After the back-end start
nothing is pending any more ((b) resolved it), so the order rules apply; both at once is
`CTRL_E_ORDER`.

A failed resolve's HW_PANIC `+4` is its own reason alone, also after a refusal in `ctrl_run`.

An error in the current job's loop is fatal, as always in the
slice engine; the pending slice and the current job are renders of one kernel
job, so the host fails that one kernel job.

**Counter** in data RAM: `ovl_early` counts early
returns and is copied to the comms word `COMMS_SCRATCH` (`0x2fd8`) after each
one. The debugfs file `poulsback_video` shows the
scratch word as `fw_scratch: N` while the firmware is ready, else
`fw_scratch: -`; the job-timeout dump prints it as `scr=`.

The comms words lie in VEC local RAM, and an idle Poulsbo unit has the VEC clocks off. The kernel
takes the word with the last reply that leaves the unit idle, before it lowers the clocks, and the
debugfs read touches no register.

### Context save and restore

A synchronous slice that did not reach the picture's end needs its decoder
state later. After its slice done the firmware looks at the next queued message: a RENDER of the
same context goes on with the resident state, anything else, an empty ring included, makes it save
that state before it replies. It waits for the VDEB flush and the transfer.

The block goes to the context's own state page, which the kernel allocates per file and context and
names as both the save and the restore address.

A restore in the previous job's context replays the block still in MTX RAM when it carries the job's
tag; a restore in a new context always loads the page. The kernel gives a context a new tag whenever
another file, context or codec ran in between and after a reload, so a loaded block's tag is an
earlier one: the page identifies the block.

The block's first word holds the tag, the saved mark and the codec mode from bit 12; a loaded block
must be a save of the job's codec (a page never saved holds 0, and a slot the client reused for
another codec holds that codec's block: either fails the job). The restore path then refuses an
invalid count or index.

VC-1 uses its own state block. MPEG-4 saves its front-end state at every front-end end and loads it
at HEADER in a new context.

A synchronous slice that is not its picture's first sends a restore-point token at COMPLETION and
leaves the front end off. The back end reaches the token without front-end data. The firmware
replays the context there when the job needs a restore, otherwise only checks the token's last word,
and only then enables the front end, as Intel's firmware does
([vendor MSVDX firmware](../re/sources.md#vendor-msvdx-firmware)).

On device, a front end decoding during the replay shifted VDEB's above-row writeback by one or two
macroblocks until the next flush, so the firmware waits for the restore.

The save walks the register log, a ring of 8-byte entries in VEC RAM from
`0x440` to `0x6c0`, from `VEC_VLR_COMMANDS_BUF_POINTER & 0xffc`. That
pointer is 4-byte granular, so any entry address outside the ring, past
its end or below its start, wraps to `0x440`.

The kernel keeps up to 16 envelopes of a picture queued and asks for an interim reply on every
eighth, so the next burst is normally in the ring before the current one ends and the firmware saves
only between submissions (a picture split over several) or when another context's job runs between
them.

An interim reply the host services late can still leave the ring without the picture's next RENDER,
and the firmware then saves and restores within the picture.

[Context code](../../kernel/video/fw/context.s)

A failed job clears the previous context, so the next job never skips its
context setup.

## Failures and safety

The firmware stays within its allowed registers and memory (S1, S2). The host detects a
changed state (S3) and reloads only after it has proved the writers stopped (S4). After an
unknown outcome it keeps what the decoder may still reach in HOLD.

- **S1, MMU registers are host-only.** The firmware never stores into the MMU block
  (`0x0680..0x06df`: `MMU_CONTROL0`, the bank index, the directory bases, `MMU_MEM_REQ`), the MTX
  block (`0x0000..0x03ff`), the DMAC block (`0x0500..0x05ff`) or the SYS block (`0x0600..0x06ff`)
  except named registers:

    - `MTX_CDMAC`/`MTX_CDMAA` (core DMA);
    - the registers of DMAC channels 0 and 2 (never 1, 3 or `SOFT_RESET`);
    - `MSVDX_INTERRUPT_CLEAR`, `MSVDX_INTERRUPT_STATUS` and `MSVDX_CONTROL`;
    - the FE/BE watchdog control and timer registers (`0x0664`, `0x0668`, `0x0670`, `0x0674`).

    `MSVDX_CONTROL` takes one store
    site, in `dma_start`, of its own read-back with bit 12 alone changed: the check
    follows the value (read-back, OR the bit, SUB the bit, ADD `(x AND 1) << 12`)
    and refuses any other step or a branch target in between.

    Besides that, each allowed soft-reset pulse has one routine with exactly two stores: the
    read-back with the bit set, then with it clear (followed as read-back, a copy shifted to bit 0,
    AND 1, shifted back, SUB from the read-back, ADD a known `1 << bit`).

    The routines:

    - `vdeb_reset` (bit 21, VDMC/VDEB soft reset);
    - `fe_reset` (bit 16, front end, VC-1 new context);
    - `codec_reset` (bit 20, back end, codec change, followed by `VEC_CONTROL` ← `0x100`).

    VC-1 and interleaved MPEG-2, VC-1, MPEG-4 and H.264
    clips were checked during development with this image and with
    [Intel's MSVDX image](../re/sources.md#vendor-msvdx-firmware), in the same boot, on the Dell
    Inspiron 1210, Fujitsu LOOX and Fujitsu Q550. The register-state check stayed clean. The driver
    now loads only this image.

    The image runs at interrupt level for good after its one `RTH` (in `reset`, checked), so no
    interrupt splits that read-modify-write.

    The interrupt status takes one store site, in `reply_send`, of the constant `MSVDX_IRQ_MTX`
    only; the check counts the sites and resolves the stored value. The watchdog compare registers
    are host-seeded and refused.

    Of the core registers the firmware writes only `TXMASKI` (the kick enable, ORed into the value
    the host's reset leaves). With no timer-register write (this rule and S1) it never arms the MTX
    timer, and its hardware waits are polls bounded by read counts.

    Only the idle sleep on `TXSTATI` waits for a trigger. A wake from another trigger the reset left
    enabled returns to the main loop, which re-reads the ring indices ([message
    intake](#message-intake)), so it can cost empty passes but not wrong work ([open
    items](#open-items)).

    The firmware's constant-address stores into the command window are a named list too
    (`CMDS_STORES`: the VDEB flush-and-reset's and the VC-1 replay's).

    Every register store has a constant address (`REGW`, or a data register loaded from a constant),
    except the named computed paths:

    - the to-host ring store in `reply_send`, whose address derives only from `tohost_wr`;
    - the host register write in `ctrl_regvalpair` (rule S2);
    - the register-log block in our data (`ctx_save`, at most 80 entries);
    - the log replay (`ctx_restore`: registers `0x1400`/`0x1600` + 2 × an even index byte, at most
      `0x1fe`).

    `tools/check-msvdx-fw.py` decodes the image and
    resolves every store; a violation fails the build.

- **S2, host-supplied register writes are range-checked.** Subtract `0x04800000`
  from each REGVALPAIR address. The resulting byte offset must be aligned to four
  bytes and lie in VDMC/VDEB (`0x0400..0x04ff`) or the VEC IQ RAM, VEC and command
  windows (`0x0700..0x1fff`). An invalid address fails the job, fatally, before any pair
  of the command is written.
- **S3, detection.** The host compares the MMU and RENDEC state it programmed
  after each picture and before any reset; a mismatch is a HOLD, with one
  exception (`src/video/msvdx_s3.c`). A RENDEC register (`0x0870`-`0x0878`) read
  as 0 while INTERRUPT_STATUS bit 24 (SYS_COMMAND_TIMEOUT) rose around the
  read gets up to three re-reads 20 us apart.

    Rose means clear in a reference
    value (the IRQ handler's entry value after a picture, one read before the
    check of a reload) and set right after the mismatch.

    Two consecutive re-reads
    equal to the programmed value recover it: the job keeps its result, the bit is
    cleared, and one warning line and `s3_reread_recovered` in debugfs record it
    (observed on the Dell Inspiron 1210: a RENDEC base read 0 with the bit newly raised, the
    programmed value back on the next reads, directories intact).

    A nonzero wrong
    first read, any other nonzero re-read value, an MMU register, a second register in one
    check and the check before suspend (no reference) stay a HOLD.

    Unread: a RENDEC register still 0 after the re-reads, or read 0 with the bit already set in the
    reference (no re-read can tell), with the bit set and every other register matching. After a
    picture that is a HOLD. Before a reload's reset, the reset decides (`hw_s3_after_drain`): with
    the writers stopped and the MMU paused and drained, it clears the bit (one that stays set is a
    HOLD) and reads the register twice:

    - the programmed value both times goes on (`s3_drain_reread_recovered`);
    - another value, or a 0 without the bit, is a HOLD;
    - a 0 with the bit raised again is a register the bus does not answer, and the reset goes on
      (`s3_unreadable_reset`).

    All ones from any of these reads, `INTERRUPT_STATUS` included, is the HOLD of a unit that no
    longer answers (below), not a raised bit.

    The outcome of an unanswered register is safe because:

    - the reset and the MMU set-up write every RENDEC register again;
    - S3 compares them after the next picture;
    - the RENDEC can reach only the bound directory's pages: its bases are MSVDX virtual addresses,
      and the check found all four directory bases ours and no MMU bypass bit set in `MMU_CONTROL0`
      (bits 24-27, one per requester). A base of 0 lies below the lowest mapped address: a fault,
      not a write.

    Each outcome logs one line.

    Rate window: a recoverable event that would be the
    fourth within 10 minutes (counted from the oldest of the last three
    recoveries, monotonic clock) is a HOLD, logged with an ALERT line that gives
    the four times; the state-check line then says the window tripped.

- **S4, reload admission.** The kernel's side of a failed job (custody of its buffers, which
  panics allow a reset, the resubmits) is in the
  [VA driver](../internals/video/va-driver.md#completion-recovery-and-hold). An expired DMA
  wait of the firmware is a HOLD: the channel's progress is unknown.

    Before reload, the live gate admits masking the decoder interrupt. The host closes and drains
    the display-controller route, services pending decoder state and compares the powered decoder's
    firmware and MMU state. HOLD wins over reload.

    The reset pauses the decoder MMU and drains its read count (`MMU_MEM_REQ`, zero on 10 reads in a
    row) before any unit is reset, while every requester is intact, as the open vendor resets that
    drain do (Cedarview and Medfield `psb_msvdx_reset`, [open
    sources](../re/sources.md#open-reference-sources)).

    The reset then makes the checked MTX and DMA writer stop, pauses again, drains again, settles a
    register S3 left unread (above) and soft resets. The writer stop can itself start a few reads,
    which the second drain sees finish.

    The reason for this order is a hypothesis ([open items](#open-items)): a DMA channel reset with
    reads in flight leaves reads the count no longer shows, and the next job's first DMA then
    stalls.

    If the stop is unproved, reset fails and resources stay held.

    A drain still showing reads at its 1 ms bound, and a count read after the soft reset, are logged
    with the raw register and a running count since the device was bound; the reset goes on, unless
    the register reads all ones. The 8-bit count can read below zero (`0xf5`), and a drain treats it
    like any other count. A residual count does not alone refuse this path.

    **A unit that no longer answers** reads all ones. A load, a reset or a suspend ends at the first
    such answer, on every chip: HOLD at once, with no further access. The admission of a reload
    belongs to the picture's check instead: a silence that begins there still gets that check's few
    bounded writes, then HOLD. The HOLD does not mask the unit's interrupt either, as that would be
    a write to a unit that is gone. Two answers are not taken for it by themselves: a word of the
    MTX's RAM, where the port's status decides, and the read-back of the interrupts' clear, where
    the next register does. A drain on the chips without `reset_pulse` waits to its bound first.

    **A reset by pulses.** Poulsbo, Oak Trail and Tunnel Creek take the soft reset as one write of
    `0x11110100` to `CONTROL`. For Cedarview's record (`reset_pulse`) the reset first sets bit 27 of
    `RENDEC_CONTROL1`, which stops the output buffer's decode side, writes `0xFFFFFEFF` to `CONTROL`,
    reads it back, writes 0, drains once more, and only then writes the core's bit 8 alone. The
    reset of every unit at once, the motion compensation's bit 21 among them, must find no memory
    traffic, which could stop the bus and the machine with it. So here each drain waits up to 50 ms,
    and reads still counted then refuse the step that would follow, be it the writer stop, the pulse
    or the core's bit: HOLD, with the MMU left paused. An MMU fault whose reads stay in the paused MMU
    therefore ends in HOLD on this chip, not in a reset. One board has run this order with an idle
    unit: every drain read 0, and the clocks and `MMU_CONTROL0` came back as `1` and `0x0F000000`.
    With a decode under way it has not run yet. The four bypass bits of that last word are why the
    MMU set-up reads it back: the load is refused if one stays set.

    Successful reload or checked suspension releases non-HOLD retained owners and advances the reset
    generation. Successful unmap uses the same checked suspension.

    The host interrupt enable is set while the display-controller route is still masked; an event
    raised in between can keep the decoder's output asserted without latching `INT_IDENTITY`, and
    then no later event interrupts.

    Opening the route therefore services pending decoder status once under the interrupt lock, after
    a reload and at the first boot; after a system resume the route opens in `gma_irq_publish`,
    which services the decoder as it does SGX.

    A pending MMU fault with no job fed is a HOLD with its fault dump.

    **MMU fault reset.** As the vendor drivers do (EMGD `msvdx.c`, Intel's GPL Medfield
    `psb_msvdx.c`: pause the MMU, clear only the fault bits, reset before the next job), an MMU
    fault raised while a job is fed, on a page the bound directory maps (the job's address space or
    the decoder's private command and RENDEC table, with the directory entry equal to the one its
    source holds), fails the job with `-EIO`.

    The job's buffers stay owned until the reset, as after CMD_FAILED; the MMU stays paused until
    then; the next job runs the full reset (checked writer stop, soft reset, MMU set-up, directory
    bind and INVALDC).

    The firmware's CMD_FAILED and its HW_PANIC for the expired DMA wait (`WAIT_SITE_DMA`) that
    follow such a fault are part of it; without the fault that panic stays a HOLD.

    Before that reset, a fault bit of a requester the event has not raised yet belongs to the same
    event; a repeated bit is a HOLD.

    A HOLD remains:

    - for a fault with no job fed, on an unmapped page or one whose directory entry differs from its
      source;
    - for a failed retain;
    - within 16 job completions of the last such reset (`VIDEO_FAULT_REARM_JOBS`: a fault the reset
      does not cure recurs on the next job);
    - for a failed writer stop or S3 mismatch at the reset.

`fw_panic` reports HW_PANIC (`0xc7`, 12 bytes) with byte 4 zero once and stops in
`fw_halt`; the host classifies it under the same rules. The firmware
bounds its hardware waits. Waiting for its host can remain unbounded
when the to-host ring is full or when the firmware sleeps until the next
kick.

## Open items

Each item says what is not known and what would settle it.

- **Triggers enabled after the host's reset.** Not recorded: the firmware ORs the kick into whatever
  `TXMASKI` holds. A host read of `TXMASKI` after the reset, or MTX PC samples while idle, would
  show it.

    A trigger that stayed raised would turn the idle sleep into a poll of the ring indices: a power
    cost, not wrong work ([S1](#failures-and-safety)).

- **Wait durations under memory load and on Oak Trail.** The [DMA wait](#control-stream) and [event
  wait](#slice-engine) durations are VAIO P figures without other memory load. The same MTX sampling
  on the Q550/C and under a compositor would measure them.

- **Why a reset must drain before its DMA channel reset.** Hypothesis: a DMA channel reset with
  decoder reads in flight leaves reads the `MMU_MEM_REQ` count no longer shows, and the next job's
  first DMA stalls. The reset pauses and drains before the writer stop (S4), as the open vendor
  resets do.

    A long decode run with bit-26 resets that shows no first-DMA stall supports it; such a stall
    after a drain that read zero refutes it.

- **A picture that ends without its last macroblock.** At a slice done without the picture's end, an
  async job replies at once.

    Two kinds of picture end so: a damaged one that never reaches its last macroblock, and an MPEG-2
    field picture, for which the VA driver names the frame's last macroblock row. The field's own row
    may be the right one: H.264 and VC-1 field pictures name theirs, and a field's slices start in no
    later row.

    Either can leave the VDEB with rows it has not written out, and the next picture of the same
    context gets no back-end reset. Not observed, and MPEG-2 field pictures have no recorded device
    result. Two clips against a software decoder decide it: an MPEG-2 stream of field pictures, and a
    good picture after one with its last slice removed.

- **A shift-register read of zero bits.** After its 16-bit peeks, COMPLETION sends one co-processor
  command for the remaining bits of the slice's bit offset, also when none remain. It happens at a
  slice whose offset is a multiple of 16: some of VC-1, H.264 and MPEG-4, not MPEG-2, whose offset is
  38 (the start code and six header bits).

    No failure is tied to it, and no board run has isolated such slices. It costs one more wait on
    a VEC register ([HW-MSVDX-H004](../re/register.md#hw-msvdx-h004)). Skipping it needs the usual
    decode set on a board.

- **A slice after the picture's end.** A further slice after the picture's end fails the picture.
  Whether to skip the restore there is open.

- **Room in the RENDEC buffers.** The firmware writes a RENDEC word when `RENDEC_SPACE` bit 0 shows
  room. Whether that bit also covers the two RENDEC buffers in memory (2 MiB and 512 KiB) is not
  known. It would matter only when the front end has nearly filled one before the back end reads it,
  as a very high bit rate intra picture could. Not observed. Such a clip decoded bit-exactly, with the
  buffers' fill sampled near the limit, would show that bit 0 is enough.

- **MPEG-4 base registers.** The firmware writes `0x0e20` = 0, `0x0e14` = `0x6c0` and `0x0ee4` = `0x440`
  for MPEG-4. With a base of 0 in `0x0e14`, co-located skips in B-VOPs and 720p P-VOPs decoded wrongly
  on a Poulsbo board. Whether that base alone caused it is not known: it was not tested apart from
  the VEC RAM layout written at boot. MPEG-4 clips with B-VOPs and co-located skips, run with that one
  value changed, would show it. The firmware keeps the values that decode correctly.

- **Set-only effect of the MTX's `MSVDX_INTERRUPT_STATUS` store on Oak Trail.** Hypothesis: the
  store keeps other pending bits there too ([HW-MSVDX-H003](../re/register.md#hw-msvdx-h003)).

    The one Q550/C host read after a reply store showed bit 14 with fault and decoder bits set,
    which fits but does not decide it: those bits may have risen after the store. A Q550/C host read
    after a CMD_FAILED whose status shows a bit that cannot rise again with the MTX parked (bit 26,
    as on the Dell) decides it: still set means set-only.

    A store of the whole word would drop a bit pending at a reply: a dropped event ends its wait in
    a timeout panic, and the firmware would not see a dropped error bit.

## Loading

The module carries the decoding image, generated into
`poulsback_msvdx_fw_image.h` as two word arrays and the address of the data. The first load,
resume and recovery write them from there; module data gets no hash check. The
[information ioctl](../internals/video/va-driver.md#hardware-decode-path) reports the
firmware's codec mask.

The image checker keeps the text and the data inside their windows. Before the upload the loader
checks that they fit the RAM of the chip's MTX and names both sizes if they do not. The size comes
from `0x06F0`. On Cedarview it is that of all banks (bits 11:8) but the last, each 4 << bits 19:16
bytes, and the last one's, 4 << bits 27:24: 69,632 bytes for the `0x0A0C0504` of the boards seen.
One of them has kept words at both ends of every 4 KiB of that size, and there both regions are the
same RAM; the image fits, as its text ends below its data. For the older chips only the size of a
bank is used, 4096 bytes on every board seen, and a region has eight: their other two fields are not
recorded, and a stricter check must not refuse a chip that works. The loader reads back the uploaded
image, starts the MTX at the code base and waits up to 100 ms for the signature. On Cedarview the
image starts, and short clips have been decoded with it ([which](../using/limits.md#cedar-trail)). All
four MMU directory bases are bound and invalidated before the upload; the firmware never writes them
([S1](#failures-and-safety)).

## Developer workflow

1. Edit a source in `kernel/video/fw/` (syntax: [assembly
   reference](video-firmware-isa.md)). Keep one layer per file, name every
   constant, and put a new register into `poulsback_msvdx_regs.h` first.
2. This command assembles and checks both Poulsback images and updates
   `kernel/video/fw/manifest.json` and `kernel/video/poulsback_msvdx_fw_image.h` with the decoding
   image selected:

    ```sh
    python3 -I -B tools/check-msvdx-fw.py --write
    ```

    Use `--map FILE` to write the built-in image's symbol table and instruction listing for matching
    a logged PC to its source.

3. This command (part of `make check`) rebuilds and compares:

    ```sh
    make check-msvdx-fw
    ```

    It covers:

    - every instruction decodes and re-encodes to the same units;
    - the canonical text assembles back;
    - the windows;
    - rule S1 (stores, the interrupt store's one site and its value, core-register writes);
    - the digests and the header.

    `tests/unit/test_mtx_assemble.py` and `tests/unit/test_check_msvdx_fw.py` test the assembler and
    the check; `tests/unit/test_msvdx_fw_image.py` runs the image on a model of the MTX.

4. A new register store into a forbidden block is a safety change: extend the
   named list in `tools/check-msvdx-fw.py` and this page in the same change, with
   the hardware reason.
5. A change to the image programs the hardware: it follows the procedure for
   hardware-programming changes in [AGENTS](../../AGENTS.md#boundaries) before it
   runs on a device.

### Debugging a timeout or firmware panic

The kernel log and the `poulsback_video` debugfs file carry the PC samples and wait-site
ids that lead to the firmware routine and source line:

- **Job timeout (`pc=` triple).** On a timeout the driver samples the MTX PC
  three times, 20 µs apart:

    ```text
    MSVDX job timeout: irq=0x... ... pc=<first>/<second>/<third> ... fence=0x... codec=...
    MSVDX job timeout state: hie=0x... ctl=0x... ctrl0=0x... bank=0x... dir=.../.../.../... rendec=.../... vdc ier=0x... iir=0x... imr=0x... h=.../.../...
    ```

    The second line gives the host interrupt enable, `MSVDX_CONTROL`, the MMU's control, bank index
    and four directory bases, both RENDEC bases, the display controller's
    `INT_ENABLE`/`INT_IDENTITY`/`INT_MASK` (bit 19 is the MSVDX route; `0xffffffff` when an Oak
    Trail island is off) and the three to-host words at the read pointer (an unread reply: header,
    fence or panic word, status).

    The fence and the codec at the end of the first line name the picture, also one that waits for
    its resubmit. The lines of an MMU fault and of a HOLD end the same way. A HOLD with no
    picture on the unit says `codec=none`: while the next one is prepared, in the reload before it,
    or after the last one has ended.

    MSVDX status pending with the route enabled and unmasked but bit 19 clear in `INT_IDENTITY`
    points to a lost edge rather than a stuck job.

    Generate the symbol map for the matching tree. Set `map` to the output path.

    ```sh
    python3 -I -B tools/check-msvdx-fw.py --map "$map"
    ```

    Decode a window around any sampled PC directly from `kernel/video/poulsback_msvdx_fw_image.h`.
    Set `pc` to one of the sampled addresses.

    ```sh
    python3 -I -B tools/mtx_decode.py kernel/video/poulsback_msvdx_fw_image.h \
        --map "$map" --around "${pc}:3"
    ```

    Omit `:3` for the default eight instructions on either side. The output
    names the enclosing routine, branch targets and the corresponding source
    line in `kernel/video/fw/`.

- **Failed picture (`MSVDX CMD_FAILED`).** After the message count and the rings, the line gives
  the unit after the state check, which has switched every clock on: `clk` (the clocks, `0x7f`
  with all on), `mmu` (the MMU's status), `mreq` (memory requests in flight) and `en` (the MTX's
  enable word). `0xffffffff` is a word that was not read, or a unit that no longer answers;
  nothing is read behind the first one. Further messages of a picture that ended in CMD_FAILED may
  fail, too, and are no new fault. Each interrupt says them in one line, with their number and the
  bits of all their statuses in `irq`:

    ```text
    MSVDX CMD_FAILED fence=0x... irq=0x..., 8 more of this picture
    ```

- **Firmware panic (`wait site=N`).** When a bounded hardware wait expires
  (`reason=7`, `MSVDX_PANIC_REASON_TIMEOUT`), `video_log_panic` prints the
  waited register offset and site ID:

    ```text
    MSVDX firmware panic reason=7 info=0x001608 status=0x... (wait reg=0x608 site=1 slice_state=0x... prev_pending=...)
    ```

    Look up `site=N` in the [table above](#slice-engine) and search
    `kernel/video/fw/*.s` for its `WAIT_SITE_*` name (`macros.s`). Macros shared by
    several waits (`SPACE_WAIT`, `POLL_BIT`, `TOKEN_FLUSH`) reuse one site ID
    each; `reg=0x...` then says which register timed out.

## How we know this

[MTX transport and lifetime](../re/register.md#hw-msvdx-001),
[panic custody and reload](../re/register.md#hw-msvdx-003),
[MTX timing](../re/register.md#hw-msvdx-007),
[interrupt-status store](../re/register.md#hw-msvdx-008) and
[decoder sequences](../re/register.md#hw-msvdx-011).
