# msvdx-video black-box vectors

Data only. Each vector records one call's inputs and the observable result of the
project's earlier implementation, since replaced: the status class and the output bytes
or fields. An implementation passes when it gives the same result for every line. The
rules behind the vectors are the local [video protocol contract](../../../docs/internals/video/protocol.md).

`MANIFEST.sha256` pins the versioned reference files. The CPU checks read these
files directly; neither checking nor consuming them requires a generator.

## Files

| File | Vectors | Operation |
| --- | ---: | --- |
| `message-size.txt` | 256 | envelope size for every ID |
| `message-encode.txt` | 727 | fields → envelope bytes |
| `message-decode.txt` | 1,013 | envelope bytes → fields |
| `stream-patch.txt` | 53 | write PTD and fence into whole render envelopes |
| `ring-grid.txt` | 10,000 | one render envelope at every read/write index pair |
| `ring-plan.txt` | 512 | complete ring plans and every ring refusal |
| `ring-sequence.txt` | 92 | chained submissions with the ring contents after each |
| **total** | **12,653** | |

## Line grammar

```text
line    := comment | directive | vector
comment := "#" text
directive := "@packet" SP bytes      (ring-grid.txt only: the envelope for later grid lines)
vector  := op { SP key "=" value } SP "=>" { SP key "=" value }
value   := integer | bytes | word-list | token
integer := decimal digits | "0x" hex digits
bytes   := "x:" { two lowercase hex digits }     (may be empty: "x:")
word-list := integer { "," integer }
```

Keys left of `=>` are inputs, keys right of it are results. The first result is
always `status=`. Integers are unsigned. Byte strings are in memory order; the
length of an input byte string is the length passed to the call.

Common input tokens:

- `dir=host` (host to MTX), `dir=mtx` (MTX to host), `dir=bad` (any other
  direction value).
- `null=<name>`: that pointer argument is absent; the byte string printed for it
  is not passed.

Status classes: `ok`, `argument`, `length`, `unsupported`, `direction`, `range`
(message operations), `index`, `packet`,
`full` (ring). A refused call writes nothing: output buffers and objects are
unchanged.

## Operations

`size id` → `bytes` (0 when the ID has no layout).

`encode id dir cap [null] <fields>` → `status [out]`. `cap` is the output
capacity. On success exactly `out` is written (its length is the envelope size);
bytes after it are untouched. Field keys by ID:

| ID | Fields |
| --- | --- |
| `0x81` render | `bsize` (low 12 bits of the halfword at byte 2), `bsize_hi` (bits 15:12 of it, kept in place), `ptd`, `lldma`, `ctx`, `fence`, `mode`, `mb_first`, `mb_last`, `flags` |
| `0xc0` completed | `hdr` (halfword at byte 2), `fence`, `flags` |
| `0xc2` deblock required | `hdr`, `ctx` |
| `0xc5` failed, `0xc7` panic | `flags16`, `fence`, `irq` |

`decode dir [null] in` → `status [id <fields>]`.

`patch ptd fence invalidate in` → `out`; `in` is whole render envelopes (the
validator's output), so there is no refusal.

`grid r w` (with the preceding `@packet`) → `status [pad count final]`.

`plan r w [null] in` → `status [pad count final words]`; `words` is always 15
values, unused ones 0.

`step seq n r w in` → `status [pad count final words] ring`. Within one `seq`, lines
are consecutive submissions. The ring starts as 100 words of `0xeeeeeeee`; on `ok`
the plan's first `count` words are stored from index `w`, wrapping at 100. `ring`
lists all 100 words (8 hex digits each, no prefix) after that step. The next step's
`r` and `w` are given explicitly.

## Provenance of inputs

Synthetic inputs come from fixed-seed generators. The only device inputs are the four
32-byte render messages of one EMGD 1.8 request, which decoded a constant-colour 64x64
MPEG-2 picture on our GMA 500 machine, recorded before and after its kernel module filled
in the page directory and fence fields. They hold addresses, a context number, fence
numbers, sizes and flags; no picture data and no bitstream is included.
