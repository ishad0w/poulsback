# Shader execution and sampling

This chapter describes how SGX535 moves data into and out of its shader
engine. It defines the address and data units that connect the stages
below, from vertex fetch to the pixel written in the render target.
Read it before changing code that encodes banks, PDS programs, texture
descriptors or pixel output words.

The stages are:

- The Programmable Data Sequencer ([PDS](../reference/glossary.md#other-terms))
  delivers vertex and fragment inputs and starts Unified Scalable Shader
  Engine ([USE](../reference/glossary.md#other-terms)) tasks.
- The texture unit reads textures.
- The pixel back end (PBE) writes image storage.

[Shader compiler](../internals/compiler/index.md) owns backend admission.
A letter in parentheses after a statement, such as (S), (B) or (H), names
its [evidence class](../re/methods.md#evidence-classes).

```mermaid
flowchart LR
    V[Vertex backing] --> VP[PDS vertex DMA]
    VP --> VU[USE vertex task]
    VU --> G[Geometry and varying outputs]
    G --> FP[PDS fragment inputs]
    FP --> FU[USE fragment task]
    T[Texture backing] --> FP
    T --> FU
    FU --> PBE[Pixel back end]
    PBE --> RT[Render target]
```

## Code banks and entry units

USE fetches shader code from banks. This section gives the bank
encoding, the banks the driver uses and how a PDS task entry names
code inside a bank.

### Bank encoding

- Each USE instruction is eight bytes.
- Bank register `0xa0c + 4*i` encodes a base in 128-byte units as
  `(base_va >> 7) | (DM << 25)`.
- A bank covers 512 KiB.

The driver programs six vertex/pixel pairs from `0x40000000`, with
banks `3 + 2*w` and `4 + 2*w` for `w=0..5`, and points the unused banks 0
to 2 at address 0, which is unmapped. The compiler admits
vertex DM 0 and pixel DM 1. Address projection does not reserve a bank
or establish upload visibility.

### Microkernel bank

The project bank helper admits event data master 3 only in bank 15.
The driver projects `0xe0000000` to `0x07c00000` there for its
resident microkernel.

The kernel allocates 16 pages for the resident program and its data
structures. USE occupies the first two code pages and PDS has a
separate code page. USE fetches across the 4096-byte boundary between the
two pages (observed on one Poulsbo machine).

The retail Windows reference uses its own policy to assign bank ranges
and data masters.
[Windows source profile](../re/sources.md#windows-retail-2030) and
[project bank projection](../../src/compiler/sgx535_use_code_bank.c)

### PDS task entry

The PDS task entry is bank-relative in 16-byte units:

| Bits | Field |
| --- | --- |
| 3:0 | bank index |
| 7:4 | high entry bits |
| 18:8 | low entry bits |

The constructor requires start, entry and final byte in the same
32-KiB code window. That window is distinct from the 512-KiB bank
and the 4096-byte MMU page.

The USE program counter holds a 12-bit instruction index, so one 32-KiB code window holds 4096
eight-byte instructions. The high entry bits select the window inside the 512-KiB bank; later phase
entries and every branch or phase target are addresses inside that same window.

A program with all its phases and branch targets therefore fits in one window: at most 4096
instructions.

Every program the driver links lies in one window from its first to its
last byte: the [bank projection](../../src/compiler/sgx535_use_code_bank.c)
refuses an extent whose last byte is in another window, and its
[unit test](../../tests/unit/test_sgx535_use_code_bank.c) covers a last byte
at a window's end and one past it. A program ends with its own last
instruction, so no fetch passes a window end; what the USE would fetch there
is never exercised ([HW-LINK-H001](../re/register.md#hw-link-h001)).

## PDS addresses and data

Registers and pointers take PDS and task addresses in different units.
Check both alignment and the referenced extent.

| Consumer | Address form |
| --- | --- |
| `PDS_EXEC_BASE` (`0xab8`) | GPU byte base `0x20000000` |
| MTE PDS pointers | `(va >> 4) & 0xffffff` |
| TA task pointers | `(va >> 4) & 0xfffffff` |
| Register `0x238` | a full byte VA |
| Event PDS register `0xa5c` | a byte VA with low four bits clear |

A state upload has separate counts for DMA data, PRIMARY storage and
emitted state words. The
[state allocation contract](./3d.md#state-object-extents) distinguishes
the observed transport from the project-built packet.

## Program addresses and data

This section covers where a program's code and its constants are
placed.

### Code placement

The open [PSB kernel source](../re/sources.md#psb-source-and-runtime-profiles)
selects a 512 KiB USE code bank and returns its index and a
bank-relative byte offset (S).

The [PDS/USE fixture](../../tests/unit/test_sgx535_pds_use_link.c)
checks independent changes to the bank and offset (S). The emitted
extent describes the initialized program, with alignment and reserved
allocation accounted for separately.

### SECONDARY constants

A SECONDARY load writes the register extent that its consuming USE
program expects. In the matched PSB DRI binary, the ordinary fragment
path reserves SA0 before its constants (B).

Direct upload and addressable memory constants can occupy different
bindings. The matched Linux vertex capture and current driver use
layouts appropriate to their own programs. Preserve memory constants,
uniforms, literals, sampler words and feedback separately where they
have different producers or consumers.
[Vertex constants](../re/findings/vertex-fetch-and-output.md#partitions-and-secondary-constants)

## Viewport coordinates

This section describes how clip coordinates become window coordinates,
and what is still unknown about the native consumer. The driver's vertex
programs emit clip coordinates and the MTE applies the viewport.

### Scale and translation

Clip position is homogeneous. Where software computes window
coordinates, the reciprocal comes from that vertex's clip W
before scale and translation.

A viewport constant describes the drawable. The selected Linux EMGD
1.8 branch uses half-extents for scale and the viewport origin and
drawable adjustment for translation (B). A zero-origin flipped 64×64
viewport in that path has scale `(32, -32)` and translation `(32, 32)`.

The same state construction supplies Z scale and translation from the
depth range. For finite near and far values:

1. Clamp each to [0, 1].
2. Compute scale `(far - near) / 2` and translation `(far + near) / 2`.

The default bounds yield `0.5` for both. The selected frontend
publishes the coefficients as binary32. Half-extents establish scale,
and coverage or pixel-center offsets need separate observations.

For example, for an unclipped vertex:

- With clip `(0.5, -0.25, 1, 2)`, scale `(32, -32, 0.5)` and
  translation `(32, 32, 0.5)`, ideal arithmetic gives
  `(40, 36, 0.75)` with reciprocal W `0.5`.
- Doubling all clip components preserves the ideal window coordinates
  and changes reciprocal W to `0.25`.

### Fourth component

The selected float4 upload retains all four stored components through
DMA (B). A matching interior sample with unequal positive W can
distinguish affine and perspective-correct interpolation for known
outputs (H). Shared-edge coverage needs a separate discriminator with
known orientation. The native consumer's interpretation of that fourth
component remains unresolved.
[HW-VIEWPORT-001](../re/register.md#hw-viewport-001--depth-viewport) and
[HW-RASTER-003](../re/register.md#hw-raster-003--clipping-and-culling)

## Vertex fetch and outputs

This section covers vertex DMA, the USE vertex path and the unpack
formats for vertex attributes.

### Vertex DMA

Vertex DMA descriptors use DWORD counts and byte offsets. An
eight-DWORD input uses descriptor `0x80e00007` and 32-byte stride. A valid
descriptor does not establish completion.

Position and COLOR0 can be copied as eight 32-bit words without an
explicit colour PACK. That construction leaves any later conversion to
MTE and ISP.

### USE vertex path

The accepted USE vertex path uses direct PA, SA, temporary and output
operands, including the F32 operations and element conversions
documented in the
[vertex compiler](../internals/compiler/vertex.md#vertex-programs).
Vertex PDS supplies DMA and per-draw SECONDARY constants.
General floating-point precision is not qualified.

### Unpack to F32

Vertex unpack to F32 selects the element type in bits 11:9 and the
first byte of the component in bits 17:16.

| Bits 11:9 | Element |
| --- | --- |
| 0 | U8 |
| 1 | S8 |
| 3 | U16 |
| 4 | S16 |
| 5 | F16 |

Normalization by format:

- UNORM: SCALE (bit 18) normalizes unsigned values to [0,1].
- USCALED and SSCALED leave SCALE clear.
- SNORM unpacks signed data unscaled, then applies
  `max(c / (2^(b−1) − 1), −1)`.
- Signed 16.16 uses signed high bits and unsigned low bits with SCALE
  clear, then computes `high + low * 2^-16`.

Selected three- and four-component colours of signed and unsigned 8- and
16-bit inputs were checked on Poulsbo.
[Vertex packet evidence](../re/findings/vertex-fetch-and-output.md)

## Vertex task instances

A vertex task processes several input instances. This section gives
the INDEXLIST fields, what fails when they disagree and the driver's
limits.

### INDEXLIST fields

- Word 2 bits 31:28 encode maximum input instances minus one.
- The output partition is word 4 PARTSIZE plus one.

If the output partition holds more vertices than the declared input
count, simple draws can render while concurrent raster overruns
pixel-task attributes. A single-vertex list can also leave TA
unfinished without a fault in this configuration.

### Driver limits

The driver caps each task at 16 input instances. It further bounds the
count by:

- a conservative 458 PRIMARY registers divided by the declared PRIMARY
  registers per instance;
- half of 384 temporary registers (192) divided by the USE-declared
  temporaries per instance. Zero temporaries impose no additional limit.

PRIMARY allocation and ATTRIBSIZE use actual reserved PA extent,
including complete vec4 slots. A 1–16-word PRIMARY span can fill
several logical inputs. The driver clamps the output partition to the
input count before deriving advance.

### CPU draw lists

A CPU draw's list declares 16 instances:

| Vertex data | PARTSIZE | VERTEXSIZE | Advance |
| --- | --- | --- | --- |
| position plus colour (eight DWORDs) | 7 | 2 | 3 |
| position alone (four DWORDs) | 15 | 1 | 3 |

Mask and clear lists use one instance and one vertex per partition.

## Fragment inputs and texture issues

This section describes how pixel PDS delivers iterated values and
texture requests to a fragment task.

### Iterators and texture issues

DOUTI `0x0fd0a00f` requests COLOR0 as four perspective, Gouraud F32
scalars. Bit 20 selects the non-U8 form there. With the DOUTI
use-format field (bits 29:28) at 0, a V0 or V1 colour iteration with bit 20
clear arrives in the USE as U8 and every other iteration as F32; the field
can select F16 or 10-bit for colour and texture-coordinate iterations.
Position and fog always arrive as F32.

Measured on one Poulsbo machine, under the reset `RAST_ROUNDMODE`
([HW-RASTER-H002](../re/register.md#hw-raster-h002)):

- An F32 texture-coordinate iteration is exact to 2^-24 at pixel centres
  when affine and within 2^-24 when perspective-correct. Writing it
  to an 8-bit target rounds to nearest.
- A U8 V0 colour iteration first converts each vertex colour to the
  nearest 8-bit value (0.25 becomes 64), then interpolates between those
  bytes and rounds to nearest. The driver uses this route for a colour
  combined with a texel and for a flat colour alone
  ([packed COL0](../internals/compiler/fragment.md#packed-col0)).
- No other rounding step is visible in 1024 pixels on each route.

A texture request reaches the USE in one of two ways:

- A nondependent sample sends an iterator request and three texture
  words through pixel PDS. The task waits for the issue it depends on.
- A dependent texture instruction consumes its state operands directly
  and uses a separate wait.

[Pixel PDS construction](../../src/raster/sgx535_pixel_pds.c),
[its test](../../tests/unit/test_sgx535_pixel_pds.c) and
[interpolation boundary](../re/findings/interpolation-pack-contract.md)

### Coordinate sizes

MTE TEXSIZE selects U (0), UV (1), UVS (3) or UVST (7).

- Cube and volume directions take their third component from S.
- UVT (5) leaves S zero, which sent a selected −Z cube read to +Z.
- UVS occupies four DWORDs in the selected vertex record and is
  qualified only as a sole or final coordinate.
- A one-component input occupies two. Two and four are tight.

The project uses UVST for three requested components and UV for one,
coupling the fragment key, iterator, PA extent and vertex outputs. The
unused value comes from the vertex producer when available, with
defaults of 0 or 1.0 for W.
[Fragment capture](../re/findings/fragment-state-and-textures.md#textures)

## Texture delivery

This section covers the vertex outputs for texture coordinates, the
texture descriptor and the layout of a texture result.

A two-component coordinate adds two output DWORDs to
the four position DWORDs, a four-component one four. Keep
the output count, coordinate size and texture-format state aligned
with the iterator request (B).
[HW-TEX-003](../re/register.md#hw-tex-003--texture-coordinate-sizes)

DOUTI supplies iterator coordinates, and DOUTT supplies a three-word
texture descriptor. Its surface field masks a GPU byte address, and
the layout selects how pitch is encoded.

In the selected non-gamma path, B, G, R and A occupy successive bytes
of one result DWORD. The result can follow other live PRIMARY inputs.
A texture-view or shader swizzle separately controls channel
interpretation.

A texture-last issue and the later USE task consumer's texture
dependency are separate fields. Dependent sampling takes the USE path
with its own wait.
[Fragment observations](../re/findings/fragment-state-and-textures.md#textures) and
[HW-LINK-003](../re/register.md#hw-link-003--task-entries)

### sRGB under a linear filter

With GAMMA set, the unit blends the encoded texels and decodes the result, within a level, between
two levels, on a cube's face and in a volume, on a GMA 500 and on a GMA 600
([HW-TEX-008](../re/register.md#hw-tex-008--srgb-under-a-linear-filter)).

## Cube and volume layout

This section gives the storage layout of mipmapped cubes, the model
for cubes whose side is not a power of two (NPOT), and padded volumes.

### Cube face step

The project layout rounds each larger mipmapped face chain up to 2048
bytes above 8×8 for its admitted uncompressed formats, or above 16×16
for its one-byte formats. Single-level cubes and the smaller chains
pack their faces; in [an SGX545's chain](3d.md#texture-memory-of-the-sgx545) they start
at a multiple of 4 bytes.

- A 32×32 RGBA8 chain has 5460 bytes per face and a 6144-byte step.
  On one Poulsbo machine the packed form read wrong faces and the aligned form
  sampled the expected levels.
- A 16×16 L8 chain uses a packed 341-byte step.
- The checked 16×16 two- and four-byte cases use 2048-byte alignment.

The [texture layout encoder](../../src/raster/sgx535_texture_layout.c)
packs mipmapped DXT cube faces through 16×16 and aligns larger faces to
2048 bytes. A packed 16×16 DXT1/DXT5 chain sampled level 0 correctly
on Poulsbo. Not measured: its levels 1 and 4.

### NPOT cube model

DOUTT1's cube form encodes log2 dimensions. The bounded NPOT cube
model stores a logical side `N` in the next power-of-two side `P`.

Face choice and coordinate mapping:

1. The software model chooses a face from the largest absolute
   direction component, breaking ties in Z, Y, X order.
2. For in-face `w = sc / abs(ma)`, the model clamps
   `v = clamp(w*N/2, -(N-1)/2, (N-1)/2)`.
3. It maps that to `w' = 2*v/P + (N/P - 1)`.

Rebuilding the direction removes the original gradient. For LOD the
model:

1. Uses the unclamped directions and quotient-rule gradient,
   `(dQ - Q * dQ.major / Q.major) / Q.major`.
2. Scales by `N/2`, takes the larger derivative length, then log2 for
   LOD.
3. For a single stored level, uses the sign of LOD to select
   minification or magnification filtering.
4. For supported nearest-mip filters, chooses level 0 through LOD
   one-half, then takes `ceil(LOD + 1/2) - 1` capped to the last level.

Native face choice, edge weights and exact LOD remain open.

### Padded volumes

A padded volume keeps logical level `k` at a corner of the stored
level of dimensions `max(P >> k, 1)` for the stored base `P` on each
axis. One scale cannot cover every level. The project describes each
level as one 3D texture:

- DOUTT0 carries nearest sampling, no mip filter, mip clamp 0 and
  31 in the bias field, which is no bias.
- DOUTT1 encodes log2 dimensions.
- DOUTT2 names the level's byte base.
- With a LINEAR mip filter the shader blends those per-level reads.

Level 1 of 64×64×128 RGBA8 encodes dimensions 5, 5, 6 at offset
`0x200000`.

Each 2×2 quad of a task reads the level its own descriptor words name
([HW-TEX-H001](../re/register.md#hw-tex-h001)); in this check the lanes of
one quad shared a level. On one Poulsbo machine,
a 48×48×4 padded volume read with an implicit LOD that changes between
neighbouring 2×2 quads of one task matched its reference in every pixel
under NEAREST_MIPMAP_LINEAR, LINEAR_MIPMAP_LINEAR and
NEAREST_MIPMAP_NEAREST. Reads rebased to base level 1, single-level and
mipmapped, returned the level their descriptors name.

## Pixel back end

The PBE writes the shaded pixel to the render target. This section
gives the emit fields for memory layout, target size and pack mode.

### Twiddled targets

A twiddled target selects memory layout 2 at bits 27:26 of the second
emit's source 0. The first emit's source 0 carries log2 target size in
16-pixel tiles at X bits 31:28 and Y bits 27:24.

Selected square levels and cube faces of at least 16 pixels were checked on Poulsbo.

For packed BGRA8 levels of 8×8, 4×4, 2×2 and 1×1, both tile fields encode one tile, and LINESTRIDE
is:

| Level | LINESTRIDE |
| --- | --- |
| 8×8 | 3 |
| 4×4 | 1 |
| 2×2 | 0 |
| 1×1 | 0 |

Clip ends at the final pixel. The address is four-byte aligned and the
write span covers the packed level.

### Pack modes

PACKMODE at bits 31:28 of the second emit's source 0 selects:

| PACKMODE | Format |
| --- | --- |
| 0 | A8R8G8B8 |
| 3 | R5G6B5 |
| 4 | A1R5G5B5 |
| 5 | A4R4G4B4 |
| 7 | MONO16 (R8G8 targets) |
| 8 | MONO8 (A8 and R8 targets) |

For the tested stride rows, LINESTRIDE bits 25:16 count pixel pairs per
row minus one; the ten bits reach 2048 pixels. The driver writes the MONO forms only to stride
rows. RGB565, RGBA4 and RGB5_A1 target images confirmed those three
conversions on Poulsbo.

## Declared temporaries

The task that starts a program declares how many temporaries a pixel gets. This number changes the
speed of a program that uses only a few of them. A full-screen program of multiply-adds, each of the
result before it and two uniforms, took these times over that of its best number, alike within 0.03
on three machines with a GMA 500 and two with a GMA 600 (T,
[HW-SHADER-021](../re/register.md#hw-shader-021--declared-temporaries)):

| Declared | Time |
| --- | --- |
| 49, 63 | 1.00 |
| 3 to 5, 7, 10, 12 to 15, 19 to 21, 23, 26, 28 to 31, 35 to 37, 39, 47 | 1.04 to 1.07 |
| 2, 6, 8, 9, 11, 18, 22, 24, 25, 34, 38, 40 | 1.18 to 1.25 |
| 17, 27, 33 | 1.27 to 1.31 |
| 16, 32, 48 | 1.79 to 1.88 |
| 64 | 1.30 |

With other temporaries and uniforms other numbers are slow, but always the multiples of 16. When the
pixels of a block run one after the other, all numbers are equal. One rule fits all these times but
those at 49 and 64 (H: the banks themselves were not seen). At N declared temporaries, rR of pixel P
(0 to 3) of a block is register P x N + R. Registers and constants lie in 16 banks by their number
modulo 16, and an instruction that reads a temporary and a constant of the same bank costs that pixel
one cycle more. At a multiple of 16 all four pixels have a temporary in the same bank.

The rule was written down before five more programs ran with 6 to 24 declared on a GMA 500, and it
named their slow and fast numbers (T). With uniforms eight numbers further on, 8 and 24 took 1.43
times as long, 12 and 20 1.21 times, and 6, 11 and 22, slow above, no longer than the best. What it
does not explain:

- 49 is among the fastest, though it places the registers in the same banks as 17 and 33.
- 64 takes 1.30 times as long, not 1.79 and more as the other multiples of 16.
- Multiply-adds of temporaries alone take 1.06 times as long at 15 and 17.
- With an input in place of the uniforms, 8 and 24 take 1.19 times as long.
- Two uniforms of one bank cost about as much as one.

On SGX545, which counts in fours, a program of 64 multiply-adds without uniforms takes 176 ms for a
picture of 2048 x 2048 at every number up to 60 but the multiples of 16, and 345 to 346 ms at 16,
32, 48 and 64 (T). With a uniform in each of them the same rule holds (T):

| The uniform's number less the temporary's | 8 or 24 declared | 12 or 20 declared |
| --- | --- | --- |
| 0, 8 | 281 ms, two pixels of four wait | 218 ms, one waits |
| 4, 12 | 176 ms | 218 ms, one waits |
| 1 | 176 ms | 176 ms |

The fragment link declares the number with the fewest such waits among the one that the program needs
and the seven above it, counted from the program's multiply-adds. A task has to run as many blocks
together as before: on SGX535 four up to 12 temporaries, three up to 16, two up to 24 and one above,
on SGX545 four up to 16, three up to 32, two up to 48 and one above. Only 16, 32 and 48 are left for
fewer blocks, too: on SGX545 whatever the program computes, on SGX535 if it has a multiply-add of a
temporary and a constant. The link never declares more than 64, so a program that needs 64 keeps it.
A program whose pixels run one after the other and a vertex program declare what they need.

## A LOD of a half

Under a nearest mipmap filter the texture unit of a GMA 500 rounds a LOD of exactly k + 1/2, given
with the read, up to level k + 1, where OpenGL takes level k.

## Linear sampling precision

This section records the measured sub-texel error of LINEAR filtering
on one Poulsbo machine and the coordinate biases tested against it.

### Error step

In 1:1 LINEAR reads against a software reference, off-centre errors are
on the low side and fit a 1/64-texel weight step: 4/255 for one affected
axis or 8/255 for both.

- Powers of two from 64 through 2048, including 1024×16, 16×1024 and
  2048×16, hit exact centres.
- An iterated 800-texel axis showed the offset from row 408.
- A USE-supplied coordinate read about 1/128 texel lower than an
  iterated coordinate in the compared path.

### Coordinate bias

Biases of 14/1024 and 15/1024 texel put every tested centre on its
texel through 800. The measured biases at 900 and 1000 were 15/1024
and 16/1024 respectively. Varying and fragment-coordinate paths agreed.

Above 1024 an error floor remained:

- It was smallest among the tested biases at 15/1024 for 1280 and 1920
  and at 16/1024 for 1100, 1366, 1600 and 2000.
- At 1280, 128 columns remained one step low.
- At 2000 the maximum error was 8/255.
- Above 16/1024 every tested size again showed error.

A scaled 64×64 to 256×160 POT read had mean and maximum errors of
0.64/255 and 5/255 without bias, versus 0.41/255 and 3/255 with a
1/128-texel vertex-route bias.

### Transport comparison

Vertex shifts of 4/1024 to 512/1024 texel and the same shifts applied in
USE agree over the tested NPOT axes of 120–1920 texels. The
vendor comparison used ordinary filter controls.
[Coordinate bias implementation](../internals/mesa/resources.md#linear-coordinate-bias)

### Cause

The error has two causes
([HW-TEX-H002](../re/register.md#hw-tex-h002)), measured on another Poulsbo machine on a
power-of-two texture:

- LINEAR filter weights are 6-bit fractions, truncated: a coordinate the
  USE computes exactly steps every 1/64 texel.
- An iterated coordinate reaches each step half a step (1/128 texel)
  earlier.

## Limits

A host encoder or matching final pixel does not establish the physical iterator
value. The shader, attachment, sampler and interpolation arithmetic
each need their own evidence. The named LINEAR tests do not set a
general error allowance.

Still open: the native consumer's use of the vertex's fourth component
([fourth component](#fourth-component)) and native NPOT cube face choice, edge
weights and exact LOD ([NPOT cube model](#npot-cube-model)).

## How we know this

The instruction layouts were mostly learned from programs captured on our boards and from the study of
vendor material. Most of the forms that the driver emits for the SGX535 were then tested on the chip,
one by one.

[Bank and PDS fields](../re/register.md#use-banks-and-pds-addressing),
[vertex execution](../re/register.md#hw-shader-011--vertex-execution),
[texture layouts](../re/register.md#hw-tex-001--a-mipmapped-cubes-face-step)
and [LINEAR precision](../re/register.md#hw-tex-007--linear-sub-texel-step).
