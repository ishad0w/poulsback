# SGX microkernel assembly

The [resident microkernel](microkernel.md) is written as SGX535 rev 121 USSE and
PDS mnemonics in `kernel/engine/mk/` and assembled by the project's own tools.
This page owns their syntax, the supported instruction subset and the Event data
master facts the microkernel (MK) depends on. The instruction fields and their
limits are in [USSE instruction contracts](../re/findings/usse-instruction-contracts.md);
register and event meanings shared with the host engine are in the
[hardware reference](../re/register.md).

## Tools

| Tool | What it does |
| --- | --- |
| `tools/usse535_assemble.py` | Turns USSE mnemonics into little-endian instruction pairs |
| `tools/usse535_decode.py` | Prints the canonical listing. It decodes more than the assembler takes back: only the subset below reassembles |
| `tools/pds535_assemble.py` | Writes a PDS program's data words, then its code words |
| `tools/pds535_decode.py` | Decoder and route model, imported by the assembler and `tools/check-mk.py` (no command line) |

Assemble a USSE source (`--base N` is the first instruction index):

```sh
python3 -I -B tools/usse535_assemble.py task.use task.bin
```

List a USSE binary (it takes `--base N` too; `--stats` prints only coverage statistics):

```sh
python3 -I -B tools/usse535_decode.py task.bin
```

Assemble a PDS source:

```sh
python3 -I -B tools/pds535_assemble.py prog.pds prog.bin
```

