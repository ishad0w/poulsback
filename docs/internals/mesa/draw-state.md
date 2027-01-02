# Draw state

This page describes how the Gallium driver's context turns GL draw state into
GPU work. It sits between Mesa's state tracker (st/mesa) above and the
[compiler](../compiler/index.md) and frame writer below: the context binds the
compiled vertex and fragment programs, converts primitives and indices, merges
draws, and sets the rasterizer, depth, stencil and query state the hardware
reads.

The sections cover, in order: GPU vertex shading and draw merging, user clip
planes, polygon mode, fragment state and blits, polygon stipple, line stipple,
uniform-value variants and occlusion queries. Hardware terms such as PDS, USE, TA
and ISP are in the [glossary](../../reference/glossary.md#other-terms).

## GPU vertex shading

This section covers GPU vertex shading: vertex shader creation, points and sprite coordinates,
accepted primitives and vertex
formats, index handling, the merging of sub-draws and calls, and how constants
and flat shading reach the hardware.

### Shader creation

`create_vs` reads NIR for the USSE program, and keeps up to eight encoded variants
per CSO for element layout, colour output and the coordinates that the fragment program reads, which
differ among a program's [variants](#uniform-value-variants). A refused shader names its
construct under `POULSBACK_TRACE`; its draws are skipped, named and counted.

### Point size

A point draw links `gl_PointSize` (one dword after the texture coordinates; a
program that writes none gives 1.0) as the point's diameter in pixels
([HW-RASTER-004](../../re/register.md#hw-raster-004--point-size)).

The hardware does not clamp it. So `create_vs` clamps every `gl_PointSize` store
to the aliased range the screen advertises, 1 to 16 (`POULSBACK_POINT_SIZE_MIN`
and `_MAX`), once, before the program is read.

The screen reports `point_size_fixed` `USER_ONLY`. When `glPointSize` is not 1
and the program does not set the size (no ES 2 context, no
`GL_VERTEX_PROGRAM_POINT_SIZE`), st/mesa adds a store of the state size (clamped
to the same range) to the vertex program, which `create_vs` clamps like any
other.

Which size a draw uses:

- The program's store is the draw's size only when the rasterizer takes the size
  per vertex (`point_size_per_vertex`: an ES 2 context,
  `GL_VERTEX_PROGRAM_POINT_SIZE`, a generated program).
- Otherwise the state size is. Where that is 1, st adds no store, so a draw links
  the default 1.0 and not the size the program stores, which GL does not draw.

### Smooth points

Under `GL_POINT_SMOOTH` without `GL_POINT_SPRITE` and multisampling (st's `point_smooth`) a point is
a disc, and the alpha of each pixel is multiplied by the part of it that the disc covers. The
hardware has no coverage, so the disc is a sprite with a program for its edge:

- `create_rasterizer` makes the state a sprite's, with a unit of its own
  (`POULSBACK_SMOOTH_POINT`) in place of the replaced ones, and its size one pixel larger. So the
  draw goes the way of [point sprites](#point-sprite-coordinates) and no other draw has a test for
  it.
- The square is one pixel larger than the point and holds each pixel that the disc touches. The
  vertex link adds the pixel to the program's size or to the default (`SGX535_VERTEX_LARGER`). The
  greatest square has 17 pixels; the hardware was measured to draw up to 40.
- The variant (`poulsback_nir_sprite_fragment`) takes the distance d of the pixel from the centre,
  in pixels: the square's side is one over the sprite coordinate's derivative, so a size from the
  program needs no word of its own. The coverage of a point of size s is s / 2 + 1/2 - d, held to 0
  to 1. A pixel with less than 1/512 is discarded, so that it keeps its colour and depth without
  blending too; at 0 a square root one rounding step low would keep the pixels that the disc only
  meets. This happens before the alpha test, as in GL. The alpha is not clamped before the product:
  at the edge an alpha above 1 gives a harder edge.
- A program that has no such variant (a derivative cannot stand beside each loop, a tenth varying
  leaves no slot, it has no temporaries left at the draw's link, or it
  [draws only by its uniforms' values](#programs-refused-at-their-creation))
  draws squares of the asked size without the edge (`hard_points_draw`).

Without blending the edge is not soft: every pixel that the disc touches has the point's colour.
The points of polygon mode `GL_POINT` stay aliased.

### Point sprite coordinates

`gl_PointCoord` is the sprite coordinate
([HW-PNT-001](../../re/register.md#hw-pnt-001--point-sprite-coordinates)). The
fragment backend gives it the first texture coordinate slot (two components, the
hardware's UV) before the colour and the generic varyings. So a program that
reads it has one slot fewer for the others (ten other varyings beside it are
refused by name), and the vertex stage writes that slot as zeros.

A point draw of such a program under `GL_POINT_SPRITE` (always on in ES 2) takes
the ISPA sprite object of its coordinate origin, one table in
`poulsback_context.c`. The other point draws, lines and triangles keep theirs.

The screen keeps texture coordinates at their TEX slots (`tgsi_texcoord`), so
st's own programs write them where the fixed-function fragment program reads
them. For example, `glDrawTex*OES`'s pass-through program writes unit 0's
coordinate at TEX0.

`GL_COORD_REPLACE` (st's `sprite_coord_enable`, bit k for texture unit k) of the
fixed-function or ARB units a program reads is the same coordinate. A point draw
under `GL_POINT_SPRITE` whose program reads a replaced unit's coordinate runs a
variant of it:

- The variant is made at its first such draw from its NIR
  (`poulsback_nir_sprite_fragment`, Mesa's `nir_lower_texcoord_replace_late` with
  the loads narrowed to the two components the hardware fills). There, those
  reads are `gl_PointCoord` as (s, t, 0, 1).
- The variant is the program for that set of units, made again when the set
  changes (`sprite_mask`, `sprite_prepare`).
- Other primitives and other units run the program unchanged (st sets no
  `gl_PointCoord` bit under `tgsi_texcoord`; the context reads that from the
  program).
- The replaced unit takes no slot of its own and the sprite coordinate is the
  first (TC0); the vertex program is linked for the variant's slots
  ([HW-PNT-001](../../re/register.md#hw-pnt-001--point-sprite-coordinates)).

A variant the fragment backend refuses, for example a program that reads
`gl_PointCoord` smooth and the replaced unit flat, skips the draw as "point
sprite coordinates: " and the backend's reason.

### Task mode

The linked vertex program carries its final per-instance control-flow mode, which
the primary PDS copies into its USE task.

### Primitives and rasterizer state

Points are drawn as they are. Lines, line strips and loops become line lists;
triangles, strips, fans, quads, quad strips and polygons become triangle lists.
The last vertex of each converted primitive is the provoking one:

- GL's first-vertex convention (`flatshade_first`) rotates the indices of each
  line and triangle.
- Quads and quad strips keep their last vertex and polygons their first as the
  provoking one, whatever that convention is.

The four vertex colours (primary and secondary, front and back) are clamped to
[0, 1] unless the rasterizer's `clamp_vertex_color` is off.

Rasterizer flags:

| State | Behaviour |
| --- | --- |
| Primitive restart | Not advertised by the screen (`primitive_restart` 0), so no draw carries it. |
| `GL_LINE_STIPPLE` | Lines only, served by the CPU's count along each line and a [program variant](#line-stipple); points and filled polygons ignore the flag. |
| Smooth lines, polygons | Drawn aliased, a line in the asked width. Their smooth flags do not change the emitted state. |
| Smooth points | [Sprites with a soft edge](#smooth-points). |
| Wide lines and points with multisampling on, over a target of one declared sample | Drawn as without multisampling. GL wants rectangular lines and round points there. |
| Line width | An aliased line is 1 to 16 pixels wide (the screen advertises that range): `gpu_fragment_bind` rounds the rasterizer's `line_width` to the nearest pixel, clamps it, and ISPA 31:28 holds the width minus one; points and triangles keep the field clear. |
| `GL_POLYGON_STIPPLE` | Filled polygons only, served by a [program variant](#polygon-stipple), with the depth test on or off. |

### Vertex formats

The program reads F32 and unpacks 8-, 16- and 32-bit UNORM, SNORM, SSCALED and
USCALED elements, half floats and signed 16.16 FIXED elements. UNORM8 also
supports BGRA.

Vertex buffers advertise only these formats. So st's u_vbuf converts double
arrays to F32 (a [CPU route](index.md#cpu-routes)), and the packed 10-bit and
10F/11F/11F vertex extensions are not exposed.

Element limits:

- A draw takes up to 32 logical elements and buffer bindings.
- The generic GL attribute limit stays 16; conventional shader inputs occupy
  their own state-tracker slots.

Strides and spans:

- The PDS multiplies the low 16 index bits by its 16-bit stride field.
- Source offsets and complete read spans are checked before any append.
- Source strides beyond that field and unaligned elements use bounded raw-byte
  staging; unreadable source padding is supplied as zero bytes.

### Direct and staged inputs

Compatible adjacent PA slots read directly from the same source BO through
1–16-word PRIMARY spans, with at most eight descriptors and four moving strides.
Other wide layouts use 16-byte raw slots in an uploader of the driver's own. Mesa
holds no reference to a buffer it took from `stream_uploader` until a later hook
binds it, and a hook before that one may draw the [open calls](#open-calls),
whose rows must not make that uploader let go of its buffer. The rows' uploader
holds one 1 MiB buffer from the first upload to the context's end; rows larger
than that go to a buffer of the draw's own, which is released with the draw.

The driver converts no input values on the CPU. Its canonical PIPE_BUFFER owns up
to 32MiB for a complete 16-bit input window and is unmapped before GPU use. Every
input-instance/ATTRIBSIZE calculation uses the actual PA word extent, including
merged spans, rather than only the descriptor count.

A vertex shader that reads no input is bound with an empty element list. The
vertex PDS takes at least one element, so each of its draws fetches one dummy
element, a zero vec4 at stride 0 from a user buffer that the program never reads.
The bound elements and vertex buffers are not changed.

Client-side arrays may be bound directly as user buffers; the draw copies their
referenced ranges into owned stream storage before returning.

### Indices and slicing

Primitive conversion preserves the original order and provoking convention.

Index intervals:

- An index interval that fits the PDS domain may subtract a common origin; the
  source address retains that origin and the signed base-vertex bias.
- Other intervals normalize once into owned canonical indices, then split at
  complete primitive boundaries into at most 65,536 rows (65,535 for triangles).
- A slice whose rows span more than 16 bits, or whose span copy would pass a
  frame's vertex bytes, gathers only its referenced raw input rows and uses
  sequential indices; an edge list's stand beside its flags.

Slice lifetime:

- Slices borrow the canonical allocation across a frame flush; the public
  subdraw releases it exactly once after the final slice or failure.
- A failure after an accepted slice ends the draw: the slices before it stay drawn.

Index storage:

- Ordinary U16/U32 index BOs remain direct when no normalization is required.
- U8/client indices and converted lists use the frame stream.

The index range a draw is checked by is read when the draw is made. The range an
application states with `glDrawRangeElements`, which Mesa passes on as valid, is
not used: it may be wrong. So Mesa's own scan for the same range is left out
([`index-bounds.patch`](../../development/building.md#mesa)). A direct
index BO is read by the GPU when the frame renders. The draw marks the bytes it
reads as written, so a later write of them takes other storage or waits. Only a
write through an unsynchronised map, the application's own promise, reaches the
queued draw, which GL leaves undefined.

A context made with robust buffer access reads no index BO directly: it copies
the indices first, reads their range from the copy and gives the GPU that copy,
in the frame stream.

### Runs of sub-draws

The sub-draws of one `draw_vbo` call share its state, so `gpu_draw` draws a run
of them as one hardware draw. A run shares the same STATE, SECONDARY STATE,
programs and constants, and one index list holding each sub-draw's converted
list in call order, in the frame stream. Each sub-draw is prepared once and joins
the open run or ends it.

A run takes at most 32 sub-draws and 65,536 indices. Each of its sub-draws:

- needs no origin subtraction and no canonical indices;
- has the same index size as the others and, when indexed, the same bias;
- and the run's vertex rows are no more than its sub-draws' own spans, unless the
  GPU reads the rows in place: from buffers, with offsets, strides and sizes of
  whole words, at most eight inputs and four strides. It then fetches only the
  rows that an index names, so the sub-draws' rows may lie anywhere within 16
  bits. Rows that the CPU copies are copied from the lowest to the highest. A list
  of more than 512 indices that the GPU would read from its index buffer or the
  shared sequence joins no rows apart: the run would copy it into the stream.

These calls are not merged and go alone:

- a call drawn per face (a [pair](#face-mode-pairs));
- a call drawn as an edge list (polygon mode LINE or POINT);
- a call whose fragment program loops or was unrolled (each GPU draw charges its
  job a whole target's fragment code);
- a sub-draw that breaks a run.

A run is one operation: a refusal refuses all of it. So a vertex fetch past its
buffer skips the sub-draws of the run before the bad one too, which drawn alone
would have been drawn. Only a run whose rows lie apart then goes as its sub-draws,
up to the bad one. A run with no room after one reclaim, or refused with
`E2BIG` (no reclaim cures that), goes as its sub-draws, each with its own split.
A run of [open calls](#open-calls) that holds unindexed lists goes first as those
lists and the runs between them.

A run charges the TA window one GPU draw and the stream its indices. A frame
holding runs takes at most 1,086 sub-draws (`POULSBACK_FRAME_WINDOW_DRAWS`, what
the window takes when each draw has the largest entry), and the operation that
would pass that ends the batch first.

### Open calls

Calls of one state are drawn as one call too. The calls between two pipe hooks
share their state, so the context keeps a call it can merge open instead of
drawing it. Each following call of the same primitive class (points, lines or
triangles) joins it.

Every hook draws the open calls first, as one call whose sub-draws keep their
own primitive types, through the runs above. The exceptions are `draw_vbo` and
the hooks that change neither state nor what a pending command reads:

- an unsynchronized map that keeps the storage and by its box or by the program's
  promise writes no byte the open calls fetch (below);
- an unmap;
- a transfer's flush.

A call opens or joins only when all of these hold:

- it draws arrays (no indices) or user-pointer indices from buffers, or either
  from user-pointer vertices (below);
- its state would merge (not per face, no edge list, no fragment program that
  loops or was unrolled) and its vertex program does not loop;
- it needs no per-mode program variant (polygon stipple, point sprite
  coordinates);
- it is not a blit, depth copy or mipmap pass.

At most 128 sub-draws wait, and a call that does not fit or join draws the open
calls first.

An unindexed list (`GL_POINTS`, `GL_LINES`, `GL_TRIANGLES`) drawn alone reads the
shared index sequence and puts no index into the stream. In the open calls such a
sub-draw joins a run as the others do when it has at most 512 indices
(`POULSBACK_OPEN_SEQUENCE`), as the copy of a short list is expected to cost less
than one more hardware draw. Mesa sends a `glBegin` strip or fan of three
vertices as `GL_TRIANGLES`, so a model of short strips mixes them with real
strips. A longer list goes alone, with the sequence, and so does every list whose
fragment code counts toward its job ([splitting a frame into
jobs](../compiler/index.md#splitting-a-frame-into-jobs)).

A frame with runs holds at most 1,086 sub-draws, one without runs what the TA
window takes ([writer limits](frames.md#writer-limits)). So a frame of some 1,087
to 1,480 short lists or calls of user indices needs a second batch only when they
join.

User-pointer indices into buffers, which are the application's again when the
call returns, are copied as u16 when a call opens or joins, with the call's index
bias and the vertices its binding has moved (below) added. The open calls are
then one indexed call with bias 0, and the vertices stay in their buffers. Such a
call is drawn at once when one of its vertices is past 65,535 or before the
binding's first, or when the open calls would hold more than 196,608 indices. A
call without indices does not join them, nor do they join open arrays. Lone calls
[back off](#user-pointer-vertices) as those of user-pointer vertices do, and so do
calls whose copied indices turn out not to fit. A robust context's are drawn at
once.

A refused sub-draw of the open calls is skipped and counted by its own name; the
others are drawn. An error that stops the context ends them.

With `POULSBACK_SELFCHECK`, a call that joins and the drawing of the open calls
compare a digest of the bound state with the one taken when they opened and abort
on a difference.

### Repeated state

Mesa sends some state again between calls that changes nothing: the same sampler
views and states, the same user constants, the same stencil reference or sample
mask, and its immediate-mode vertices at the next offset of the same buffer. A
call that leaves the bound state exactly as it is returns before it ends the open
calls.

A vertex-buffer call is taken into the open calls when:

- it binds the same count of the same buffers, none a user pointer; and
- it moves every buffer some element reads per vertex by the same whole number
  k >= 0 of its stride (a buffer no element reads per vertex does not move, and
  every element of a buffer has one stride, none 0 beside another).

The open calls keep the binding they opened with, so a call that joins after such
moves starts k vertices later, which fetches the same bytes. The latest offsets
are bound when the open calls are drawn or dropped. Any other call, or a join the
summed shift would take past 32 bits, draws the open calls first.

The `open_*` counters of POULSBACK_METRICS count the joins, the kept and taken
calls and why a vertex-buffer call ended the open calls.

### Kept draws

A program draws many surfaces under a few states: the same blend, depth and program under one
texture after another. So the context keeps what the last four draws were resolved to
(`POULSBACK_KEPT_DRAWS`): the linked vertex and fragment programs, the vertex constants, the pixel
state with its constants, and the shape. A call that finds its state there (`kept_draw`, before all
other work on a call) goes straight to its indices and the frame. It captures its textures as every
draw does and puts their words into the kept pixel state.

A call takes a kept draw when all of these are the same:

- the frame, its job, target and depth buffer, and whether it has a damage region;
- the bound state objects by their number, not their address, which a new object may have again; the
  viewport, blend colour, stencil reference, sample mask and minimum samples;
- the fragment constants by value, up to 256 bytes; past that only while nobody has set them again;
- the number of vertex buffers, and both programs, which still hold the linked forms that the kept
  draw names;
- of each texture its form ([`sgx535_fs_sampler`](../../../src/compiler/sgx535_fs.h)) and, where the
  vertex program carries the
  [bias of its coordinates](resources.md#linear-coordinate-bias), its size.

A fragment program's constant memory, its tables and the uniforms it reads at an index, is copied
once: the draws that take the kept one are of the same frame with the same constants, so its address
serves them, too. Where the capture of the draw's textures ends that frame, the draw goes the whole
way and makes the next frame's copy.

Vertex constants may differ: they are made anew for the same program. Vertices, indices, the scissor
and the texture's image may differ, too, as the frame reads them for every draw.

Never kept are draws that need more than their state:

- points and lines, polygon modes, both faces apart, stipple, an occlusion query, slices, several
  colour buffers, a robust context's draws, a viewport past the vertex range;
- a program that loops, uses scratch memory, reads constant memory or a texture in the vertex stage or
  is a variant for its uniforms' values or its texture groups;
- a fragment constant that is the texture's (a border, a size, a level), also where only the
  arithmetic on uniforms reads it;
- a texture whose reads depend on the draw's coordinates (a size that is no power of two under a
  repeating wrap mode) or that lies in a container;
- a draw that writes stencil or begins its frame with a load.

They take the whole way, and so does each further operation of a call that is split.

A client whose every draw is new, because it sets another fragment uniform each time for example,
would pay for the search and the copy and never win. After 16 searches in a row without a kept draw
the context pauses for 16 calls. Then five searches in a row show whether states come again; if they
find nothing, the next pause is twice as long, up to 1,024 calls (`kept_missed`). A find halves the
length that the next pause doubles, so finds in a row bring it back to 16. Draws of a state that is
never kept count as searches, so a context that has no other pays for none.

The four take 13 KB on a 32-bit system, allocated when a context keeps its first draw.
`kept_draws` and `kept_stores` of [POULSBACK_METRICS](../../development/diagnostics.md) count the
draws that took a kept one and those that were kept.

How to check: `poulsback-kept-draws` changes one thing between two draws at a time and compares what
the frame writer gets with and without kept draws; `poulsback-fragment-bodies` has the constants that
are the texture's.

### User-pointer vertices

User-pointer vertices (GL client arrays) are the application's again when the
call returns. So a call whose every vertex buffer is a user pointer is copied
when it opens or joins: per buffer the rows from its lowest to its highest vertex
(the bytes its elements read, each buffer read with one nonzero stride), and its
indices, or a count for arrays, as u16 indices into the copied rows.

Such open calls take every vertex-buffer call of the same count of user pointers
(a game draws each object from its own arrays with the same state). They are
drawn at the hook as one indexed call from the copies, with bias 0, in the runs
above. The opening binding stays bound while they are open and the latest after.

The copy takes the low 16 bits of each index and the call's lowest and highest
index from one reading, so the two agree whatever another thread of the
application writes meanwhile. A list with an index past 16 bits is read a second
time, and then all of it comes from that reading. The open calls keep the range
per sub-draw for the drawing, which reads the copied indices again only when a
tail makes no whole primitive. With `POULSBACK_SELFCHECK` it always reads them
and aborts on a difference.

Limits:

- At most 65,536 rows (the u16 indices' reach) and 196,608 indices wait; a call
  past them draws the open calls first.
- A buffer's copied rows keep its stride, which GL does not bound: a call that
  would take them past 16 MiB is drawn at once.
- Drawn at once, not copied: a call alone past them, a buffer binding,
  an index buffer and a robust context's calls (whose indexed sub-draws go
  alone).
- A call is copied only when that is cheap: at most 4 rows per index plus 32 (a
  sparse call is drawn from the user's own rows) and 64 KiB of copied bytes.
- Elements whose bytes span more than their stride (overlapping rows) and missing
  user indices are drawn at once too.

Backing off. A client may draw one call a frame. So after 8 open draws in a row
that each copied rows or indices for one call alone, the next 63 calls that would
copy are drawn at once, then merging is tried again. Two events clear the count:

- a draw that took more than one call;
- a second skipped call on the same state within one frame (it would have joined
  the first), which opens again so the rest of such a burst merges.

The copies are the context's, kept for the next open calls.

### Maps beside open calls

Mesa's vbo keeps the buffer of `glBegin` vertices mapped, unsynchronized and
write-only, until its 512 KiB are used (`vertex-buffer-mapped.patch`). It writes the
next vertices past those it has drawn and names them with an explicit flush before
their draw. Mapping the buffer anew for each draw would cost more than the flush.

The open calls record, per vertex buffer, the hull of the bytes their elements
fetch (the DMA's padding of a row included; the bindings of one buffer share one
hull).

A map keeps them open when it keeps the storage (unsynchronized, no whole
discard) and one of these holds:

- they read nothing of the buffer;
- it is write-only and its box is disjoint from every hull on it;
- it is write-only, discards no range and names what it writes with explicit
  flushes. A program that writes a few vertices for each draw may map its whole
  buffer so each time, as Direct3D programs in Wine do. Its promise is that it
  writes no byte an earlier draw reads.

Any other map draws them first. A call joins only if every open transfer of the
buffer is such a map and spares the bytes it adds, by its box or by its explicit
flushes; the opening call is checked at its fetch alone.

When they are drawn, the vertex fetch (elements preparation and emission, the box scan) reads a
buffer beside open transfers only if every transfer on its storage, of any context (the resource
layer lists them per screen), is such a write-only unsynchronized map whose box is disjoint from
the bytes that draw fetches or whose writes are flushed explicitly.

For any other transfer or an overlap the fetch waits, and so does every other read of a mapped buffer
for a draw (indices) and a buffer copy, for both of its buffers: another
thread's transfer, such as a `glBufferSubData` in a shared context, only copies and unmaps. The read
then uses the storage that the unmap left.

The read is refused with `EBUSY` at once when the drawing thread itself has the transfer open, and after
2 s when another thread's is still open (a `glMapBuffer` that the application keeps). A draw refused
so stops its context
([client errors and context stops](frames.md#client-errors-and-context-stops)). A buffer copy
refused so is skipped with a line on stderr, and the context goes on.

So no byte an open or queued draw reads lies in the box of an open transfer, unless that names its
writes with explicit flushes: checked at the map, at each join and at the fetch. An unmap ends a
transfer's claim on its box, and a later map is checked again.

A map that only reads may lie over one that discards nothing and whose writes are
unsynchronized and flushed explicitly. Mesa's feedback and selection read the `glBegin` vertices so.

The `open_map_*`, `open_join_closed_transfer` and `fetch_*` counters count the
kept maps, each refusal by its reason, and the fetches served beside a map of other
bytes or held up. A fetch beside maps that all name their writes is served without a
look at each, and is not counted.

### Constants, flat shading and ownership

The draw marks each borrowed slab buffer with the frame's reserved job sequence.
The submission lists the BOs the PDS can read. Constants from CB0/literals occupy
SECONDARY words from sa1, reserving sa0.

Flat colour uses vertex 2 consistently in INDEXLIST, MTE and DOUTI. The shade
model reaches the primary, secondary and back colours alike. A flat colour
iterates as a colour, because FLATSHADE leaves a plain coordinate iteration
Gouraud (measured: [Dell](../../devices/netbooks/dell-inspiron-1210.md#graphics) flat with the class,
[LOOX](../../devices/umpc/fujitsu-loox-u-c50n.md#graphics) vertex 0 without it).

A vertex a clip generates takes colours the MTE interpolates from the corners'
outputs, and SGX535 has no per-varying flat mode for it. GL 2.1 §2.14.8 flattens
the colours before clipping, so a flat draw whose fragment program reads a
colour gives every corner the provoking vertex's colour inputs instead:

- When the vertex program is created, a dataflow scan of its NIR records the
  inputs the four colour outputs are computed from and those of every other
  output (position, coordinates, fog, point size, clip distances); a branch
  condition counts for both.
- Each sub-draw whose colour inputs of their own (those no other output reads)
  can differ within a primitive is made canonical and drawn in gathered slices:
  every corner fetches its own row for the other inputs and the provoking
  vertex's row (the last of each converted primitive, so GL 2.1 Table 2.12 under
  both conventions) for the colour inputs. Colour inputs that the colours share
  with other outputs take the split program below.

    The unchanged program then computes the provoking colours at every corner,
    back colours included, through the existing coalesced upload; no hardware
    word changes.

- A colour input with stride 0 or a divisor, or bytes equal at every corner of
  every primitive, keeps the draw as it was prepared, merged runs included.
  A sub-draw of at most 64 rows, and no more rows than corners, compares its rows
  directly, in every draw: where all are equal (one glColor for a polygon) it
  needs no list and no entry in the flat cache. Else the CPU scans the corners of
  the canonical list.
- A sub-draw that the clipper leaves whole is drawn as it was prepared too: no
  vertex is generated, and FLATSHADE gives each triangle its provoking vertex's
  colours. The driver finds out from the shape's second draw on, when it is in the
  flat cache: a streamed shape is gathered, an outline as well as a filled one, cut or
  not, which costs less than bounds that serve one draw. So is one whose rows, from
  the lowest to the highest, outnumber its corners.

    The CPU knows it for triangles without user clip planes whose position is a
    matrix of constants times one float input (Mesa's fixed function,
    `ftransform()`, `gl_ModelViewProjectionMatrix * gl_Vertex`;
    `sgx535_vertex_nir_position_matrix`): it bounds the rows' positions by a box
    and by a ball about its centre (a turned wheel's box is far wider than the
    wheel), keeps both with the shape, and takes their least distance from each of
    the six planes. The distance is affine in the position, so it is least at a
    corner of the box and at one point of the ball.

    Each must exceed 1/1024 of the sum of the terms' sizes, far more than the
    rounding of F32 and of the clipper. The bounds are wider than the shape, so a
    shape near a plane can be gathered without need, never the other way round.

    A shape that the clipper may cut pays for this and gains nothing: for the test in
    every draw, and for bounds that are lost with the next write. One that is drawn
    only a few times from the same bytes costs the CPU about a fifth to a quarter
    more. To make the bounds later would only move that to a later draw.
- If the sets share inputs (a positional light, a local viewer, a branch on the
  position), one fetch cannot serve both, and a sub-draw that the clipper may cut
  draws with the split program (`poulsback_vertex_shader_create_split`). That one
  has the program's body twice (`poulsback_nir_split_colours`): the first gives
  the other outputs, the second the colours, which reads the shared inputs from
  elements of their own behind the program's. So its two sets are disjoint, and
  the draw goes as above. The compiler joins what both bodies compute alike, such
  as a product of uniforms.

    The clip test above comes first here, from the shape's first draw on and for a
    streamed shape too, as it is cheaper than a longer program. A sub-draw of
    triangles that it finds whole, and one whose shared inputs cannot differ
    within a primitive, keep the program. Lines are not tested, so all of them are
    split. A sub-draw to split goes alone, and those between two of them go together.

    The split program is made at the first draw that needs it, from the shader,
    which the state object keeps only for such programs. Where it is refused (more
    than 32 inputs, or a body that does not fit twice), the program draws without the
    test, and what the colours of a cut primitive take from the shared inputs is
    interpolated.
- A polygon of more than 21,847 corners whose front and back faces have different
  polygon modes, neither culled, keeps its own rows: its outline's list names 65,536 rows and cannot be
  split. The colours of its cut corners are interpolated.
- Points have one corner and are not cut: they keep their plan.
- The scan, the canonical list and the gathered rows depend only on the draw's
  shape and the bytes of its buffers, so the context keeps them per shape (the
  flat cache): a display list's or a static buffer object's corners are scanned
  once, and from the shape's second draw on its canonical list and gathered rows
  are kept (at most 4 MiB of lists and 8 MiB of rows per context, the rows in a
  buffer of their own).

    An entry stays valid while every buffer it reads keeps its CPU write count
    (the GPU only reads buffers); a buffer that is mapped, user memory and a
    robust context's copied indices are never kept.

    Entries name buffers by their resource serials and hold no reference, so a
    deleted buffer's storage goes at once; a write makes the buffer's entries
    stale and the next miss gives them up.

    A shape has one entry for each set of inputs that a program's colours read by
    themselves and share with other outputs, since the rows depend on both; the
    program and its split one use the same. Past 64 entries the least recently
    drawn goes first, so a frame that cycles through more flat shapes than that
    gets no hits.

[test_flat_inputs.c](../../../src/gallium/mesa/poulsback/tests/test_flat_inputs.c)
checks the scan and the split program's outputs,
[test_flat_colours.c](../../../src/gallium/mesa/poulsback/tests/test_flat_colours.c)
which draws take it,
[test_vertex_primitives.c](../../../src/gallium/mesa/poulsback/tests/test_vertex_primitives.c)
the corner rows and
[test_flat_cache.c](../../../src/gallium/mesa/poulsback/tests/test_flat_cache.c)
the cache against the same draws without it.

Every other four-dword varying a fragment program iterates at vertex 2
takes the class too, in a draw of filled triangles on both faces (a line's last
vertex is 1 and a sprite has one, so lines, points, polygon-mode outlines and a
pair's outlined face keep their words). That is a flat one, and, in a program
without derivatives, a smooth texture coordinate (TEX0-7), fog coordinate or
generic varying when:

- every component its vertex-program output writes is the same on every vertex
  (`poulsback_vertex_shader_invariant`: NIR's divergence analysis finds no
  input, vertex id or per-vertex memory in it, and the last store of each
  component decides).

    The loop rule is program-wide: in a program with a loop whose break or
    continue differs by vertex, no value carried in a register counts as
    invariant, related to that loop or not; a value made inside such a loop and
    stored past it counts as varying;

- no texture read takes it as a source;
- its slot holds no guest (a one-component fog or generic varying the adapter
  iterates in a dword the slot's own varying does not read, for a program that
  needs more than ten slots: the guest's own output fills that dword and can
  differ by vertex).

Such a value is GL's on every vertex the vertex program shades, so the provoking
vertex and the shade model do not matter; it iterates flat so the interpolator's
rounding does not reach it.

A vertex the clipper generates holds it only to the clipper's rounding (1 ULP is
accepted there).

That a flat colour-class iteration (FLATSHADE vertex 2 with USECOLFLOAT) is
exact in a draw whose MTE shade is Gouraud is the hypothesis
[HW-RASTER-H003](../../re/register.md#hw-raster-h003).

An invariance probe (values below 0 and above 1, full mantissas, w other than 1,
a clipped triangle) passed on the
[Dell](../../devices/netbooks/dell-inspiron-1210.md#graphics) and the
[Q550](../../devices/tablets/fujitsu-stylistic-q550.md#graphics) with a different form
of the routing. Not measured: this form on any device, and any form on the LOOX
(which shows vertex 0 for a plain coordinate above) and the VAIO P.

A varying of one or two components keeps its form.

The class follows the word, not the routing: every four-dword input iterated at
vertex 2 takes it, so a flat input the program already has (a varying Mesa made
flat because it is convergent, a flat secondary or back colour in a smooth draw)
takes it too, in programs with derivatives as well.

That holds while every flat input is convergent or a colour: GLSL 1.20 and
OpenGL ES 2.0 have no `flat` qualifier and no integer varyings.

The SGX545 has flat colours only and routes nothing. Mesa's linker makes every varying flat, of any
size, whose value depends on uniforms and constants alone, and the compiler gives it back its smooth
iteration there. Its value is then the interpolator's: with one number on all three vertices it was
up to 3 units of the last place off where w was 1 everywhere, up to 11 with w from 0.3 to 97, and up
to 15 in a net of small triangles (measured on the
[Q552](../../devices/tablets/fujitsu-stylistic-q552.md#graphics)). So `==` between such a varying and
the uniform it came from fails in many pixels, as OpenGL allows. `int(v + 0.5)` is right in each of
them: Mesa leaves it in the fragment program. `floor(v + 0.5) == n` is not: Mesa's linker moves the
`floor` into the vertex program, and the whole number is what is iterated.

Exposing GLSL 1.30 or OpenGL ES 3.0 first needs the provoking vertex of a user
`flat` varying under the INDEXLIST's smooth flat field and its integer bit
patterns proven on this word. util_blitter then copies through TXF, in texels, and the
raster-only copies ([frames.md](frames.md#raster-only-utility-frames)) take
normalized coordinates alone.

Owners:

- [Vertex programs](../compiler/vertex.md#vertex-programs) owns ALU and lowering
  limits.
- [Hardware](../../re/register.md#varyings-fragment-programs-and-depth) owns
  vertex, requester and clipping contracts.
- [Tests](../../development/tests.md#graphics-apis) owns fixture selection and
  its scope.

## User clip planes

User clip planes are lowered into the vertex program and emitted as extra vertex
output dwords that set the MTE's plane flags.

The screen reports `clip_planes` 0, so st lowers each enabled plane into the
vertex program (`nir_lower_clip_vs`): one `CLIP_DIST` component per plane in GL's
order, at most six.

- Fixed-function and ARB programs test their clip-space planes against the
  position.
- A GLSL vertex shader tests its eye planes against `gl_ClipVertex`.
- The driver sees only the distances, and `set_clip_state` is never called.

Vertex link. The vertex link (`sgx535_vertex_nir_link_clip`'s `clip_planes` mask, the
rasterizer's `clip_plane_enable`) adds one dword per enabled plane after the texture coordinates
and the point size, in plane order. On SGX545 the point size stands behind them.

Each is an `fdpc.rpt2`: the dot product that also sets the MTE's flag of that plane (FDP word 0
bit 14 and the plane in bits 17:15).

The repeat is at least two and its sum lands one dword after the destination named, so the
instruction names the dword before the plane's. An SGX545 program has `fdpc.rpt4`, whose sum lands
three dwords after it.

Output selects. The draw's output selects
(`poulsback_frame_gpu_draw.clip_planes`) set PLANE0 to PLANEK-1 (word 0 bits
7:0), count the dwords in VTXSIZE (bits 30:24, on SGX545 23:16) and are sent even without texture
coordinates or points.

Refusals:

- A shader that does not write an enabled plane's distance has no program for the
  draw.
- On GMA 600, one of more than 44 vertex dwords has none either (skipped as "program for
  the elements"), and so has one on SGX545 whose texture coordinates leave
  [no output size](../../hardware/3d.md#draws-of-the-sgx545) for the planes.

A draw without planes has none of these words.

Not measured on GMA 500 and GMA 600: whether the MTE keeps the side of a plane where the distance is
not negative, and how it cuts points and lines. The SGX545 keeps that side, cuts lines, and draws a
point whole or not at all.

## Polygon mode

This section covers `glPolygonMode` LINE and POINT faces: when the filled path is
kept, how edge lists are built, which face-mode pairs are supported, polygon offset, and the refusals.

### Culled non-fill faces

If single-face culling removes a non-fill face and the surviving face is FILL,
the draw uses the ordinary filled-triangle path with the original cull mode. The
culled face has no fragments, so its polygon mode has no effect; no outline
object or edge-index list is sent.

### Edge lists

A remaining triangle, strip, fan, quad or quad strip draw with LINE or POINT on either face keeps
the vertices and vertex program.

- Each edge-list triangle carries three indices and a fourth short selecting its
  visible edges.
- A quad, or each quad of a strip, split into triangles keeps its outside edges and hides the
  diagonal.
  Both triangles use vertex 3 as the provoking vertex.
- For a polygon the boundary flags also hide diagonals across slices.

[Polygon outlines](../../re/register.md#hw-raster-005--polygon-mode-outlines).

Under a bottom-up viewport (Sy > 0, an FBO's) an SGX535 reads each flag bit
one edge back, so every flag moves up one bit (bit 10 to 8; `0x0700` unchanged).
An SGX545 reads the bits there as they are, and the list keeps them.

ISPA's object is LINETRI with the line width or POINTTRI with the point size
(rounded, 1 to 16 pixels, ISPA 31:28).

The index plan writes the flags after its conversion and rebase, in cached memory
before the list goes into the stream (never the shared sequence or the
application's buffer). It counts, bounds and
slices only vertex indices (a slice keeps a quad's pair whole).

Edge flags. GL has them for separate triangles, quads and polygons
(`poulsback_edge_flags_apply`): every edge of a strip or a fan is a boundary, whatever
the flags say. With LINE faces, or LINE beside FILL, a direct per-vertex edge input is read from
its validated CPU buffer while the index list is formed; its original index and
draw bias survive conversion, rebasing and slicing. Flags that a program computes, and
flags with a POINT face, are refused.

### Face-mode pairs

A draw whose two faces have the same mode sends one list with one object, but for some with
[two stencil references](#pairs-for-two-stencil-references). One whose faces differ goes out in one
of two ways (`polygon_pair`), for every triangle, quad and polygon primitive:

| Route | When |
| --- | --- |
| One list with a two-sided object, each face's own | LINE beside FILL, except on `GL_POLYGON`; POINT beside another mode on separate triangles and quads with point size and line width both one. Each only in a window with a CCW front face, without stencil and without polygon offset on either face. |
| An ordered pair for each primitive: the front face's object with the back culled, then the back face's with the front culled | Every other draw. |

Each half of a pair is the draw that its face alone would be: with that draw's cull word, stencil,
offset, width and size. So a pair costs two hardware draws a primitive, and two primitives never
change places. Not measured: a two-sided object with stencil, with the other cull words, or with
wider points and lines.

LINE faces with smooth-line state draw aliased, as do ordinary smooth lines.

For equal modes, the same outline object and indices carry the filled draw's cull
word, which st's `front_ccw` alone selects. So a CW front face or a bottom-up FBO
sends the CCW window front's other-face word, and stencil adds the unculled
draw's ISPC words.

The cull applies per fan triangle, while GL culls a polygon by its whole area.
Hypothesis: a culled LINE polygon with collinear vertices (a zero-area fan
triangle) keeps the same boundary edges as without culling.

### Pairs for two stencil references

A program that discards, tests alpha or writes depth feeds back one stencil reference, value mask
and write mask. Where the faces differ in one of these, the backend declines one list for both
(`poulsback_two_references`), and the call is drawn again as the ordered pair above
(`faces_apart`): for each triangle the front face with the back culled, then the back face with the
front culled. Each half has its own face's stencil state for both faces
(`poulsback_fragment_one_face`), so its words are those of a culled draw under a one-sided stencil
test.

- A draw whose other face is culled anyway needs no pair: it is one list with the state of the face
  that it has. Nor do points and lines, which GL gives the front face's state: every draw of them
  under a stencil test has it for both faces.
- A pair costs two hardware draws a triangle, and the faces' order stays. An alpha test that always
  passes is no test, so its draw stays one list, as does that of any program that does not decide
  on its pixel.
- The two halves' constants differ in the feedback words alone.

Faces that differ in function or operations alone need no pair: one set of feedback words holds
both faces', and the program's visibility test has the
[option for two faces](../compiler/fragment.md#stencil-operations-of-two-faces). The packed state
sets the key's `two_sided` for it, whichever faces a triangle draw has: the words hold a culled face's
state too, and the face that is drawn may be the second one in them. In a window that is so for the
ordinary counter-clockwise front with its back faces culled.

### Polygon offset in polygon mode

- Equal LINE/LINE and POINT/POINT modes take their matching line or point polygon
  offset.
- Independent points and lines do not take polygon offset.
- Faces that differ, with the offset on for either mode or both, are an ordered pair, each face
  with its own offset.
- An offset that is on for a mode that neither face has changes nothing, and its values are
  not looked at.

For a pair, both faces are reserved together, including preservation and
helper work, before either is appended. A pair whose first face the frame writer refuses is
[skipped](#a-draw-the-frame-writer-refuses); a second face that fails would leave the first in the
frame, so it stops the context, whose frame is never submitted. A polygon's entire fan and a quad's
two triangles stay together.

Not measured: the combined EDGETRIS and uniform FILL route. The single-face cull,
mixed-object and equal-outline-offset cases cover its components only.

### Culling with unequal faces

A filled face beside a culled LINE/POINT one is drawn as any filled one. Culling
of unequal faces with a surviving LINE/POINT face is refused, and GL never sends
it: st gives a face that GL culls the surviving face's mode, and a constant false
edge flag culls only faces that are not FILL. When
both faces are culled, the triangle draw is a no-op, including Mesa's
constant-false edge flag lowering.

Not measured: frustum-clipped outlines, in particular whether the clip boundary
is drawn.

### Refusals

Refused by name (the draw is skipped):

- a mode other than FILL, LINE and POINT;
- per-vertex edge flags on triangles, quads or polygons with a POINT face, or other than a
  direct scalar vertex input in R8_UNORM, R8_USCALED or R32_FLOAT;
- a POINT face with the program's point size or a sprite coordinate;
- a LINE face with stippled lines;
- user clip planes;
- polygon stipple where one face is FILL and the other is not (with two LINE or POINT faces the
  pattern does not apply);
- line or point offset with a clamp or a factor or units that are not finite.

### A draw the frame writer refuses

The preparation reserves the room a draw needs, so the frame writer is not expected to refuse the
draw itself ([writer limits](frames.md#writer-limits)). If it still refuses a single draw, or the
first face of a [pair](#face-mode-pairs), or the object that counts for a draw behind it
(`-EOPNOTSUPP`), that draw is skipped like the ones above, as `the frame writer's refusal`. The
causes: its reservation is missing; the TA window, the PDS area, the BO list or the code chunks are
full; the shape is not the draw's; or a program's PDS program or task has no encoding.

- The writer leaves the frame as it was before the draw. The frame keeps its other draws and its
  clear or load, with the helper objects made for the draw; a frame that has nothing else still
  ends with that clear or load.
- The job does not list the draw's buffers and textures. The context holds the textures until the
  frame ends only when the operation also began the frame with a load draw, which samples through
  the same capture.
- A [covering first draw](frames.md#covering-first-draw) spared the load. Without it the target's
  old colour would be lost, so the frame, which holds nothing else, is dropped, and the next draw's
  frame loads.
- An active occlusion query takes no counter for the draw and counts nothing.
- A draw made in slices or bands ends there: the parts before the refused one stay drawn.
- The line on stderr comes once per context, whatever programs meet the refusal. The writer's own
  `refused (ERRNO) in FUNCTION:LINE` names the place.

Any other error of the draw stops the context, the GPU's loss (`-EIO`) included. So does the
writer's refusal of a load, a clear's or mask's object, a preparation or the whole frame: without it
the frame would show something else than was asked. If it refuses only the second face of a pair, or
only the draw behind the object that counts for it, the first is in the frame already, and the
context stops, too. Mesa sends no such pair:

- Both halves have the same vertices, indices, vertex program and constants, so what the writer asks
  of those it has asked of the first.
- One reservation holds the programs, buffers and memory of both, and both objects are looked up
  before the first is written.
- The pixel state is each half's own. Its iterations, registers and constants are within the limits
  that the compiler keeps, which are the writer's. The outputs that it reads are named from the
  inputs of the same fragment shader, and `GL_FLAT` changes the colours in both together and no
  other coordinate.
- What the core has no words for, a texture's form included, is refused by name before the frame is
  asked for either half.

## Fragment state and blits

This section covers the per-draw fragment state the structured backend connects,
three alpha-test and stencil special cases, viewport and scissor handling, and
the `pipe->blit` paths.

### Connected state

For GPU-shaded draws accepted by `poulsback_fragment.c`, the structured backend
connects:

- per-draw depth functions/write masks;
- Z24S8 stencil and two-sided stencil;
- culling;
- polygon offset: GL's factor and units, any finite values, on SGX535 each truncated toward
  zero and clamped to −16…15 (a factor below 1 in size is 0); every unit, with its
  fraction, also moves the depth in the draw's viewport words by one step of the depth buffer
  ([depth storage](../../hardware/3d.md#isp-and-depth-storage)); no offset clamp. On SGX545 the
  factor goes as it is, units count in 64ths, any smaller part as a whole one, and the
  viewport moves nothing. The frame's
  first offset is in its registers, another one is an object before the draw
  ([words](../../hardware/3d.md#raster-state-words)); a draw with the first one's numbers sends none
  while they hold.

Linked output variants supply blending, colour masks, logic operations, alpha
tests, discard and depth feedback within the
[compiler's limits](../compiler/fragment.md#fragment-backend).

Dual-source and advanced blending, alpha to coverage and alpha to one refuse.
Multisampling over a target of one declared sample draws as without it; over any
other target it refuses.

Each pass binds one colour target. GL_FRONT_AND_BACK replays the draw once per
target and uses blend state slot zero for each pass:

- Both passes meet the depth and stencil from before the draw. A draw that only tests them reads the
  attachment in both. For one that writes them the first pass has a copy of the attachment
  (`fanout_depth`, made by a blit: Z24S8 by the CPU, which waits for the frames before it, Z24X8 and
  Z16 by a GPU draw), and the second writes the attachment itself. Both write the same values, so
  the copy serves the next such draw too, until something else may have written the attachment: a
  clear, a map, a blit, another framebuffer, a flush, or a pass that was skipped or dropped. Another
  context's writes show in the attachment's write count (`poulsback_resource_depth_writes`). So such
  a draw costs two frames, and the first one after each of these a copy of the depth. When the copy
  is refused or dropped, the draw is skipped by name in both buffers.
- A window over 2048 has no copy of its depth: there a draw that writes depth or stencil is refused.
- Only the first pass contributes to an occlusion query.

`GL_NONE` on a window without a depth buffer leaves nothing to draw into: draws and clears end
there, uncounted. Under an occlusion query, which would count their samples, a draw is refused.

A two-phase visibility test feeds back one stencil reference, value mask and write mask, except in
the stencil variant below that tests the face. A draw whose faces differ in them beside a discard,
an alpha test or a depth output is a [pair for each primitive](#pairs-for-two-stencil-references).

A program with derivatives draws on every target and in every state like another; only a
[sampling form](../compiler/fragment.md#derivatives-with-sampling) can refuse its draw.

### Alpha tests that always pass

An alpha test that passes for every pixel is no test. That is the case:

- when the function is ALWAYS, whatever the alpha; or
- when the program's alpha is 1.0 and the function passes 255 against the 8-bit
  reference.

The program's alpha is 1.0 per `sgx535_fs_alpha_one`: one alpha output outside
flow, from the constant 1.0, texel channels its view reads as 1, an RGB texture's
alpha outside a border read, and float uniforms whose dword is 1.0 in the draw's
constant buffer, Mesa's current colour under GL_REPLACE of an RGB texture,
through a [0, 1] clamp, moves, products and selects.

Such a draw takes the words of the same draw with the test off: an opaque or
blended single-phase object (pass type 0 or 1) instead of the punch-through one
(pass type 4 or 2) with its ZABS issue, `pcoeff`, `atst8` and second phase.

Under any other function, any other alpha source keeps the test.

### More room for constants

A program is compiled at its creation for textures that the unit reads by itself and for an
epilogue of three constant words. A draw can want more beside the program's own: sizes for a wrap or
a clamp in USE, three words for each level of a texture whose sides are not powers of two, five
words for a stencil update of two faces under a constant blend colour. When they do not fit, the
backend refuses the draw's body ("constants") or its link ("constants for the epilogue").

The context then makes the program again from its NIR (`room_make`), with uniforms read from
the [draw's copy](../compiler/fragment.md#bodies-with-too-many-uniforms) and
[literals made where they are read](../compiler/fragment.md#bodies-with-too-many-literals). For an
epilogue that is until the longest one fits. For textures, or if that was too little, it is until 32
words more are free, and at last with all of them. A new program that draws takes the place of the
old one, for this draw and every later one. If none draws, the old one stays for the draws that it
does (`rooms_settle`), and the last new one is kept beside it: a later draw that finds no room asks
it, without a compile. A value's [variant](#uniform-value-variants) is tried first: it may read less
and fit as it is. When there is no memory for a new program, the draw is skipped and the next one
tries again.

A variant with too few words is made again in the same way (`fold_room_make`) only where no form of
the program draws: one too long, or refused at its creation, may have a variant that is short enough.
Where the program draws, the variant stands aside for the key (`aside`), and later draws take the
program at once. A state that the program refuses brings the variant back as it was.

The [stipple variants](#the-stipple-variant), the one with sprite coordinates and the one without
an if [round its loops](#stencil-writes-under-a-cut-draw-mask) are made again in the same way. Each
of these programs counts its own tries (`room`), and the sprites' count starts anew with another set
of replaced coordinates.

- A program whose draws all fit costs nothing: no compile, and only a refused draw asks for room.
- One that does not is compiled up to three times more, in the frame of its first such draw, and so
  is each variant that is made again. Each
  vec4 read from the copy costs a fetch per pixel, and each read of a literal that moved an
  instruction, also in draws that would fit.
- The new program keeps every projector, also one that the arrays make 1.
- When the textures alone want more than the words there are, or a
  [stencil write](#stencil-writes-under-a-cut-draw-mask) beside them does, the draw is skipped. After
  those tries neither the program nor the variant is made again.

How to check: `poulsback-uniform-variants` (programs and variants made again, where the program draws
and where it does not) and `poulsback-stencil-scissor`.

### Blends that give the source

Where the program's alpha is 1.0 by the same rule, a blend whose halves both add
the source times ONE or SRC_ALPHA and the target times ZERO or
ONE_MINUS_SRC_ALPHA stores the source. Such a draw takes the words of the same
draw with blending off: an opaque object (pass type 0), so hidden surface removal
drops what it covers, and the program without the blend's `sop2`. A
discard keeps its punch-through object (pass type 4).

Every other factor pair or equation keeps the blend, as does an alpha that
is not known to be 1.0: a varying, a texel's own, a border read, a uniform with
another value. The frame's load of the target is decided from the API's blend state and does
not change. How to check: `poulsback-blitter-shaders`
(every factor pair and equation against GL's arithmetic).

### Translucent alpha tests

An alpha test of filled triangles that stays and changes colour only
(`poulsback_fragment_alpha_translucent`) sets the epilogue key's
`alpha_translucent`. "Changes colour only" means: no depth test or ALWAYS without
a depth write, no stencil test, no occlusion query counter.

An unblended draw without a logic op, discard or `gl_FragDepth` is then a
single-phase translucent object (pass type 1) whose `atst8` feeds nothing back
and whose failing pixels store the target unchanged
([epilogues](../compiler/fragment.md#fragment-backend)).

A 2D overlay of alpha-tested quads (a game HUD) saves the ISP feedback round trip,
`pcoeff` and the ZABS issue per pixel. Any other state keeps the punch-through
object.

### Stencil writes under a cut draw mask

A draw that writes the stencil (a test on, a write mask and an operation other
than KEEP) under a viewport or an enabled scissor smaller than the target takes
the stencil punch-through variant of the ISP's stencil-update erratum
([epilogues](../compiler/fragment.md#fragment-backend),
[HW-SHADER-015](../../re/register.md#hw-shader-015--stencil-updates-under-a-cut-draw-mask)).
Its key's `stencil_pt` selects an opaque, blended or no-colour pixel program with
a visibility phase and ISPA (and BF-ISPA) pass type 4 or 2.

Faces:

- A visibility test feeds back one stencil reference, value mask and write mask.
- Faces that differ in any of them also set the key's `two_face`, and the program
  tests the face and feeds back each face's own set.

Other draws under this rule:

- A draw under an occlusion query that writes no colour is the same translucent
  object (its tag is written, and the key's `keep_tag` changes nothing).
- A point or line draw takes the variant by the same rule, with the front face's
  state for both faces: the register of the face test is undefined for it.

The plain program is kept by a draw that:

- reads the stencil only, writes none of it, has no test or covers the target;
- has a body that already discards, tests alpha or writes depth.

A draw never keeps it for want of a place for the variant, as the plain program writes the stencil
outside the mask:

- A program with a per-pixel guard round its loops has no second phase. Its draws that write stencil,
  also over the whole target, as they may go in bands that cut the mask, and those with an alpha test
  take another form of the program with the guard
  [inside the loops](../compiler/fragment.md#a-guard-as-a-loops-first-exit), made at the first of
  them (`unguarded_prepare`). A draw of point sprites that needs the second phase is refused with
  such a program, over the whole target only when it goes in bands.
- A program that uses the frame's twelve iterations draws with a body that keeps one free.
- One that leaves the variant too few constants is made again
  [with more room](#more-room-for-constants) for them. When that does not help, the draw is refused:
  "constants for the stencil workaround of a cut draw mask".
- Without room for the variant's words or temporaries the draw is refused: "no room for the stencil
  workaround of a cut draw mask".

Behind a per-pixel loop the plain program is refused when it writes stencil and reads the target for
a blend or a logic op, unless it discards, tests alpha or writes depth ([per-pixel
flow](../compiler/fragment.md#uniform-and-per-pixel-control-flow)).

A body that discards, tests alpha or writes depth does not test the face: where the faces differ in
reference or masks, its draw is a [pair for each primitive](#pairs-for-two-stencil-references).

### Varyings, viewport and scissor

Varyings may be smooth or flat. Flat ones take the triangle's last vertex, the
first one under `flatshade_first` (its indices rotated).

Draw masks:

- Scissor changes emit draw-mask objects before the affected draw.
- Normal draws use the viewport intersected with the framebuffer and optional
  scissor, including scissor-disabled subviewports. Wide points and lines reach
  [past the viewport](#wide-points-and-lines-at-the-viewports-edge).
- Bounds use the pipe target orientation; odd integer GL viewport dimensions
  retain their pixel edges.
- Outside [its box](#the-box-of-a-draw-mask) a cut leaves every pixel set.
- Stencil initialization restores the whole-target mask.
- An explicit clear rectangle retains the current mask when entirely contained in
  it; otherwise it restores the whole-target mask.
- A following draw restores its own viewport/scissor rectangle as needed.

The cache describes successfully appended mask objects, including an accepted
old-mask clear before a failed new set.

Backend draws also accept a positive-Y FBO viewport and nondefault depth range,
and a viewport extending past the target: the hardware has the whole viewport and
the mask cuts it, unless it reaches [past the vertex range](#viewports-past-the-vertex-range).
A viewport that misses the target refuses.

### The box of a draw mask

A mask object costs the ISP a pass over its pixels, and an application that draws small pictures into a
large target enters and leaves a cut for each. What a draw can reach is bounded: the hardware clips it
[a quarter of the viewport's size outside it](../../hardware/3d.md#geometry-and-raster-conventions), and a
wide point or line has half its size past its centre. So a cut clears a box (`mask_box`) and not the
target. Inside the box only the cut's pixels are set, outside it all are.

| Step | Mask objects |
| --- | --- |
| Into a cut | The box is cleared, the cut set. The box is the clip band of GL's viewport and 16 pixels, the largest size of a point or line, on every side (`mask_reach`), or the target when that is more than half of it. A scissor does not make it smaller |
| To another cut whose viewport reaches no farther | The old cut is cleared, the new one set; the box stays. So it is for bands and scissors, and for wide points and lines, whose [own viewport](#wide-points-and-lines-at-the-viewports-edge) reaches less far than GL's |
| To a viewport that reaches past the box | The box grows to the rectangle round both. What it grows by is cleared, in up to four objects, and the cut is moved as before, or stays when it is the same |
| Out of the cut, also for a stencil setup | The box is set |

Every pixel of the last box is cleared once and set at most once, so within one job no order of
viewports and scissors costs more mask pixels than a box over the whole target would. A box that grows
costs up to four objects more, and these fill the job's memory sooner; the next job begins with the
whole target set. `poulsback-viewport-mask` compares the costs of random orders, and `mask_objects` and
`mask_pixels` count them in a program ([metrics](../../development/diagnostics.md#run-metrics)).

### Wide points and lines at the viewport's edge

OpenGL clips a point by its centre and a line by its centre line. The pixels that a wide one then has
outside the viewport are drawn, and only the scissor and the target cut them. The hardware clips
[a quarter of the viewport's size outside it](../../hardware/3d.md#geometry-and-raster-conventions), so
the draw mask cannot simply leave the viewport out: it would show the points and the parts of lines
that OpenGL removes. `range_draw` changes both for points and lines of more than one pixel:

- The hardware gets a smaller viewport (`sent_viewport`) whose clip band is GL's viewport and 1/16
  pixel, and the program that places the vertices for it, as
  [past the vertex range](#viewports-past-the-vertex-range). With the sixteenth a line keeps its last
  pixel, which an [end on the pixel's edge](../../hardware/3d.md#ends-of-lines) would lose, and a
  centre on the viewport's edge stays. A line can have one column or row of pixels more than GL's
  there.
- The mask is the scissor's part of the viewport grown on every side by half the size and one pixel
  (`shape_reach`; by half of 16 where the program writes the size). All that remains after the clip
  lies in it. The stencil workaround, bands, loop budgets and the frame's use follow this mask.

GL's viewport and its mask stay where they cost less or are right:

- where the grown mask is the same: the viewport covers the target, or the scissor lies inside it;
- in OpenGL ES 2.0 (`point_line_tri_clip`), which clips points and lines in depth alone and lets the
  viewport cut their pixels;
- for outlines of polygon mode LINE and POINT, whose pixels the viewport's edge still cuts: a clip at
  the viewport would move their hidden edges ([limits](../../using/limits.md));
- in a wide window, whose stage is placed by the viewport;
- for a program without room for the four factors, or that does not link with them (its draw is then
  prepared again, and its box and bias metrics count twice).

A change between such a shape and a triangle under one viewport changes the mask: two mask objects.
A triangle needs GL's own mask, as the hardware clips it a quarter of the size outside the viewport;
an application that sorts its draws by kind pays the change once.
Points and lines take at most four vertex instructions and four constants more. A triangle under a
viewport that covers the target tests nothing for this (`viewport_apart`).

Measured on GMA 500 and GMA 600: the hardware
[removes a point by its centre](../../hardware/3d.md#geometry-and-raster-conventions) at the clip band,
and lines of 9 pixels along a side of the viewport, over a side and over a corner have the pixels
described here. `poulsback-viewport-range` compares the sent viewport, the factors and the mask with
GL's.

### Viewports past the vertex range

GL bounds a viewport's size, not where it lies, and the SGX535 holds a vertex only at frame pixels
-1024 to 3071 ([why](frames.md#why-the-origin-stays)): past them it moves the vertex and not its
varyings. The MTE clips x and y at [1.5 times the viewport's half
size](../../hardware/3d.md#geometry-and-raster-conventions), so a vertex can lie a
quarter of the viewport's size outside it. A viewport whose clip band leaves the range
(`viewport_past`: one of 2048 pixels that begins left of -512 or right of 511) is drawn by the part
of its band inside the range (`range_draw`):

- The hardware gets a viewport (`sent_viewport`) whose clip band is the whole viewport's band inside
  the range. All of the target that the whole viewport covers lies in it, and the draw mask is made
  from the whole viewport. A side of the band inside the range stays where it is, outside the
  viewport, and one at the range's edge lies 1024 pixels outside every target: the edges which the
  clip gives an outline do not show.
- The vertex program places the vertices for it: x becomes a x + b w, and y as well
  (`sgx535_vertex_nir_narrow`), with the four factors as draw constants (`SGX535_VERTEX_NARROW`). z,
  w and the varyings stay, so the clipper cuts a primitive at the range's edge, varyings included.
- The program is made at the shader's first such draw and kept beside it
  (`poulsback_vertex_shader_narrowed`): at most four instructions and four constants more. A program
  without room for the constants reads the factors as one input more, a vertex element with stride
  0; GL binds at most half of the inputs there are. A program without room for the instructions, or
  that does not link with them, skips the draw by name.
- The clipper cuts more than the view volume, so a flat shape inside it counts as cut
  ([flat shading](#constants-flat-shading-and-ownership)).

In a wide window the range is the stage's. A draw whose vertices place or tile the stage has them in
the range and keeps the whole viewport.

[test_viewport_range.c](../../../src/gallium/mesa/poulsback/tests/test_viewport_range.c) compares
where the viewport words and the constants together put a point with GL's viewport.

### Blits

`pipe->blit` has three paths:

| Blit | Path |
| --- | --- |
| Mesa DRI3 buffer preservation: an unscaled whole-pixel copy between matching colour formats (or within one image), inside both images, with no scissor, swizzle, window rectangles or blending | Submits the open frame first when it writes or samples either image (else the frame stays open behind the copy), then issues `SUBMIT_2D`, ordered by the context and `dma_resv`, without a CPU copy. |
| A copy that involves a texture in EMGD's layouts | Goes through the CPU. One from or into another image that is a twiddled [square](resources.md#drawn-squares) takes the path of the next row, as the CPU would wait for the job that drew the square. But a job loads and stores the whole of a level in these layouts. So a copy into one of them that covers less than a quarter of the level stays with the CPU, also where the destination is a square that is still rows, and so does any copy into a volume. A blit into a quarter or more of a square that is still rows twiddles it first. A smaller one leaves the rows, where a job loads only the tiles that it touches. |
| Any other blit (scaled, flipped, converting, of a level) | Mesa's `util_blitter` on the context's own state objects, with every state it binds saved and restored. Where its draw has no form for the source or the destination, or was refused, the CPU copies ([CPU routes](index.md#cpu-routes)) or the blit is skipped. |

A copy whose draw writes every texel of its destination level opaquely begins its frame cleared,
as a mipmap level's does, instead of with the load draw. That requires one single-sampled colour
layer, the whole level, every stored channel in the mask, no scissor, blend, swizzle, window
rectangle or render condition, and a source of its own; the source box may run the other way up.

A cleared frame its draw does not join is dropped, so the level keeps what it held.

The blitter's TGSI shaders become NIR (`poulsback_nir_from_tgsi`: `tgsi_to_nir`,
then fragment IO as intrinsics, noperspective as smooth for its w = 1
rectangles).

A blit no path takes is skipped with one line, and the context goes on. A 2D copy
refused before submission (its form, capacity or an open map) goes to
`util_blitter`; any other error of that copy stops the context.

## Polygon stipple

`poly_stipple_enable` is served for filled triangle, quad and polygon draws, with the
depth test on or off; lines and points ignore it, as GL does. The screen sets
`caps.polygon_stipple`, so st/mesa passes the state on and makes no stipple
variant of its own.

### The stipple variant

The draw's fragment program gets a variant (`poulsback_nir_stipple_fragment`), which
reads a 32×32 A8 pattern texture at `gl_FragCoord.xy / 32` and discards where the
texel is 255.

- The variant is made at the first stippled draw of a program, from its NIR.
- It uses the lowest sampler unit below `POULSBACK_FRAME_FRAGMENT_TEXTURES` that the
  program does not read (`poulsback_nir_stipple_unit`; of an array of samplers every
  element counts as read). A program that reads all 8 units GL reports leaves the ninth.
- The unit has no binding of st's, so the draw captures the pattern texture
  directly (`poulsback_context_stipple_capture`: nearest, repeating, one level,
  the twiddled form the backend already reads).
- It counts the pattern with the program's own textures against the same limits.

Skip names:

| Case | Skipped as |
| --- | --- |
| A program that reads all `POULSBACK_FRAME_FRAGMENT_TEXTURES` | "polygon stipple sampler" |
| One the backend refuses with the extra read and discard | "polygon stipple: " and its reason |
| A texture that cannot be made or written | "polygon stipple texture" |

### Depth

A stippled polygon draw with the depth test on is drawn through the variant like
any other discard program, depth test and write mask included, whatever the depth
function and stencil state; the depth state refuses nothing.

The variant's survivors store their own depth; fragments the pattern kills store
nothing.

A polygon is skipped under one of the names above or under the backend's link
reason, or drawn through the variant, never drawn unstippled. A draw without the
flag, of lines and points, or of polygons in mode LINE or POINT runs the unchanged
program.

### Cost

Cost per stippled fragment, from the backend's words on small programs:

- 11 USE instructions (the window position, the pattern read and the discard);
- for a program with no texture read of its own, three more temporaries;
- with a texture read of its own the temporaries are unchanged.

The discard is the backend's ordinary one (`SGX535_FS_KILL`,
[compiler](../compiler/fragment.md#fragment-backend)).

### Pattern upload and orientation

`set_polygon_stipple` keeps the 32 rows st sends (Gallium's window rows, row 0 at
the top, bit 31 the leftmost column).

The texture is written at a stippled draw, before the frame opens (a write
flushes a frame that samples the old pattern), and again only when the pattern
or the framebuffer height modulo 32 changed or a [stippled line](#line-stipple) had
the texture in between.

The backend delivers `gl_FragCoord` with y up (height − row − ½) and x at pixel
centres, which the variant reads at texel (x, y) mod 32. So texel row T holds the
pattern's row (height − 1 − T) mod 32.

st sends the pattern only when GL's pattern changes, not when the window is
resized or another framebuffer is bound (`st_update_polygon_stipple`). As in
every Gallium driver, a resize that changes the height modulo 32 without a new
pattern keeps the old rotation.

## Line stipple

GL 2.1 (3.4.2) counts the fragments of a line from its start and discards those whose
bit of the 16-bit pattern is clear, `factor` fragments to a bit. The count starts again
at `glBegin` and at each separate line, and runs on through a strip and a loop. No
stage of the GPU knows a line's place in that count, so the CPU gives it to the line and
the GPU draws.

### The CPU's part

`line_draw` replaces a stippled draw of lines by one list of separate lines
(`poulsback_vertex_stipple_lines`). For each line it

1. takes the end points to clip space by the position matrix that the vertex program
   applies, and cuts them to the view volume: GL counts the fragments that clipping leaves;
2. finds the place in the target, in the sixteenths of a pixel that the hardware holds
   (a tie goes to the larger X and the larger target row), and the longer side;
3. counts the pixels that the hardware draws, [below](#the-pixels-of-a-line);
4. writes the two corners as the application gave them, each with three numbers
   (a, b, c): a · x + b · y + c is the place in the pattern, in bits, of the fragment at
   `gl_FragCoord` (x, y).

The numbers are the same at both corners. They stay right under perspective, where the
hardware cuts the line, and on a wide line, whose fragments of one step along the longer
side share a bit.

The list is one vertex buffer of the row uploader's. Elements that do not move (a current
value) stay as they are bound. The vertex program has one more input
(`poulsback_vertex_shader_lined`), passed to a varying no GL program has. The draw then
goes on as any other: a [viewport past the vertex
range](#viewports-past-the-vertex-range), [flat colours](#constants-flat-shading-and-ownership)
and a wide window need nothing of their own.

### The pixels of a line

A line has the pixels whose diamond, |x − xc| + |y − yc| < 1/2 around the centre, it meets,
except one that it ends in (GL 2.1, 3.4.1). `line_pixel` gives for an end the first pixel along
the longer side that the line has not left there: the one whose centre is still ahead or whose
diamond holds the end, else the next. The line's pixels go from the one at its start to the one
before that at its end, so a strip counts each pixel once.

An end that lies on a diamond's edge counts as inside only on the two corners towards the larger
column and the larger target row, as the [hardware](../../hardware/3d.md#ends-of-lines) has it. On a
slanted edge it is outside: a line that starts there past the centre has its first pixel one
step later than by GL's rule for ties, which 3.4.1 allows. The rows are the target's, in a window as
in a framebuffer object. Lines of 45 degrees count along x.

### The line's variant

The program is a variant as for [polygons](#the-stipple-variant), on the same sampler
unit and with the same texture, whose rows then all hold the line's 16 bits twice, the
lowest first. It reads the texel at the count's whole part. A program can have both
variants. The texture is written again when the line's pattern changes; the factor is in
the numbers.

### Refusals

| Case | Skipped as |
| --- | --- |
| A position that is not a matrix times one float or integer array | "line stipple: a computed position" |
| A vertex program with every input or output in use, every vertex buffer in use, or no memory for the changed program | "line stipple: no room for an input" |
| A fragment program that reads ten varyings, or that the backend refuses with the extra read | "line stipple: " and its reason |
| A fragment program [refused at its creation](#programs-refused-at-their-creation), which draws only as a variant for its uniforms' values | the program's own reason |
| Vertices past a vertex buffer | "line stipple: vertices past their buffer" |
| Indices past their buffer, or of a kind that no draw takes | "indices the GPU path does not take" |
| No memory for the list or its indices, or a list past 2 GB | "line stipple: memory" |
| A fragment program that reads all sixteen sampler units | "line stipple sampler" |
| No texture for the pattern | "line stipple texture" |

Polygons in mode LINE with line stipple on are [refused](#refusals).

### Where the count differs from GL's

- Mesa turns a strip that stands beside other lines in a display list, and a loop after
  them, into separate lines: the count starts again at each.
- Mesa hands on a `glBegin` strip or loop in parts when it is longer than its vertex buffer,
  or when an attribute is given for the first time in its middle: the count starts again at
  each part.
- User clip planes cut a line on the GPU: the count includes the part they cut away.

### Cost

A line costs the CPU two matrix products, six plane tests and the copy of two rows; the
fragments cost the pattern's read, the discard and the count. A draw without a
stipple pays one test more.

## Uniform-value variants

Some fragment programs test uniforms in their discard, selects, branches or fog.
The context compiles variants of such programs with those uniform values folded
in, and caches them per program.

### When a program folds

A fragment program whose discard, selects, branches or fog test uniforms, or whose
[array reads](../compiler/fragment.md#fold-candidates) in some cases have a uniform index, is drawn
through a variant compiled for the values the draw's constant buffer holds
([compiler](../compiler/fragment.md#library-contracts)). QuakeSpasm's world and
alias programs are examples: `UseAlphaTest`, `UseOverbright`,
`UseFullbrightTex`, `gl_Fog.density`.

At creation the program's IR names up to eight such dwords
(`poulsback_fragment_folds`, `SGX535_FS_FOLDS`), also for a program that is
[refused there](#programs-refused-at-their-creation). A program without them, as every internal
program and the fixed-function ones without exponential fog, costs one compare per draw.

### The key

Right after the draw refreshes its constants, `fold_prepare` reads the key from
that snapshot, the one the upload reads:

- a bool's truth, as the upload's "nonzero is true", so ~0 and 1 share a variant;
- an int's bits;
- a float's bits being +0.0 or 1.0, the two values of a switch that is a float. Any other value,
  −0.0 too, keeps that dword read.

The draw's every reader of its program (binding, texture capture, box and bias
units, the vertex link's texture coordinates) sees the variant until `draw_end`, or until the call
is drawn again with the program, or with a variant instead of it
([below](#cache-and-compile-budget)).

Exceptions:

- Only a draw that would run the program itself folds, or its form with
  [more room for constants](#more-room-for-constants): stippled, sprite and
  unprojected variants run unfolded.
- A dword past the constant buffer, or a key that folds nothing, runs the
  program, or skips the draw where the program is refused.
- The open draw's merge decision sees the program, before the constants: a
  variant only removes work, so that choice stays conservative.

### Cache and compile budget

Each program keeps twelve variants (`POULSBACK_FOLD_SLOTS`), the last hit looked up first and the
least recently used replaced. A program that stands for a whole fixed pipeline has about ten
combinations of its switches in a frame. With fewer places than that, its steady keys would push
each other out, and most of its draws would run the whole program.

A miss compiles (a NIR clone, the fold, the adapter, the backend; off the per-draw path) only
when the program's budget admits it: one compile per frame, from a bucket of 16 tokens that
regains one every 64 frames (`FOLD_TOKENS`, `FOLD_REFILL`). A program refused at its creation may
spend several tokens in one frame; all such programs of a context together have 16 compiles in it
(`refused_compiles`), beside each one's first. A compile that ends in a refusal counts as four of
the 16 (`FOLD_FAILED`): the compiler has tried every form by then, which takes about three times as
long as the longest compile that succeeds, and nothing is drawn by it. A frame is the context's, as
described below: one swap can hold several, each with its own 16.

A program's first key compiles where it is first drawn: the program can be far longer than its
variants (glamor's composite programs reach 287 instructions instead of 2), and a client may draw a
picture once only. A later key that no earlier frame missed does not compile yet. The miss notes it
(`fold_seen`), the program draws, and the key compiles when a later frame misses it again. So a
value that never comes back costs no compile and no token, except as a program's first, and does not
take the frame's one compile from a steady value drawn after it.

Only the first, not one for each free slot: with a new value before the steady one in every frame,
each free slot would go to such a value first, and the steady one would wait until the fifth frame
instead of the second. Keys that a program meets together in its first frame, as QuakeSpasm's do,
would gain nothing from one for each free slot either, as a frame has one compile. glamor's
composite programs key the repeat modes of source and mask: each further mode that such a program
meets has one long first frame.

The program cannot always draw in place of the variant. A draw whose key waits, while the budget has
a compile, is therefore only an attempt. Its call is drawn again with the variant, compiled at once
(`call_redrawn`, or `gpu_draw` for the vertex link), when nothing of it is drawn yet and:

- the program is refused, by the fragment backend, by an operation's limits or for the vertex
  program's link; or
- the program has a loop that its [budget](../compiler/index.md#loop-budget) would cut, which
  gives a wrong picture. The bound of the rounds that the driver knows is never too low. Where it
  knows none, the loop counts as cut; or
- a read takes its gradients
  [inside an if or a loop](../compiler/fragment.md#levels-and-filters-made-in-use), for a level or a
  filter that USE makes (`poulsback_fragment_level_in_flow`). A container's read, and one at an LOD of
  its own, do not count. The program's picture is right, but such a read
  takes up to hundreds of instructions, and a variant may do without it or without the flow.

Without a compile left, the program's draw stands as it is, or is skipped. Known limit: another
value of the program can take the frame's one compile from a new value that needs it at once, so a
loop can be cut, or a draw skipped, for that frame. That other value is one in its second frame, or
the program's first: a new program with a loop that draws the bound 2 and then 25 in its first frame
has a variant for 2, and the budget may cut the loop for 25. From the second frame on, both have
their variants.

The context holds 128 notes (`POULSBACK_FOLD_NOTES`, 1.5 KB) for all its programs: a hash of the
program and the key, and the first and the last frame that missed it. Only a miss searches them.
A new key takes an empty note, or the one not seen for longest. When this and the last frame saw all
of them, the new key replaces one at a place that changes with the frame. A steady key can then lose
its note and wait some frames more, but no two keys keep replacing each other.

A frame here is one that the context opens, from its clear or first draw until its flush; a
framebuffer change or a split begins another, so one swap can hold several. The context counts them
(`frames`). The number that names a frame's job cannot serve: the frame has none until its first
draw is prepared, after the variant is chosen.

A draw without a variant runs the program, counted as `fs_fold_generic`. Its loops are then under
the loop budget, which a variant with the loop unrolled does not need. The draw is skipped only
where the program is refused too, with the program's reason.

A variant can be refused (traced) at two points:

- When it is made. Its slot keeps the key without a variant. Only where the memory did not suffice
  the key takes no slot: a later draw compiles again, as the budget allows.
- At its draw, as the backend compiles the body only then. The body alone can be too long
  (`code size`), or it fits until the texture's form and the blend add words and instructions to it
  (`constants`, `code size`). When nothing of the call is drawn yet, the call is drawn again with
  the program (`call_redrawn`). Once the program has drawn, the slot gives up the variant. A program
  refused at its creation has nothing to draw again with: the draw is skipped with the variant's
  reason.

In both cases later draws of that key run the program at once, with no compile and no second
attempt, until the slot goes to another key. Where the program was refused as well, the variant
stays: another texture or blend may let it draw.

Consequences:

- A key that is new on every draw costs one compile, for the first, where the program can draw it:
  the program's first frame is longer by that compile, also when the key never comes back. Where it
  cannot, and for keys that come back but do not fit the slots, the cost is at most 16 + W/64
  compiles over W frames for each program. In one frame of the context it is at most one for a
  program that has a backend form, and 16 for all programs refused at their creation together, beside
  the first of each. A swap that holds several such frames can have as many times that.
- A steady key is on its variant from its second frame on, when the budget has a compile then, and a
  program's first key from its first draw on. Two keys that take turns compile once each.
- A later key's first frame is as long as the program is, however short its variant.
- The budget is each program's own: programs that meet their first key in one frame, as at the start
  of a client, all compile in it. The program's own body is then not compiled until the program
  draws a key itself: one that waits, or one that finds the frame's compile spent.
- A key that holds for a few frames compiles in its second one, for the few that are left, as long
  as there are tokens.
- A program whose keys all fold compiles its own body too when it draws a later key's first frame:
  once for each form of the body, which the program keeps.
- A program that the backend refuses can still have variants that draw. Its draws are skipped
  where no variant draws: refused too, not yet compiled, or more keys in use than slots.
- A variant that draws with one texture form and is refused with another is given up for both. It is
  then also missing in a state where it would draw and the backend refuses the program: such a draw
  is skipped. No program is known to have such a state.
- A client whose keys settle, as a map's do, is back on variants within 16 × 64
  frames.
- QuakeSpasm's world keys six dwords, and a frame's mix (alpha test and
  fullbright on and off, the lightmap, overbright and fog fixed) is four keys:
  they compile over the first four and then fit the slots with no replacement.

### Programs refused at their creation

Some programs have a form only once a value is known and a loop to a uniform bound unrolls: a
derivative in a loop that each pixel leaves by itself, or beside one. At creation no value is known
and the backend refuses them. The compiler still names their int and bool dwords ([fold
candidates](../compiler/fragment.md#fold-candidates)), and the program is kept as refused
(`refused`, no `backend`), with these dwords.

- A draw goes by the values that its constant buffer holds then. No verdict of earlier values is
  kept beside the variants: the check that is kept for a state (`state_supported`) does not ask for
  the program, as a new uniform value does not renew it.
- Every key compiles at its first sight, also several in one frame, since nothing else can draw it:
  up to 16 in a frame for all these programs together, beside the first of each, so that many of them
  at once make one frame long and not each its own 16. A frame is the context's: draws that fill a job
  begin another one.
- A key that finds the budget spent is skipped, and nothing draws it later by itself. Where the
  frame's 16 are spent, it compiles when a later frame draws it again; what a client draws once
  only is missing for good. Where the program's own 16 tokens are spent, the next one comes after up
  to 64 frames, and another key can take it first: 14 keys in turn, one a frame, compile 17 times in
  100 frames, and 12 of their draws are skipped.
- A draw whose key has no variant is skipped with the reason of the program's own refusal: the
  variant is refused too, the budget is spent, or a dword lies past the constant buffer.
- A draw whose variant is refused by the draw's state is skipped with the variant's reason. The
  variant stays for draws in another state.
- A key whose variant is refused keeps its slot like any other, so it is not compiled again while it
  stays there. New keys that no variant can draw cost what the budget has: 16 compiles, then one
  every 64 frames.
- Its calls are never held open to be merged ([open calls](#open-calls)), as that choice needs the
  program.
- Polygon stipple, line stipple and point sprite coordinates run unfolded. Such a draw is skipped
  with the reason of the program's refusal, and nothing is compiled for it.

A key is a combination of values, for example a gradient's number of stops, its direction and its
repeat. A missing variant is a missing picture here and not a slower draw. More keys than a program
keeps variants (`POULSBACK_FOLD_SLOTS`) in every frame take each other's place at each compile. The
budget is then spent within a few frames, and from there on as many of the keys as there are places
draw and the others are skipped; each refilled compile gives a skipped key a place that another one
loses.

A program without such a dword is refused for good: its line in the log and its count come at
creation, and its draws are skipped before a frame opens. A refusal that fails the link
([draw compilation](../compiler/fragment.md#draw-compilation)) comes before all of this.

### What a variant owns

A variant is its own program, with its own:

- body and epilogue caches;
- draw cache;
- byte forms of a uniform colour or fog;
- SECONDARY block (the folded dwords are not uploaded: its constant table no
  longer names them);
- texture-coordinate slots, so a variant that no longer reads a varying (the fog
  coordinate) is a vertex link key of its own.

A variant takes about 150 KB, 18 KB more for each state that it is linked for (up to 16) and 20 KB
for each further form of a body: without the alpha, with its work on uniforms in the program, or
both (up to twelve): 170 to 200 KB where it draws in one state, at most about 680 KB. The twelve that
a program can keep take 2.0 to 2.4 MB in one state, at most about 8.2 MB. They stay until the program
is deleted.
`fs_fold_compiles` and `cpu_ns_fs_fold` count the compiles
([diagnostics](../../development/diagnostics.md)).

## Occlusion queries

Occlusion counters and predicates use the ISP's eight visibility counters. This
section covers how a query takes counters per frame, which draws count, how the
query slot is published, and how a failed frame resolves pending results.

### Counters and frames

One query is active at a time. In each frame it spans, it takes a counter that
its backend draws count into (ISPB VISTEST and VISREG). util_blitter's pause
leaves it counted for nothing meanwhile.

SUBMIT names the frame's counters and a 32-byte slot of the engine's query BO
([execution](../kernel/execution.md)), and the kernel writes the counts there
after the render. A query's result is the sum of its frames' counts, each read
once after validated successful completion.

A ninth query begun in one frame submits the frame first:

- A capacity refusal of that submit does not fail the query (a kept slice frame's
  job is submitted once more, and the frame gives its counters back submitted or
  dropped).
- A slice frame refused before its submit for the first time keeps its draws and
  counters, and that begin fails.

### Which draws count

On SGX535 an object counts only if it keeps its ISP tag; ISPA NO_TAG_WRITE objects are not
counted. A pixel of an object that counts does so also when its program discards it.

A draw that writes no colour and has no discard, alpha test or depth output (a
zero colour mask, logic NOOP, blend ZERO and ONE) omits its pixel task with
NO_TAG_WRITE and a PDS that runs `nop.end`.

While a counter is active, `gpu_fragment_bind` sets the epilogue key's `keep_tag`
for such a draw:

- the fragment links the masked write of mask 0
  ([epilogues](../compiler/fragment.md#fragment-backend); not captured: EMGD's own
  mask-none draw is untagged);
- the object is an opaque pass type 0 with its tag kept and ISPB UPASSCTL 0;
- the PDS runs that program.

Why the object is opaque, and what the LOOX showed for a translucent one, is in
[epilogues](../compiler/fragment.md#fragment-backend). A colour-on blended
(translucent, pass type 1) query draw showed the same transfer on the Fujitsu
LOOX. A pass type 1 keep_tag object showed it on both devices with UPASSSTART 15
as well.

With no active counter (no query, or util_blitter's pause) the key, the program
and the ISP words are those of a draw without a query. The depth-only sink
keeps its own tagged colour write, and discard and alpha-test draws keep their
visibility program.

On SGX545 the counters leave out an object whose program answers the test in pass type 4 or 5, and
they count an object without a tag. Pass type 2 is taken to be left out as well; that was not
measured. A draw that discards, tests alpha or writes depth is two objects there while a query counts (`counts_apart` in the core's frame record):

- The first counts (`sgx535_isp_counting`): the draw's vertices, culling, offset, mask, depth test
  and stencil test in pass type 0, without a tag or a pixel program. It writes no colour, depth or
  stencil.
- The second is the draw as it is without a query, but for an alpha test without any effect: without
  a query it has no pixel program, with one it has the visibility program.
- Both are appended to the frame together or not at all. The parts of a merged run go alone.

The first object sees the depth and stencil from before the whole draw, so primitives of the draw
that overlap can count too many or too few pixels. If a failed stencil or depth test changes the
stencil, a later triangle may pass only because of an earlier one: the first object then takes every
stencil, so that a draw with a visible pixel does not count 0. It may count too many. So it does with
the depth of a program that writes it, which the first object does not know: it takes every depth.

Not measured: the number that such an object of a line, a point or a sprite counts.

### Publication of the query slot

The query slot is prepared before publication.

- Confirmed publication adopts the matching completion owner.
- Unknown publication retains pending units with the context's failure token, so
  ring reuse cannot succeed.
- Only a definitely unsubmitted attempt cancels its new pending units, after the
  writer is discarded.

Earlier submitted query frames remain owned.

### Failed frames

A result never stays pending for good. A query frame whose fence failed stops the
context (its error, and `-EIO` marks the loss for the reset status). A stopped
context's queries are available at once: a counter reads 0 and a predicate true.
The failed frame keeps its slot, which is never reused.
