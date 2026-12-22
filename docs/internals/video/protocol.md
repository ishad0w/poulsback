# MSVDX host protocol

This document specifies the CPU interfaces in [msvdx_proto.h](../../../src/video/msvdx_proto.h).
They validate and prepare bytes;
they do not allocate device memory, access registers or execute firmware.

[Video](va-driver.md) owns transport, ownership and device-integration boundaries.

Multi-byte input fields are little-endian. Byte spans may be unaligned.

The envelope codec and ring planner validate before replacing an output. A refusal
leaves the caller's output unchanged. The stamp helper patches a previously validated
render array in place. Checks run in the order described below, so the first failing
condition selects the status. The [reference vectors](../../../tests/vectors/msvdx-video/README.md)
pin exact results, including refusal precedence.

## Envelope layouts

Byte 0 is the total envelope length in bytes, and byte 1 is its ID.
The message codec recognizes the layouts below.

| ID | Direction | Bytes | Fields after the two-byte header, by byte offset |
| --- | --- | ---: | --- |
| `0x81` render | host → MTX | 32 | 2: u16 buffer-size fields; 4: u32 PTD; 8: u32 LLDMA address; 12: u32 context; 16: u32 fence; 20: u32 operating mode; 24: u16 first macroblock; 26: u16 last macroblock; 28: u32 flags |
| `0xc0` completed | MTX → host | 12 | 2: uninterpreted u16 header; 4: u32 fence; 8: u32 flags |
| `0xc2` deblock required | MTX → host | 8 | 2: uninterpreted u16 header; 4: u32 context |
| `0xc5` failed | MTX → host | 12 | 2: u16 flags; 4: u32 fence; 8: u32 interrupt status |
| `0xc7` panic | MTX → host | 12 | 2: u16 header; 4: u32 panic detail; 8: u32 interrupt status |

The render halfword at byte 2 has a low 12-bit `buffer_size` and preserved
bits 15:12, `buffer_size_high`, kept in place rather than shifted. The codec
does not infer a storage allocation or hardware size unit from this field.

Operating mode, addresses, context and flags are serialized values, not proof
that a device may use them. PTD bit 0 denotes an MMU-invalidate request, which the built-in
firmware ignores: the host binds the directory and invalidates before it feeds a job.
Page-directory ownership and physical-address validity belong to the provider.