`tools/check-mk.py` fills the placeholders the sources leave open (`{target}`,
`{secondary_pds}`, `{primary2_pds}`, `{secondary_input}`) and builds the resident
pages ([workflow](microkernel.md#developer-workflow)).

`tests/unit/test_usse535_roundtrip.py` compares both USSE tools with the compiler's
encoder; a decoded line in the subset below assembles back to the same words.

## USSE syntax

One instruction per line: `[predicate] op[.modifier…] operands`. Commas outside brackets separate
the operands.

| Element | Syntax |
| --- | --- |
| Comment | `;` to the end of the line |
| Label | `name:` |
| Number | decimal or `0x` hexadecimal |
| Predicate | `p0`–`p3`, `!p0`, `!p1`, `pn`; `imae` and `ima16` take `p0`, `p1` and `!p0` only; `ldr`, `str`, `idf`, `wdf`, `emitpds`, `lock`, `release`, `smlsi`, `wop`, `nop` and `fmad` take none |

Neither assembler accepts raw instruction words. It reports unsupported input with the line number.

### USSE operands

| Operand | Meaning |
| --- | --- |
| `rN` | temporary |
| `paN` | primary attribute |
| `saN` | secondary attribute |
| `oN` | output |
| `iN` | internal register |
| `cN`, `gN` | special register |
| `#n` | 7-bit immediate source |
| `r[idxl+n]` | indexed operand |

### USSE instructions

| Syntax | Meaning |
| --- | --- |
| `limm rN, #imm32` | load a 32-bit immediate |
| `mov.wm1 rN, src` | move with a one-lane write mask |
| `and`, `or`, `xor`, `shl`, `shr`, `rol`, `asr` | bitwise; an immediate must be a rotated unsigned 16-bit value |
| `imae.u d, a.lo, b.lo, c, u32` | `d = a × b + c` |
| `ima16` | multiply-add |
| `op.t<cond> [dest,] pN, a, b` | [test](#tests) |
| `br label` | branch by a signed relative displacement |
| `ba #n` | branch to an absolute destination |
| `lapc`, `setl src`, `savl dest` | link-register instructions the assembler accepts; the resident uses none |
| `ldad`, `stad` | absolute [load and store](#loads-and-stores) |
| `ldr rD, #index, drcN` or `ldr rD, rI, drcN` | [register](#register-access) read |
| `str #index, src` or `str rI, src` | [register](#register-access) write |
| `idf drc0, st` | issue a data fence on the store path |
| `wdf drcN` | wait for a [dependency counter](#fences-and-dependency-counters) |
| `emitpds.tasks.taske incp=0, s0, s1, s2, sb=…` | start a PDS program ([PDS emit](#pds-emit-emitpds)) |
| `lock`, `release` | take and release the hardware [mutex](#mutex) |
| `smlsi`, `wop` | accepted by the assembler |
| `nop` | with `.end` (end of task), `.syncs` or `.nosched` |
| `fmad.wm0 r0, r0, r0, r0` | padding; the only accepted form |

### Branches

- `br` and `ba` count in instruction units with a 12-bit field.
- The assembler rejects a program that crosses its 4096-instruction window. The resident image has
  separate [mapped bounds](microkernel.md#memory-map).
- `.syncend` requires an even destination.

### Tests

`op.t<cond> [dest,] pN, a, b` writes a predicate. Without a destination only the predicate is
written.

| Part | Values |
| --- | --- |
| `op` | `and`, `or`, `xor`, `shl`, `shr`, `rol`, `asr`, `iaddu32`, `isub16`, `isubu16` |
| `cond` | `zero`, `nz`, `neg`, `pos`, `eq`, `ne`, `lt`, `le`, `gt`, `ge`, `t` |

### Loads and stores

The resident uses absolute loads and stores, with address mode `a` and size `d`, `w` or `b`:

```text
ldad.bpcache r3, [r2, #0], drc0
stad.bpcache [r2, #0], r3
```

Offsets count dwords. Loads name a dependency counter (`drc0`, `drc1`).

| Modifier | Meaning |
| --- | --- |
| `bpcache` | bypass the data cache |
| `fcfill` | force a line fill; not with `bpcache` |
| `preinc`, `postinc` | advance the base register before or after the access |
| `fetchN` | N consecutive words into N consecutive registers |
| `rptN` | repeat |

With `postinc` the access starts at the base and then advances the base register past what it read.
Without `preinc` or `postinc`, a `fetch4` load starts one dword past the computed address, so point
the address one dword before the data
([indexed uniforms](../internals/compiler/vertex.md#indexed-f32-uniforms)). Other `fetchN` counts
are not checked in this form, and the resident uses none. A load without `fetchN` reads the
addressed word itself.

The packet loop and the 2D bursts walk their payload this way:

| Example | The base advances by |
| --- | --- |
| `postinc.fetch4 [rB, #0]` | four words |
| `postinc [rB, #1]` | one word |

### Register access

`ldr` and `str` take the index as an immediate or from a register that holds it. The index is a
14-bit dword index. The optional byte annotation `#662[0x0a58]` must equal 4 × index.

### Fences and dependency counters

The resident protocol uses the pair `idf` and `wdf` before publishing a completion or notifying the
host ([memory ordering](microkernel.md#memory-ordering)).

| Instruction | Width of the counter field |
| --- | --- |
| `ld` | one bit (word 1 bit 0) |
| `smp`, `wdf`, `idf`, `ldr` | two bits (word 1 bits 1:0) |

The assembler accepts `drc0` and `drc1` only: the USE has two counters
([HW-SHADER-H002](../re/register.md#hw-shader-h002); from the study of vendor material,
not measured on a device). The product emits only `drc0`. The compiler's encoder cases with `drc2`
and `drc3` check the two-bit field's encoding, not further counters.

## PDS syntax

```text
.datawords 12                  ; optional data segment size: a multiple of 4, at most 96
.data ds0[0] = 0xe0400000      ; initial value of data-store word 0 in bank 0
movs doutd, ds0[0], ds0[1], ds0[0], ds0[0]
```

### Data store

| Slots | Use |
| --- | --- |
| `ds0[0]`–`ds0[47]`, `ds1[0]`–`ds1[47]` | constants set by `.data` |
| from `ds0[48]` and `ds1[48]` | writable temporaries |

Memory interleaves the two banks in rows of 8 words. The image holds the data words, then the code
words.

| Slot | Data word |
| --- | --- |
| `ds0[n]` | `(n >> 3) × 16 + (n & 7)` |
| `ds1[n]` | `(n >> 3) × 16 + (n & 7) + 8` |

### PDS instructions

A condition may stand before an instruction: `p0`–`p2`, `if0`, `if1`, `aluz`, `alun`.

| Syntax | Meaning |
| --- | --- |
| `movs dest, l0, l1, l2, l3` | write four lanes to an [output port](#output-ports) |
| `movsa` | only to `doutd`: adds lane 3 to lane 0 |
| `mov32 dest, src` | copy into a temporary |
| `add`, `sub`, `adc`, `sbc`, `mul` | arithmetic on two sources; `mul` takes halves (`.l`, `.h`) |
| `or`, `and`, `xor`, `nor`, `nand` | logic on two sources |
| `abs`, `not`, `shl`, `shr` | one source from either bank; shifts take `#count` |
| `tstz pN, src` | set `pN` when the source is zero; either bank |
| `tstn pN, src` | set `pN` when bit 31 of the source is set; either bank |
| `bra label`, `call label` | branch and call; the label is an instruction index |
| `rtn`, `halt`, `nop` | return, stop, no operation |
| `alum.u`, `alum.s` | set the ALU mode |

With two sources, the first is bank 0 or an input register and the second is bank 1.

A `movs` lane is a data-store word or `ir0`, `ir1` or `tim` (`.h` for the high half). Each
instruction reads at most one pair per bank.

### Output ports

| Port | Use |
| --- | --- |
| `douta` | primary attributes |
| `doutd` | DMA into attributes; the MK's secondary program loads secondary attributes with it |
| `doutu` | issue a USE task |
| `douti`, `doutt`, `tim` | other destinations of `movs` |

### Checks on PDS programs

`tools/check-mk.py` runs each PDS program on the decoder's machine model and checks its output
ports:

| Program | Required output |
| --- | --- |
| primary | one `doutu` |
| secondary, IR0 = 0 | `doutd`, then `doutu` |
| secondary, IR0 not 0 | `doutu` alone |
| event | IR0 and IR1 to `pa0` and `pa1` (`douta` destinations 0 and `0x100`), then `doutu` |

The model covers `movs`/`movsa`, logic, `tstz`/`tstn`, `bra`, `halt` and `nop`.

## Event data master contract

### Task issue (`doutu`)

| Word | Bits | Field |
| --- | --- | --- |
| 0 | 3:0 | code base index: 15 + (offset >> 19) |
| 0 | 7:4 | offset bits 18:15 |
| 0 | 18:8 | offset bits 14:4 (16-byte units) |
| 0 | 21 | the task waits for its PDS program's own writes |
| 1 | 26 | per-instance |
| 1 | 31:27 | temporary count (`0xc4000000` = 24, `0x04000000` = 0) |
| 2 | 3:0 | the count's high bits |

The MK's tasks set bit 21: `0x0020000f | offset / 16 << 8`.

A task gets the temporaries it asks for, allocated in groups of 16. `resident-main.use` uses
`r0`–`r23`. To use a higher register, raise the count in `ds0[1]` of `event.pds` (the event task) and,
for the init tasks, of `launch.pds`. Above 31 the high bits go to `doutu` word 2 (`ds1[0]`).

### Attribute DMA (`doutd`)

| Word | Value |
| --- | --- |
| 0 | the source address |
| 1 | `0x01e0002f`: 16-word bursts, 3 lines, stride 16, so 48 words into `sa0`–`sa47` |

The source must be mapped for 192 bytes; the control page is.

### PDS emit (`emitpds`)

| Sideband | Bits or value | Field |
| --- | --- | --- |
| 0 | 31:30 | pipe (1 = pipe 0) |
| 0 | 27:23 | PDS data size in 16-byte units |
| 0 | 16:8 | attribute size in 16-byte units |
| 1 | all | the PDS program's address >> 4 |
| 2 | all | becomes the program's IR0 |
| 3 (`sb=`) | `0x800` | sequence dependency |
| 3 (`sb=`) | `0x400` | attribute persistence |
| 3 (`sb=`) | `0x40` | instance count 1 |
| 3 (`sb=`) | 3 | data master (event) |

The secondary is emitted with persistence (`0xc43`), so `sa0`–`sa47` stay loaded across tasks. A
power-down loses them and re-arm loads them again.

### Inputs

The event PDS gives each task IR0 and IR1, not `EVENT_STATUS`.

IR1 bit *k* is the event of `EVENT_PDS_ENABLE` bit 22 − *k*:

| Input bit | Event | Enable bit |
| --- | --- | --- |
| IR1 bit 4 | pixel end | 18 |
| IR1 bit 8 | host kick | 14 |
| IR1 bit 9 | TA finished | 13 |
| IR1 bit 22 | 3D memory free | 0 |
| IR0 bit 14 | 2D complete | 27 |

A host kick arrives with its enable bit clear.

### Registers before the first kick

| Register | Offset | Value |
| --- | --- | --- |
| `USE_CODE_BASE15` | `0xa48` | code address in 128-byte units, data master 3 in bits 26:25 |
| `EVENT_KICKER` | `0xac4` | a 16-byte-aligned address |
| `EVENT_OTHER_PDS_EXEC` | `0xa68` | the PDS program's full address, 16-byte aligned |
| `EVENT_OTHER_PDS_DATA` | `0xa6c` | its data size in 16-byte units (3 for 12 words) |
| `EVENT_OTHER_PDS_INFO` | `0xa70` | `0x3d01`: event data master, pipe 0, single-threaded, attribute size 1 |
| `PDS` control | `0xabc` | `0x4c`: bit 6 turns the PDS output timeout off |

`EVENT_KICK` (`0xac8`) is the only kick register on this core.

### Host interrupt and acknowledges

A task raises `SW_EVENT` by writing `0x4000` to `EVENT_STATUS` (`0x12c`).

It acknowledges the events it owns in `HOST_CLEAR` (`0x134`):

| Event | Value |
| --- | --- |
| Pixel end | `0x40000` |
| 3D memory free | `0x1` |
| 2D complete | `0x08000000` |
| TA finished | `0x2000` |

### Resident constraints

- The other USE data masters must be idle during a code-cache invalidate.
- The invalidate's store, readback and wait must lie within one 128-byte instruction-cache line;
  `tools/check-mk.py` requires it.
- No two branches share an instruction pair (16 bytes from an even index); `tools/check-mk.py`
  refuses it. Hypothesis: such a pair misbehaves. It is a precaution, as in the
  [fragment compiler](../internals/compiler/fragment.md#branch-padding-and-comparisons).
- The driver's `DMS_CTRL` sets 24 event task slots: with 32 or more, frames on Poulsbo page-faulted
  ([bootstrap](../../src/raster/sgx535_engine121.c)).

### Mutex

The core has one hardware mutex; taking it twice without a release stalls the task for good. The
resident MK takes no lock.

## How we know this

The instruction encodings were learned from programs captured on our boards and from the study of
vendor material. The forms the microkernel uses run on our devices.

[Code-bank and entry units](../re/register.md#use-banks-and-pds-addressing)
and [event data-master assembly](../re/register.md#hw-mk-001).
