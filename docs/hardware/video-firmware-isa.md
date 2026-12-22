# MTX assembly

The [MSVDX firmware](video-firmware.md) is written in META MiniM assembly in
`kernel/video/fw/` and assembled by `tools/mtx_assemble.py`. This page owns the
syntax, the directives, the register names and the supported instruction subset.
The encoding table cites Imagination's Meta HTP GP instruction set manual
(revision 2.1.235, section 3; see [public documents](../reference/public-documents.md#instruction-sets-and-toolchains)).
The manual does not state the framing of the instruction stream. It was established by analysing
Intel's MSVDX image, which also settled some encodings
([vendor MSVDX firmware](../re/sources.md#vendor-msvdx-firmware)).
[Publication rules](../re/publication.md)

## Tools

| Tool | What it does |
| --- | --- |
| `tools/mtx_assemble.py` | Turns MiniM mnemonics into text and data bytes, and writes a map with every symbol and the instruction listing |
| `tools/mtx_decode.py` | Lists an image in the canonical syntax |
| `tools/check-msvdx-fw.py` | Builds both image variants and checks them ([workflow](video-firmware.md#developer-workflow)) |

Assemble a source (`--map` is optional, `-D NAME=VALUE` defines a symbol):

```sh
python3 -I -B tools/mtx_assemble.py SRC.s --text T.bin --data D.bin --map M.txt
```

List the built-in image:

```sh
python3 -I -B tools/mtx_decode.py kernel/video/poulsback_msvdx_fw_image.h
```

### Decoder options and output

| Option | Effect |
| --- | --- |
| `--map M.txt` | Adds function and label headers, names branch and call targets (`; -> <label>`), and appends source file/line annotations from the map's listing |
| `--around ADDR[:N]` | Prints only `N` instructions before and after `ADDR` (default 8), marking `ADDR` with `>` |
| `--stats` | Prints coverage only (instruction count, known/unknown units, and per-form counts); not together with `--around` |
| `--base ADDR` | Sets the execution address of the first unit (default `0x80900000`) |

A raw text file or a container works like the header.

Each listing line shows the 8-digit hex execution address, the one or two little-endian 16-bit units
in hex, and the canonical instruction text. Units that do not frame or are outside `FORMS` print
explicitly as `?? 0x....  ; <reason>`.

The exit status is 0 when everything decoded, 1 when unknown units are present and 2 on bad input.

`tools/mtx_decode.py` also owns the single encoding/decoding table (`FORMS`), the register tables,
framing (`frame` and `frame_tolerant`) and canonical formatting (`format_insn`). The assembler and
firmware check both import them.

### What the check shows

`tools/check-msvdx-fw.py` decodes every instruction of the assembled image, re-encodes the fields and
assembles the canonical text back to the same units.

One table drives both directions and an ambiguous match is refused, so a pass shows that no bit
is lost and that the whole image lies inside the supported subset. It does not show that
the table is right: the hand-derived bit vectors in `tests/unit/test_mtx_assemble.py`
check that.

GNU binutils' `metag` tools cover the 32-bit META core encoding.
The project's tools implement the MiniM subset used by the built-in firmware.

### Adding a form

- Derive the bit pattern and field widths from the Meta HTP GP
  manual (rev 2.1.235).
- Add hand-checked encoding vectors to `VECTORS` in
  `tests/unit/test_mtx_assemble.py` derived independently of `FORMS`.
- Add the `Form` entry to `FORMS` in `tools/mtx_decode.py` with an unambiguous bit pattern.
- Document the form in [Supported forms](#supported-forms) below.
- Run these commands:

    ```sh
    python3 -I -B -m unittest discover -s tests/unit -p 'test_mtx_*.py'
    ```

    ```sh
    python3 -I -B tools/check-msvdx-fw.py
    ```

    ```sh
    python3 -I -B tools/check-project.py check
    ```

## Instruction stream

- Text is a stream of little-endian 16-bit units.
- The [project decoder](../../tools/mtx_decode.py) reads a short instruction as
  one unit. For an extended or long instruction it checks and consumes the second
  unit before advancing to the next instruction.
- **Addresses**: text starts at `0x80900000`; a unit at text byte offset `o`
  executes at `0x80900000 + 2·o`, so one unit is 4 address steps. Text labels have
  these execution addresses; data labels have data RAM addresses.
- **Branch displacements** count 16-bit units from the branch's own first unit.
- The text is padded with a `NOP` unit to whole 32-bit words for the loader.
  B and CALLR displacements range from −2^18 through 2^18−1 units.

## Syntax

One statement per line; `;` starts a comment. `name:` defines a label, optionally
followed by a statement. A label starting with `.L` is local to the nearest
preceding label, so each routine may have its own `.Lloop`. Mnemonics and register
names are case-insensitive.

Expressions use integers (decimal or `0x`), symbols, C operators
(`+ - * / % << >> & | ^ ~`, comparisons, `&&`, `||`, `!`), `HI(x)` (bits 31:16)
and `LO(x)` (bits 15:0), `UINT32_C(x)` (the value, for the C headers'
constants), and the one-argument macros imported by `.cdefs`.

| Directive | Meaning |
| --- | --- |
| `.text`, `.data` | Select the section |
| `.data_base EXPR` | Data RAM address of the data section (once, before any data) |
| `.equ NAME, EXPR` | A constant; evaluated on first use, may name labels |
| `.reg ALIAS, REGISTER` | A register role name (`.reg REGS, A1LbP`) |
| `.include "file"` | Include a file (relative to the including file, once) |
| `.cdefs "header.h"` | Import a C header's `#define NAME EXPR` constants and `#define NAME(arg) EXPR` macros; other lines are skipped |
| `.macro NAME p1, p2` … `.endm` | A macro; `\p1` is replaced by the argument, `\@` by a number unique to the expansion |
| `.if EXPR` / `.else` / `.endif` | Conditional assembly on constants known at that line |
| `.assert EXPR, "text"` | Fails the build when `EXPR` is 0 (checked after layout, so labels may appear) |
| `.error "text"` | Fails the build |
| `.word EXPR, …` | Data words (`.data` only, word aligned) |
| `.space N` | `N` zero bytes, a word multiple (`.data` only) |
| `.align N` | Pad to a multiple of `N` (zeros in data, `NOP` units in text) |

`-D NAME=VALUE` on the command line defines a constant; `tools/check-msvdx-fw.py`
uses it for `RENDER_STUB_REPLY`.

## Registers

| Unit | Register field 0..7 |
| --- | --- |
| D0 | `D0Re0`, `D0Ar6`, `D0Ar4`, `D0Ar2`, `D0FrT`, `D0.5`, `D0.6`, `D0.7` |
| D1 | `D1Re0`, `D1Ar5`, `D1Ar3`, `D1Ar1`, `D1RtP`, `D1.5`, `D1.6`, `D1.7` |
| A0 | `A0StP`, `A0FrP`, `A0.2`, `A0.3` |
| A1 | `A1GbP`, `A1LbP`, `A1.2`, `A1.3` |

`Dn.k` and `An.k` name any register by number. Units are coded as `D0`/`D1` and
`A0`/`A1` in one-bit unit fields, and as `A1 = 0`, `D0 = 1`, `D1 = 2`, `A0 = 3` in
two-bit base-unit fields. The firmware's register roles are in
[the memory map](video-firmware.md#memory-map).

## Supported forms

`Dd`, `Ds`, `Dt` are data registers of one unit; `Ad` an address register; `Ux`
any register; `#imm` an unsigned immediate; `target` a text label or address. The
assembler picks the shortest form whose fields hold the value; a value not known
yet (a forward label) takes the 16-bit form.

| Syntax | Forms | Meaning |
| --- | --- | --- |
| `MOV Dd, #imm` | short (0..31), extended (0..0xffff) | `Dd = imm` |
| `MOVT Dd, #imm`, `MOVT Ad, #imm` | extended | `d = imm << 16` |
| `ADD Dd, Dd, #imm`, `SUB …`, `AND …`, `OR …` | short (0..31), extended (0..0xffff) | `Dd = Dd op imm` (immediate zero-extended) |
| `ADD Dd, Ds, Dt`, `SUB Dd, Ds, Dt` | short | `Dd = Ds op Dt` |
| `MOV Dd, Ds` | short | `Dd = Ds` |
| `LSL Dd, Dd, #n`, `LSR Dd, Dd, #n` | short (0..31) | logical shifts |
| `MOV Ad, #imm`, `ADD Ad, Ad, #imm`, `SUB Ad, Ad, #imm` | extended | address unit constants |
| `CMP Ds, #imm`, `TST Ds, #imm` | short (0..31), extended (0..0xffff) | flags from `Ds − imm` or `Ds & imm` |
| `CMP Ds, Dt` | short | flags from `Ds − Dt` |
| `B target`, `Bcc target` | extended (signed 19-bit displacement) | branch; `cc` below |
| `CALLR Ux, target` | extended (signed 19-bit displacement) | `Ux` = the next instruction's address, then branch |
| `MOV PC, Ux` | short | jump to `Ux` (`MOV PC, D1RtP` returns) |
| `GETD Ux, [Ub+#off]`, `SETD [Ub+#off], Ux` | long | 32-bit load and store; `Ub` is register 0 or 1 of its unit (`D0Re0`, `D0Ar6`, `D1Re0`, `D1Ar5`, `A0StP`, `A0FrP`, `A1GbP`, `A1LbP`); `off` a word multiple in −0x2000..+0x1ffc; `[Ub]` = offset 0, `[Ub-#n]` a negative offset |
| `CPWL D0FrT, D1Ar5`, `CPRL D0Ar6, D1Ar3` | long | co-processor 0 port: a 64-bit write of the pair, a 64-bit read of the read port into the pair; the project assembler accepts these register pairs. The firmware checker permits one site of each in the interpreter's SR_SETUP path |
| `NOP` | short | no operation |
| `RTH` | short | toggle the interrupt level flag (the PC does not move) |
| `MOV Ux, Cy`, `MOV Cx, Uy` | extended | move between a data or address register and a core register: `TXENABLE`, `TXMODE`, `TXSTATUS`, `TXRPT` (control, `CT.0..3`) or `TXSTAT`, `TXMASK`, `TXSTATI`, `TXMASKI`, `TXPOLL`, `TXPOLLI` (trigger, `TR.0..7`); a read of `TXSTAT`/`TXSTATI` waits for an enabled trigger |

Conditions (`cc`): `EQ`/`Z`, `NE`/`NZ`, `CS`/`LO` (unsigned lower), `CC`/`HS`
(unsigned higher or same), `MI`/`N`, `PL`/`NC`, `VS`, `VC`, `HI`, `LS`, `GE`, `LT`,
`GT`, `LE`, `NV`; `B` alone is always. Only `CMP` and `TST` set the flags in this
subset; the carry flag is set when the comparison borrows.

The core-register move carries 4-bit unit codes in its prefix (`CT` 0, `D0` 1,
`D1` 2, `A0` 3, `A1` 4, `TR` 7) with the high three register bits of each side;
the main unit holds the low two. One side must be a core register.

Everything else is refused with "not a supported instruction form": other access
widths, moves between data and address units, untied or mixed-unit operands, sign-extended or
high-half immediates outside `MOVT`, address-unit arithmetic between registers,
multiplies, conditional execution, traps, interrupt returns, cache
instructions, coprocessor forms beyond the two listed, and short or
extended memory forms. A form joins the
table when firmware code needs it, with its hand-checked vectors in
`tests/unit/test_mtx_assemble.py`.

## Errors

The assembler stops at the first error and names the file and line (with the
macro expansion): an unsupported form, an immediate, memory offset or branch
displacement out of range, a memory offset that is not a word multiple, a branch
to an address that is not an instruction, an undefined or twice-defined symbol,
an instruction outside `.text`, data before `.data_base`, a failed `.assert`, and
unbalanced `.if` or `.macro`.

## How we know this

[MTX instruction framing](../re/register.md#hw-msvdx-002) and
[the built-in image's host contract](../re/register.md#hw-msvdx-001).
