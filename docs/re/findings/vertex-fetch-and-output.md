# Vertex fetch and output

<a id="captured-emgd-vertex-path"></a>

This chapter explains the captured vertex path of Linux EMGD 1.8 Build 2032
on SGX535. The matching OGL, Services and kernel components are identified in
[source profiles](../sources.md#linux-emgd-18). The
[static input/W investigation](../../hardware/shaders.md#viewport-coordinates) supplies a separate
producer chain.

## Captured inputs

The corpus includes glxgears and vertex scenes covering triangles, VBOs,
clipping, points, lines, flat shading, varyings, uniforms and fixed-function
lighting. Memory observations contain VDM, vertex/state PDS, SECONDARY blocks,
USE programs, vertex data and indices. Raw snapshots and complete decoder
reports remain outside the public releases
([evidence](../methods.md#checking-a-hardware-claim)). Captured vendor behavior
does not qualify poulsback's implementation.

## Control stream and PDS

| Object | Captured contract |
| --- | --- |
| STATE | Type 1; word 0 has LASTTASK, CMPLX and a PDS address in 16-byte units. Word 1 separates data size, MTE_EMIT, SD, USE pipe, partition count, SECONDARY and USE attribute allocation. |
| INDEXLIST | Type 2; primitive and count are followed by an index byte address and the selected optional words. Word 2 carries provoking vertex, index width and offset. Words 4/5 name vertex PDS, partition size, output size, advance, attribute allocation and data size. |
| Last STATE and TERMINATE | The last state task emits the terminate marker and tile extents; TERMINATE ends the stream. They are distinct objects. |

Vertex PDS data uses rows of eight DWORDs per bank. The captured program
multiplies the vertex index by each stream's stride, DMAs its attributes and
issues the USE task. DOUTD1 separates DWORD count minus one, line count minus
one and the first PRIMARY register. A constant attribute can select element
zero independently of the vertex index.

USE task fields are not interchangeable counts:

| Word | Meaning in this SGX535 profile |
| --- | --- |
| DOUTU0 | Code-base index, COFF and 16-byte EXE entry; separate iterator, texture and PDS-DMA dependencies. |
| DOUTU1 | Optional second/third phase entries, punch-through mode, per-instance mode and low TEMP-count bits. |
| DOUTU2 | High TEMP-count bits and SDSOFT. |

The captured gears and lighting programs use a short first phase followed by
a second phase named in DOUTU1; nine temporaries are declared. This joins the
phase entry to actual captured code. It does not make an arbitrary instruction
decoder a numerical or execution oracle.

## Retained control-flow mode

The matched Build 2032 comparison links retained control flow to a USE task-mode field (B). In
project code (S), the vertex compiler marks `per_instance` for a retained non-uniform conditional
branch whose target differs from fall-through.

The task encoder sets DOUTU1 bit 26 from that flag and splits the temporary count between DOUTU1
bits 31:27 and DOUTU2 bits 3:0. Invalid-instance program-counter behavior remains unresolved.

[Matched source profile](../sources.md#linux-emgd-18),
[project compiler](../../../src/compiler/vertex.c),
[its task encoder](../../../src/compiler/sgx_vertex_pds.c) and
[host fixture](../../../tests/unit/test_sgx_vertex.c).

## Per-instance mode with a second phase

A pixel task may set DOUTU1 bit 26 (per-instance) and bit 24 (a second phase, whose entry stands in
the word's low bits) together (T, on GMA 500 and GMA 600). Loops that the pixels of a quad leave at
different rounds then stand in the first phase, before the visibility verdict, and each pixel's
verdict, its temporaries and its predicate `p1` are its own:

- the alpha test, a discard decided in the loop or ahead of it, and a written depth keep and drop the
  right pixels, also at the edges of a triangle;
- the second phase writes the colour of the pixel's own rounds, blended where the state asks for it;
- a stencil write under a cut draw mask takes the punch-through form like any other body.

Not observed: a branch round the loops that some pixels of a quad skip, beside a second phase; and a
stencil write with a blend in one phase
([HW-SHADER-020](../register.md#hw-shader-020--per-instance-pixels-with-a-second-phase)).
The project's builder is [sgx535_pixel_pds.c](../../../src/raster/sgx535/sgx535_pixel_pds.c).

## Static resource allocation

The matched SGX535 profile declares 384 USE temporary registers and 1229 attribute registers and
sets USE_CTRL to `0x7c000`. Its vertex task policy uses 192 temporary registers. The instance limit
is the lower of the primary and temporary bounds, capped at 16.

The task's temporary count is the maximum across its phases, in registers, with no additional
alignment. DOUTU1 bits 31:27 hold the low count bits and DOUTU2 bits 3:0 hold the higher bits.

A zero temporary count imposes no additional limit below 16.

These numbers describe the selected SGX535 profile and native task fields (B).
The [shader guide](../../hardware/shaders.md#vertex-task-instances) owns the
project's own instance rule (S).

This is an allocation rule for the task. Each device result
covers its tested configuration
([HW-SHADER-013](../register.md#hw-shader-013--vertex-task-instances)).

## State and output convention

Each state block starts with a presence mask; groups follow in bit order:
front/back ISP, pixel PDS, region clip, viewport, wrap, output selects, W clamp,
MTE control, terminate, texture sizes and formats. EMGD sends changed groups,
rather than rebuilding every state for every draw.

Its state USE copies 24
DWORDs, requiring 96 bytes of PRIMARY allocation even for a shorter payload.

Ordinary user vertex programs emit clip-space position. Their MTE state clears PRETRANSFORM and
supplies six viewport floats. Window rendering uses negative Y scale; at 256×256 the X/Y centre is
128, scales are +128/−128, and Z centre and scale are 0.5.

Clear geometry is pretransformed and supplies no viewport. Captured MTE state enables W clamp and
clipped edges; its per-draw clamp is 1e−7, distinct from the 1e−6 global register value.

| State | Captured mapping |
| --- | --- |
| Culling | In the window orientation, GL back-face culling with CCW front maps to MTE CW (1); front culling maps to 2. Reversing front-face sense swaps them. |
| Flat triangle colour | INDEXLIST provoking vertex 2, MTE SHADE 3 and the colour DOUTI's FLATSHADE 2 act together. Texture-coordinate iterations remain Gouraud. |
| Points and lines | Points use sprite geometry and a point-size output; lines use their own ISP object type. These are not triangle mode bits. |
| Gears edge triangles | Three indices plus an edge-flag word describe each triangle; bits 8–10 mark visible edges. Count includes those words. |

These captures establish the selected state and output convention (B).
The project's [MTE state](../../../src/raster/sgx_mte_state.h) and
[index stream](../../../src/raster/sgx535/sgx535_frame_emit.c) represent the
coupled orientation and provoking-vertex choices (S). Edge ties
([HW-RASTER-007](../register.md#hw-raster-007--edge-tie-rule)) and unequal-W interpolation
([HW-RASTER-H002](../register.md#hw-raster-h002)) have their own measurements.

## Partitions and secondary constants

The captured draw shapes fit this output-partition rule. Round output DWORDs
up to four, take `min(16, 64 / size)` vertices per partition, encode that count
minus one as PARTSIZE, and use
`min(PARTSIZE, 3)` for advance. The 64-DWORD output partition is separate from
DMS_CTRL's count of simultaneously allocated vertex partitions.

SECONDARY is a state task per USE pipe. Its PDS DMA fills SA registers and launches an empty USE
task; DMA is divided into lines of at most 16 DWORDs. The programs in the selected capture use
different SECONDARY allocations for fixed-function and GLSL state.

Keep the exact register extent with the consuming program. This applies independently to memory
constants, uniforms and literals.

[Captured fragment state](fragment-state-and-textures.md#isp-state-and-epilogues)
and [PSB constant delivery](../../hardware/shaders.md#program-addresses-and-data)

### Following the vertex

The observed DMA and state records describe stream stride, index
addressing and selected output conventions. A matching input span
does not establish each native vertex output. The project's task
fixtures check addressing, instance counts and data extents in the
generated packet (S). The [shader hardware guide](../../hardware/shaders.md#vertex-task-instances)
separates those allocations from measured occupancy and from
application image checks.

Application-facing clip, culling and flat-shading rules depend on
the full draw. An unchanged fourth input can survive DMA and still
be transformed by USE before native raster uses W.
[Geometry and raster conventions](../../hardware/3d.md#geometry-and-raster-conventions)

## Limits

During these GL phases, EMGD's X server presents each frame with one native 2D copy, after
rendering, and submits no TA work of its own
([X11 routing](../../hardware/2d.md#captured-x11-routing)). These captures do not qualify
cross-client scheduling, final resource release or a new presentation path.

Uncaptured strip/fan, flat-line, resource-orientation and larger-program cases keep their own
boundaries. Current poulsback contracts belong to [native 3D](../../hardware/3d.md),
[graphics](../../internals/mesa/index.md) and [hardware](../register.md).

Vertex input DMA counts the words in a burst, while DMS and attribute
allocation cover the reserved PRIMARY extent. The current multi-input
path coalesces contiguous input slots when the packed layout allows it (S).
[HW-PDS-002](../register.md#hw-pds-002--vertex-dma) and
[vertex PDS fixture](../../../tests/unit/test_sgx_vertex_pds.c)

## How we know this

[Vertex DMA](../register.md#hw-pds-002--vertex-dma),
[vertex execution](../register.md#hw-shader-011--vertex-execution),
[task instances](../register.md#hw-shader-013--vertex-task-instances)
and [unpacking](../register.md#hw-shader-014--vertex-attribute-unpack).