The built-in firmware's `HW_PANIC` word at byte 4 carries the reason and associated
information. Only completion and command-failure replies use that word as a fence.
See [dispatch and replies](../../hardware/video-firmware.md#dispatch-and-replies).

### Encoding and decoding

`msvdx_message_encode` checks pointers and direction, known ID, matching message
direction, output capacity, then the render size fields. A low-size value with
bits above bit 11, or a high-size value with any low 12 bits, is a range error.
Success writes exactly the envelope size and leaves subsequent bytes untouched.
The output may overlap the message record.

`msvdx_message_decode` checks pointers/direction, a minimum two-byte input,
known ID, matching direction, then exact length and the size byte. It accepts
exactly one whole envelope. Success replaces the complete message record;
input may overlap it. It separates the render size halfword into its low and
high fields and preserves the uninterpreted reply header.

The codec statuses distinguish argument, length, unsupported ID, wrong direction
and range errors. Unknown IDs, including ring padding ID 0, are unsupported
by the envelope codec.

## Patching

`msvdx_proto_stamp_renders` patches the validator's output, a count of whole render
envelopes back to back: every render gets the supplied PTD at byte 4 and the same
fence at byte 16. `invalidate_first` ORs bit 0 into the first render's PTD; the
others receive the PTD exactly as supplied, including any bit 0 already set. No
other bytes change. This transaction does not prove that the firmware accepts the
batch or that its fence represents final use.

## Host-ring plan

`msvdx_ring_plan_words` plans an insertion of one word-aligned 4–32 byte envelope. Both Poulsbo and
Lincroft use firmware-reported ring sizes ([ring
geometry](../../hardware/video-firmware.md#contract-with-the-host)). Indices count 32-bit words.
Equal read/write indices mean empty; one word is reserved so full cannot look empty.

The planner checks pointers and ring size (2–256 words), index bounds, and
the envelope framing (length, matching size byte and nonzero ID). The
message codec and the caller's admission rules check the payload. With ring
size `n`, an envelope of `k` words, read index `r` and write index `w`, it
computes:

- padding: `n - w` when `w + k > n`, otherwise zero;
- words needed: padding plus `k`;
- free words: `(r + n - w - 1) % n`;
- final write index: `(w + words needed) % n`.

Insufficient space is `MSVDX_RING_FULL`. A successful plan contains the input
indices, final index, padding count and at most 15 host-order words. Padding
begins with a word whose low byte is its byte size and whose ID is zero; its
remaining words are zero. The little-endian packet words follow, and unused
plan words are zero.

Packet and plan may overlap.

The plan changes neither ring storage nor indices. It describes padding and
packet publication under one final index update. Index, malformed-packet and full-ring
refusals leave the plan unchanged.

## Picture and owner contract

A picture supplies compressed input and structured codec state, including the
references it may read. Keep bitstream spans, picture and slice parameters,
commands, output planes and every reference associated with the submitted
picture. Codec capability belongs to the active firmware and the profile admitted
by the [VA and kernel paths](va-driver.md#hardware-decode-path).

A submitted ring
entry, a successful reply, CPU visibility and the display's last use are distinct
observations. A picture used by both another decode and presentation has both
owners until their release conditions are met.

### Codec-state descriptors

The host validates the SAVE and RESTORE forms before copying them into its private command
buffer. The memory-side address is rewritten to the kernel codec-state page for the submitting
DRM file and context.

A SAVE descriptor uses direction 1 and writes that page. RESTORE uses direction 0 and reads
it. H.264 and VC-1 use the MTX core DMA port. The MPEG-4 VEC RAM state keeps its
window-relative offset on the memory side.

The validator requires one link per state descriptor and bounds both endpoints.

These fields and directions describe the
[open validator](../../../src/video/msvdx_validate.c) and
[command-table evidence](../../re/findings/msvdx-command-registers.md). The
[kernel storage and custody rules](va-driver.md#command-and-codec-state-storage) own mapping
and release of the state page.

## Firmware and ring identities

The four-word container format used by the open PSB loader declares the version, MTX
text and data lengths in u32 words, and the MTX data destination in bytes. Apply the
container contract to the matched loader and image. Poulsback's built-in firmware has
its own profile and [loading contract](../../hardware/video-firmware.md#loading).

On the wire, a render uses the declared envelope span. Trailing storage does not extend it.
The word-indexed ring keeps a free slot and publishes the new index after its payload and
any padding.

The host matches completion and failed-command fences to the active picture. Intermediate
completion replies can request the next render burst. The final reply and programmed-state
check take the hardware [completion path](va-driver.md#completion-recovery-and-hold).
A panic carries a reason instead and is classified by the
[decoder recovery rules](va-driver.md#completion-recovery-and-hold).

[Comparison profiles](../../re/sources.md#psb-source-and-runtime-profiles).

The hardware reader uses `msvdx_proto_classify_reply` alongside the strict envelope
codec described above. It also recognizes framed test replies, ACK and UNSUPPORTED.
Those replies and malformed replies enter HOLD in the hardware service.

An incomplete, plausibly framed reply leaves the read index in place. A deblock request
causes a RENDEC read and never completes a picture.

While a picture is active, CMD_FAILED with a mismatched fence enters HOLD. A mismatched
COMPLETED leaves the picture active.

## NV12 surface bounds

Validate luma and interleaved chroma separately. Each has its own byte offset and
pitch, active bytes per row and row count. For nonempty planes, the last active
byte is `offset + (rows - 1) * pitch + row_bytes - 1`. Use checked arithmetic
and compare the exclusive end against the backing extent. Include padding when
hardware can access it and check guards separately from active image samples.

For even-sized images, luma occupies the full width and height. U and V occupy
half the width and half the height and are interleaved at adjacent byte addresses:

```text
Y[y,x] = storage[y_offset  + y*y_pitch  + x]
U[y,x] = storage[uv_offset + y*uv_pitch + 2*x]
V[y,x] = storage[uv_offset + y*uv_pitch + 2*x + 1]
```

For CPU copies between VA images and surfaces (`vaPutImage` and `vaGetImage`), an odd
start or size rounds the chroma span out to the touched rows and CbCr pairs. If source
and destination parity differ on an axis, use the shorter span from their respective
rounded-down starts. The luma rectangle remains the requested rectangle. This is the
CPU copy rule in [the VA surface transfer](../../../src/va/va_surface.c).

An output stays under custody when publication becomes possible. A decode error
or possible partial write keeps the output outside normal reuse unless retirement
is known. Imported and displayed surfaces have further readers. Validate each
plane for the surface source and layout actually carried by the descriptor.

[Video ownership and errors](va-driver.md#ownership-and-error-handling)

## Verification

Run the CPU suites without firmware or a device:

```sh
python3 -I -B tools/build-userspace.py --build-target host \
  --component msvdx-proto
```

The tests read the versioned reference vectors and independently check bounds,
aliasing and unchanged outputs on refusal.

[Vector grammar](../../../tests/vectors/msvdx-video/README.md#line-grammar)
defines their text format. A CPU pass establishes these contracts,
not firmware compatibility, GPU address validity, physical completion or decode quality.
