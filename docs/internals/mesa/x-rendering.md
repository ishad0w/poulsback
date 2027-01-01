# X rendering and video

The X server's display driver (the [DDX](../../reference/glossary.md#other-terms), described in the
[Xorg and XLibre internals](../xorg.md)) draws EXA Render composites and textured Xv on the SGX535
3D core through the same compiler and job path as Mesa; plain Overs and turned copies go to the
[2D core](#composites-on-the-2d-core). This page also covers the overlay Xv adaptor, which uses no
GPU job.

Where this page says *fb*, it means the X server's software framebuffer implementation, which
draws on the CPU.

## EXA Render

### Supported composites

`src/raster/sgx535_render.c` constructs the premultiplied source/mask body for:

- **Sources:** ARGB/xRGB/xBGR/A8 pixmaps or solid sources.
- **Masks (optional):** A8, ARGB, xRGB or xBGR. A 32-bit mask without component alpha contributes
  only its alpha.
- **Filtering:** nearest, bilinear or fast, without a transform. The samples then are texel centres,
  where all three read the one texel, so the job samples with nearest. A convolution stays with fb.
- **Repeat:** None, Normal or Pad.

| Repeat | Behaviour |
| --- | --- |
| Pad | Uses the clamp-to-edge descriptor |
| None | Applies transparent outside coverage |
| Normal | Wraps coordinates before sampling |

Transparent outside coverage is applied after the source format's swizzle, including xRGB's
implicit alpha one. A8 source pictures use the same U8 sampler as masks, with zero RGB and the
sampled byte as alpha.

Operators:

- The DDX links the ordinary Porter-Duff operators Clear through Add with Mesa's blend
  epilogues. It includes the operator and rounding policy in its cached program identity.
- On the 3D core Render requests per-term UNORM8 product rounding to match its integer pixel
  equations; the default GL blend policy remains unchanged. An Over on the 2D core [gives pixman's
  bytes](../../hardware/2d.md#measured-overs) too.
- Dst is an identity and creates no owners or GPU work.
- Saturate and the disjoint and conjoint ratio families use the X server's software path.
- Other operators, formats, component alpha, transforms, convolution filters, window source views and
  alpha maps retain fb fallback, but for two transforms: a large opaque picture whose rows are only
  reversed is [copied row by row](../xorg.md#copies-between-xs-own-pixmaps), and a picture turned by
  180 degrees can be a [2D copy](#composites-on-the-2d-core).

A request whose source or mask has a convolution filter goes to fb before EXA sees it. EXA does not
look at the filter: it would copy such a source, tile with it or fill with its one texel. The log's
*Render shapes* line counts these requests too.

EXA draws a Src of a Normal-repeating tile onto a window by its tiled fill, a window's position off.
For a window away from the screen's origin the DDX refuses the copies of that fill, so the request
goes to the composite below or to fb.

A window can stick out of its pixmap: over the screen's edge, or a child over its redirected
parent's. EXA copies such a source's rectangle from outside the pixmap. The DDX refuses the copy
unless all of the rectangle lies in the pixmap; fb then draws it, with transparent texels there when
the picture does not repeat.

The same builder holds the video sources of [Xv](#xv): planar YUV, NV12 and packed YUY2 and UYVY
decoded from limited range, BT.601 or BT.709, to opaque RGB (Src, no mask, Pad).

### Where a composite is drawn

One table (`src/xorg/poulsback_render_route.c`) decides where an admitted composite is drawn. It
decides before any submission and again at the flush (a source that may not all blend is sampled
there).

The GPU is the default. These keep the composite on the GPU:

- an operand that is shared, named by X's open 2D job or pending on a GPU job that has not
  finished (a CPU access would wait for the GPU); a promoted root buffer as the target does not
  count, whatever its state;
- a write-combined source (the CPU reads it slowly).

Composites between idle operands stay on fb unless the target is write-combined, where the CPU's
reads are slow: the front, or a compositor's root buffer
[promoted to scanout memory](../xorg.md#scanout-memory-and-promotion). For those the table lists the
families measured on the GMA 500:

- Families where the GPU is slower at every size up to 512 × 512 are drawn by fb.
- A few sized classes are drawn by the GPU only when the Composite call's rectangles are large
  enough for the GPU's fixed and band cost to be repaid ([CPU routes](index.md#cpu-routes)).

fb draws a family without a row when the job is one quad of up to 2,048 pixels, and the GPU draws it
otherwise. On a promoted root buffer, whose flips wait for its GPU work, fb draws such a family up to
16,384 pixels whatever its quad count.

Not measured: larger quads and jobs of several quads of a family without a row, and a composite
while X's open 2D job names the front.

#### Thresholds of the sized rows

The GPU draws a sized class when fb's time over its pixels exceeds the GPU's time for them plus a
fixed cost per job and a cost per pixel of the band the job loads and stores. The
[route table](../../../src/xorg/poulsback_render_route.c) has the costs and says how they were
measured. Near a threshold the two routes are close: fb was faster when each composite was read
back, the GPU when composites were queued.

#### Decision and counting

The size is decided once per call, over the rectangles collected up to Done or the batch limit.

- A request the size gate leaves to fb is drawn by the driver itself, one fbComposite per rectangle,
  and counted as quads.
- A measured-fb family is declined at prepare, drawn by EXA's own fb path and counted as requests.

EXA already drops a repeat that cannot matter (exa_render.c in xorg-server 21.1.7), so only real
tiling reaches the table.

The rule sums the pixels of a call's rectangles. A call split at the batch limit can send an earlier
chunk to the GPU and a later one to fb, which then waits for the earlier job. Not measured: a call
with many rectangles, whose batches each pay the fixed cost when the engine splits it.

### Composites on the 2D core

Two composites need no program, vertex or tile, so the 2D core draws them in X's open 2D job, in
order with X's fills and copies ([HW-2D-007](../../re/register.md#hw-2d-007--premultiplied-over),
[HW-2D-008](../../re/register.md#hw-2d-008--turned-copies)). Each needs a kernel that reports its
feature, `POULSBACK_BO_FEATURE_2D_OVER` or `POULSBACK_BO_FEATURE_2D_TURN`, and two 32-bit pixmaps
with different BOs in the 2D class:

- **Over** of an ARGB pixmap without a mask, a repeat or a transform, onto an x8r8g8b8 picture. A
  target with alpha stays with the 3D core and fb: the 2D core [keeps an alpha of
  255](../../hardware/2d.md#measured-overs) too, but the costs behind its row in the table were
  measured onto the front only. Outside its source it draws nothing, as None repeat asks, and a
  target over 2048 needs no stage. The rules above decide between the GPU and fb; onto the front the
  table has a row of its own, without a band. That row starts at about 2,300 pixels, where one that
  is waited for breaks even with fb on a GMA 500; onto a promoted root buffer it starts over 16,384,
  as an unmeasured family's does.
- **A turned copy:** Src between two pictures of one format, through a nearest-filtered transform
  that is a turn by 180 degrees and a move by whole pixels. The source is a pixmap or a
  window that is the whole of its pixmap, such as the root that RandR's
  [shadow rotation](../xorg.md#rotation) reads. The 2D core draws it when the source is
  write-combined or busy; an idle write-back source stays on fb. fb also draws a rectangle that
  reads past the source's edge, where None repeat writes zeros.

The kernel takes at most `POULSBACK_2D_MAX_SLOW_PIXELS` pixels a command, so a larger rectangle goes
as strips of whole rows in one job.

A job that is known not to be queued is drawn on the CPU by pixman with the same operations. An
Over's pixels are the [same bytes](../../hardware/2d.md#measured-overs) on both, onto a target with
or without alpha.

### Targets over 2048

A target over the 3D core's 2048 each way (an extended screen's front, up to 4064 wide) takes the
same table, its band priced at the rectangles' width. The 3D core draws it through a stage, a pixmap
of at most 2048 × 2048 kept by the driver:

1. The rectangles' extent is cut into tiles of at most 2048 each way.
2. The 2D core copies a tile's touched box from the target into the stage (the job loads what it
   blends with).
3. The 3D jobs draw the tile's parts of the rectangles there.
4. The 2D core copies the box back.

Without a 2D core fb draws the composite.

A part the GPU refuses, or a tile whose stage or copy is refused, is drawn by fb after the copy
back. After a hold nothing more is drawn. [Tiling](../../../src/xorg/poulsback_render_tile.c).

The two copies are a cost the 3D core cannot avoid: its pixel back end cannot store at the front's
pitch (row [Render composites onto a target over 2048](index.md#cpu-routes)).

### Trapezoids and triangles

Trapezoids and triangles rasterize their masks on the CPU on every route. Two cases go to fb,
because EXA's wrappers handle neither:

- An operator where a zero source still has an effect writes the whole clip.
- A shape without a mask format keeps the first vertex's source anchor.

Bounded operators with a mask format stay on EXA's route; the
composite of their A8 mask is placed by the route table like any other.

pixman rasterizes an A8 mask with 15 rows of 17 samples a pixel; each pass costs about as much as
the area it covers, so a window-sized mask costs 15 passes over the window.

GTK draws a window's rounded background as one rectangle and eight small trapezoids at its lower
corners, and the sides of its shadow as trapezoids of no width, all with Src.

The DDX therefore draws a Src or Over request with an A8 mask format onto a pixmap in parts, with
the same pixels:

- A trapezoid whose edges are both vertical at whole pixels and whose top and bottom are whole
  rows covers every sample of its box: each pixel there is 255 whatever else covers it, so the
  largest such box (at least 4096 pixels) is a composite without a mask. Of a solid colour onto
  ARGB (under Over an opaque one), which is GTK's background, it is a fill, which reads no source.
- A trapezoid with a horizontal edge or no height, or whose vertical edges meet or cross, covers
  no sample and is left out.
- The other trapezoids are drawn as before through the clip less the box. When none is left, Src
  clears the rest of the clip with a fill, which is what it writes where no sample is covered.

Each part is a request of its own, so Damage reports it. The rest is drawn before the box, whose
fill can then stay [postponed](../xorg.md#postponed-fills).

Windows, a pixmap that is its own source (or a window's whose pixmap it is), an alpha map, a client
clip on the source, more than 64 trapezoids, an offset to the source that leaves X's 16 bits and
other operators keep the single request: fb anchors the source of a window's trapezoids at the
window's place in its pixmap, mi and EXA at the window's origin.
[Plan](../../../src/xorg/poulsback_render_trap.c), [drawing](../../../src/xorg/poulsback_render.c).

### Targets and source storage

- Texture rows must match the canonical sampler layout exactly; NV12's chroma alone is read at the
  pitch of its pixmap.
- The 3D core's targets are BGRA8 within 1..2048 each way; a larger one goes through the
  [stage](#targets-over-2048). The job keeps the target's pixels by a sampled background.
- Source or mask aliases of the target refuse before preparation.
- A8 and small 32-bit sources have BOs too, because EXA checks offscreen storage before
  PrepareComposite.

### Batching and submission

- Prepare/Done keeps the Pictures alive while collecting rectangles (EXA calls nothing else of the
  driver between them).
- For the 3D core, Prepare submits X's open 2D job first only when it names an operand; Done never
  leaves the batch open: it submits it, or draws it by fb where the size gate says so.
- A composite of the 2D core joins X's open 2D job, which Done leaves open, or is drawn by fb where
  the size gate says so.
- Each bounded batch reserves all draws, programs and stream bytes before upload; positive capacity
  misses split only before append.
- Done submits a 3D batch through the shared native engine and does not wait. Like a 2D job's, the
  source, mask and target BOs become pending, so a CPU access waits on their dma-buf fences and
  later jobs are ordered by the BOs' reservations. They do so after an unknown result too, since
  that job may still run.

### Failures

| Failure | Response |
| --- | --- |
| A known-unpublished capacity refusal (-ENOMEM, -ENOSPC) | Waits for the GPU and submits once more, as a 2D job does |
| Any other known-unpublished failure but -EIO or -ENODEV | Can use fb with the existing map/fence access |
| -EIO (also a failed completion, which surfaces at a later slot wait), -ENODEV, MAY publication or a failed engine close | Stops acceleration and keeps the engine's slot owners without replay |

The kernel holds every BO a job names, and a held job's for good.

### Logging and verification

At exit Xorg logs prepared, submitted and completed batches (completed means accepted by the kernel,
not finished by the GPU) and GPU quads, with separate counts for Src, Over and A8 masks, the
requests drawn in parts, the staged tiles, and the Overs and turned copies that the 2D core drew.

## Xv

XVideo (Xv) lets a player send YUV frames to the X server, which scales and shows them in a window.
The DDX has two adaptors: the textured adaptor, which draws the frame with the 3D core, and the
[overlay adaptor](#overlay-adaptor), which hands it to the display's overlay plane.

### Textured adaptor

The textured Xv adaptor, "Poulsback Textured Video", comes after the overlay adaptor where the
device has the overlay plane. It offers:

- image output to windows (`XvInputMask | XvImageMask | XvWindowMask`);
- one encoding, `XV_IMAGE`, 2048 × 2048 (the texture limit);
- the depth-24 TrueColor visual;
- two ports, no colour key and one attribute, `XV_ITURBT_709` ([below](#colour-matrix));
- five images: YV12, I420, YUY2, UYVY and NV12, in which a player hands on a decoder's frames as
  they are.

The video is drawn into the window's pixmap (the composite method), so it follows the window
whether it is redirected or not. `DamageDamageRegion` tells a compositor what changed. The
composited case has not been checked on a device.

A target wider or taller than 2048 (the 3D core's render maximum: an extended screen's front, or a
compositor's pixmap of such a window) takes the frame through staging pixmaps, the clip's extents in
tiles of at most 2048 × 2048:

1. The GPU draws each tile into a staging pixmap of its own.
2. Once every tile is drawn, X's CopyArea copies each clip box into place, which EXA gives the 2D
   core (its surfaces go to 4064 pixels), or fb where the GPU has none.

A staging pixmap stays while its size does.

#### Image layout

`QueryImageAttributes` rounds the size up to even and caps it at 2048. The layout:

- Planar rows are padded to four bytes: Y `(w + 3) & ~3`, chroma `(w / 2 + 3) & ~3`.
- The second plane follows the luma rows and the third follows the second's (V then U for YV12, U
  then V for I420).
- A packed row is `2 w` bytes.
- NV12's second plane is the interleaved chroma: half as many rows, at the luma's pitch.

[Layout and clip-box mapping](../../../src/xorg/poulsback_video_layout.c).

#### PutImage

PutImage validates the request: the source rectangle lies inside the image, and no rectangle is
empty (BadValue otherwise). It then copies the client's planes into the port's pixmaps and draws one
quad per clip box through the Render job path (`poulsback_render_video`: the program cache, the
batches in bands and the flush with its one retry and HOLD).

A port keeps its pixmaps while the frame's geometry stays the same:

- planar: three 8-bit pixmaps, Y at the image's size and U and V at half of it each way;
- packed: one 32-bit pixmap of half the width, a texel per two pixels;
- NV12: two 8-bit pixmaps, Y at the image's size and the chroma as wide in bytes with half the rows.

xf86's Xv layer stops only ports whose video is overlaid, so the pixmaps go when the geometry
changes or the screen closes.

A port has one set of pixmaps, so a frame's upload waits for the previous frame's job on the same
port.

#### NV12

This adaptor's ports and the hidden port that draws the overlay adaptor's frames take NV12 through
Render's NV12 program; no conversion runs on the CPU. The sampler reads the chroma's pixmap as U8U8
texels of half its width at the pixmap's own pitch (the explicit-stride form where it is not the
implicit one).

#### Sampling

The program decodes limited range ([BT.601 or BT.709](#colour-matrix)) with nearest sampling at the
pixel centre. A box `[x1, x2)` in destination pixels reads the source rectangle linearly,
`s = src_x + (x - drw_x) * src_w / drw_w` at its edges (likewise y), so:

- pixel `x` reads `src_x + (x - drw_x + 0.5) * src_w / drw_w`;
- the luma texel is `floor(s)`;
- the planar chroma texel is `floor(s / 2)`;
- a packed pair's Y0 or Y1 is chosen by the parity of `floor(s)`.

A redirected window's
boxes are shifted by its pixmap's screen origin.

Xorg's log counts the PutImage jobs the GPU accepted, the quads drawn and the requests refused at
exit; Render's counters do not include them.

#### Colour matrix

An Xv image does not say which matrix its YUV was made with. A player that knows sets the port's
`XV_ITURBT_709`: 1 for BT.709 (most HD films), 0 for BT.601, the default. Both adaptors have it:

- It counts from the next image on; an image shown again (ReputImage) keeps its own.
- The overlay's port hands it on when the textured port draws in its place.
- It stays as set until a client changes it or the screen closes, also over a stop and a VT switch.
  A player that does not set it gets what the last one left.
- A plane whose kernel driver has no BT.709 shows the image as BT.601, and the log counts it.
- A [PBS1](#pbs1-va-surfaces-on-the-plane) frame brings its own flag and does not follow it.

### Overlay adaptor

The DDX registers a second adaptor ahead of the textured one, "Poulsback
Overlay Video", over the kernel's [overlay plane](../kernel/overlay.md#overlay-plane). The display
scales the frame; there is no GPU job.

It has one port, the same encoding and visual, and six images:

- YV12, I420, YUY2 and UYVY;
- NV12, which has a luma plane and an interleaved half-height chroma plane of the same padded rows;
- PBS1, a VA surface in place ([below](#pbs1-va-surfaces-on-the-plane)).

| Attribute | Meaning |
| --- | --- |
| `XV_COLORKEY` | Default `0x100010`, [nearly black](#colour-key-and-pacing) |
| `XV_AUTOPAINT_COLORKEY` | Default on |
| `XV_PIPE` | `-1` picks the CRTC, `0..n-1` pins one |
| `XV_ITURBT_709` | The [colour matrix](#colour-matrix) of Xv images, default 0 |
| `XV_BRIGHTNESS`, `XV_CONTRAST`, `XV_SATURATION` | The plane's properties of those names, in their raw ranges and kernel defaults |

There is no `XV_HUE`.

#### Showing a frame

PutImage places the frame first ([below](#when-the-textured-port-draws-instead)). Then:

1. A frame the plane shows is copied into the next of three CPU_WC buffer objects, each a YUV
   framebuffer (pitches and plane offsets on 64 bytes).
2. The plane moves to it with `drmModeSetPlane`, the destination clipped to the CRTC and the source
   cut in proportion (16.16). The kernel takes only even destination edges in the CRTC's terms
   ([overlay admission](../../hardware/display.md#overlay-image), HW-OVL-003), so an odd edge
   rounds inward (the near edges up, the far edges down) and the source follows at the same scale:
   the plane stays inside the window and shows at most one pixel less of it per edge.
3. Once the plane shows it, the colour key is painted where the plane is, inside the window's
   visible region, when that region or the plane's rectangle changed. A strip of the region the
   rounded plane leaves (one pixel at an odd edge) is painted black, never left in the key.

A frame whose placement the plane cannot take is drawn textured without a copy into the ring; one
whose key write or SetPlane the kernel refuses was copied first. A refused SetPlane paints no key. A
new frame geometry turns the plane off before the ring's framebuffers go.

The kernel waits for the previous load before it writes the plane's registers, so a buffer written
three frames later is no longer fetched; two would not be enough.

The plane sits behind the primary and shows only where the primary holds the key.

#### Moves and stops

ReputImage moves the last frame when the window moves without a new one. When it no longer fits,
the plane goes off and that frame, read back from the ring (or from a PBS1 surface's BO), is drawn
textured over the key. A paused player may send no other frame. This is a
[CPU route](index.md#cpu-routes), once per such change since later calls find the plane off.

StopVideo turns the plane off (VT switch included). When it stops the port for good (XvStopVideo,
the window's end, LeaveVT) and at CloseScreen it also turns the key off again (the COLORKEY
property's default, which the kernel keeps until its mode configuration is reset). The plane's next
KMS client, another session or a compositor, is then not keyed to X's colour.

For the same reason, CloseScreen also puts `XV_BRIGHTNESS`, `XV_CONTRAST` and `XV_SATURATION` back
to the values the plane had at the screen's start (the kernel's defaults, since every screen
restores them).

A stop for good turns `XV_AUTOPAINT_COLORKEY` back on, so a player that turned it off and left does
not leave the next one's images without a key.

`XV_COLORKEY`, `XV_PIPE`, `XV_ITURBT_709` and the colour controls stay as set: any client may stop
the port during another's playback (VA does before each frame it draws itself), and `XV_PIPE` is the
only way onto the plane in clone mode.

#### VT switches and property commits

A colour control set while X is off its VT, or refused by a held overlay, is kept and answered
Success. EnterVT writes the colour controls back to the plane and makes the next frame write the key,
the encoding and the range again, since a program that was master while X was away resets them to
the kernel's defaults when it closes, or leaves its own while it still runs.

A PBS1 frame's key is painted whatever `XV_AUTOPAINT_COLORKEY` says, since its sender never paints
one.

The colour encoding, the range and the key are separate property commits before the SetPlane that
shows the frame, written only when they change.

The range is always limited (`COLOR_RANGE`, where the kernel lists it): the kernel refuses a shown
YUV frame in full range, and every property write while the plane holds one in full range, so the
range is written first, before the key: a full range another client left would otherwise send
every frame to the textured adaptor.

The previous image may show with the new one for up to a refresh.

#### Covered windows

- A window whose video area is covered while the window stays partly visible is stopped by the
  server and reput when the area is uncovered: the kept frame shows again with its key.
- A window covered whole loses its port (the server detaches a still image's port then) until the
  player's next frame, which players send on Expose.
- A disabled CRTC reaches no window, whatever mode it keeps.

#### Redirected windows

For PBS1 frames only, a redirected window of depth 24 (the window or an ancestor redirected by
Composite; a window Present flipped is not redirected) takes the plane as an unredirected one does.
This is *key pass-through*:

1. The key is painted through the window into its pixmap.
2. The compositor copies it to the screen with the rest of the window.
3. The plane shows at the window's place on the screen wherever the key arrives.

While the frames change only on the plane, the window's pixmap does not change, so the compositor
has nothing to copy per frame.

Limits:

- The picture is right where the compositor copies the window as it is. One that blends or scales
  it (opacity, dimming, zoom, previews) shows key-coloured pixels there.
- During a move the plane and the compositor's copy are not in step.

X cannot see either, and the driver cannot read the window's opacity property on XLibre (no
property access for drivers). The other images therefore keep the textured path in a redirected
window, which is right under any compositor, and VA keeps its own path for the cases it can tell.

#### When the textured port draws instead

The server refuses Xv in a window of any depth but 24 (BadMatch: both adaptors have one depth-24
format), so a depth-32 window, which a compositor blends, never reaches either adaptor.

The textured adaptor's hidden third port draws the frame instead when:

- the window is redirected (images other than PBS1);
- the destination reaches two CRTCs (clone mode, or a window across outputs) unless `XV_PIPE` pins
  one;
- its CRTC is off, rotated or transformed;
- the source is over 1920 × 1088;
- the visible part is under the plane's minimum or over its
  [downscale](../kernel/overlay.md#formats): four times or more, on the GMA 3600 and 3650 more than
  twice;
- the kernel has refused the plane (`EIO` or `ENODEV`, a held overlay): textured for the rest of the
  server's life;
- no CRTC shows the destination, or the one `XV_PIPE` pins does not;
- the ring's buffers or their framebuffers cannot be made, or the kernel refuses the key or the
  plane with another error: this frame only.

NV12 reaches it as it is.

#### Tests and device coverage

The host tests are `overlay-layout`, `xorg-xv-overlay` and `xorg-xv-video`. Xorg's log counts at exit:

- the frames shown (PBS1 surfaces and frames in redirected windows among them);
- the frames not shown, per reason;
- the kernel's refusals;
- PBS1's refusals;
- the frames read back.

On devices, the plane has shown NV12, I420, YV12, YUYV and UYVY on both pipes, and this adaptor has
run on Poulsbo and Oak Trail, on the panel and an external output, under Xorg and XLibre.

### PBS1: VA surfaces on the plane

PBS1 (`include/poulsback/poulsback_pbs1.h`, the wire format the DDX and VA packages share) puts a
decoded VA surface on the plane with no copy and no GPU job, through standard protocol only.

#### Protocol

1. VA imports the surface's BO once as a DRI3 pixmap: an opaque depth-24, 32 bpp container whose
   stride is the NV12 pitch and which covers the whole BO.
2. VA grabs the overlay port.
3. VA sends each frame as an XvPutImage of image PBS1, whose 32-byte payload names the pixmap, the
   pitch, the chroma offset and flags.

The request's width and height are the surface's display size, the source and destination
rectangles as for any image.

Flag bit 0 marks a BT.709 source:

- The plane converts it as BT.709 through its `COLOR_ENCODING` property where the kernel offers it,
  and as BT.601 otherwise.
- A frame without it is BT.601. Xv images follow [`XV_ITURBT_709`](#colour-matrix).
- The property is written only when it changes, and back to BT.601 where the key goes off.
- The Xorg log counts the BT.709 frames shown as BT.601.

#### Payload and pixmap checks

The adaptor checks the payload: the magic as the server reads it (so a client of the other byte
order is refused), known flags and zero reserved words.

It finds the pixmap with the server's own client. An adaptor hook gets no client and XLibre exports
no current one, so XACE cannot judge the requester: any client may name any pixmap. The plane's
picture cannot be read back, so this shows nothing a GetImage would not, though an untrusted client
under the Security extension could show a trusted client's surface.

It takes the pixmap only when it is a client's CPU_WC BO on this screen; the layout is the kernel's
to check, at AddFB2.

#### Framebuffer lifetime

The adaptor places the frame as above, makes one NV12 framebuffer per pixmap and layout, kept in the
pixmap's record, and moves the plane to it.

- A pixmap that goes takes its framebuffer with it. While the plane shows it, the framebuffer goes
  once the plane shows another frame or goes off (removing it under the plane would turn the plane
  off and leave the key showing).
- The port's end (StopVideo at exit, a VT switch included) and CloseScreen remove all of them.

#### Answers

A PBS1 frame the plane does not show is never drawn textured: the checked request answers with an
error and the plane goes off (so the next shown frame repaints the key), except after BadValue,
which leaves the last frame up. VA draws such a frame on its SGX path.

| Answer | Meaning | Cases |
| --- | --- | --- |
| BadAlloc | "not now" | straddling, clone, an unusable or DPMS-off CRTC, a destination under the minimum or over the plane's downscale, a SetPlane refusal other than a held overlay |
| BadMatch | "never" | a bad payload, a pixmap that is not such a BO, a layout the kernel would refuse, a held overlay |
| BadValue | — | a source rectangle outside the image |

A layout the kernel would refuse is checked first and answered with no log line: an odd or empty
size, a pitch or chroma offset off 64 bytes, a pitch under the width, chroma over the luma, a plane
past the BO. One the kernel refuses all the same is logged once.

The server itself, before the driver:

- answers BadValue for an image over 1920 × 1088 (QueryImageAttributes caps PBS1 there: never, for
  that surface);
- answers BadMatch for a window that is not depth 24 (never, for that window);
- answers Success without the driver when the window is clipped away or X is off its VT;
- drops a put on a port another client grabbed (BadAccess is reserved for that and never answered).

#### ReputImage and released surfaces

ReputImage shows the surface's framebuffer at the new place while the plane still shows it. When it
no longer fits, ReputImage reads the frame back from the BO's X mapping for the textured port once,
before the plane lets go of the surface. Both keep the last frame's BT.709 flag (the plane's
`COLOR_ENCODING`, or the textured draw's BT.709 matrix).

A surface the plane already let go of is neither shown nor read again. This happens:

- when the port stopped for a covered area: the puts since may have been answered without the
  driver, and VA may be decoding into it;
- after a mode set, or once a CRTC or its output is turned off: the kernel may have hidden the plane
  and dropped its image while the plane still names the framebuffer, so the DDX forgets the surface
  before each such change, whether the overlay admits the new mode or not;
- when the plane shows another framebuffer or none, which the DDX asks the kernel before each reput.

A surface whose pixmap went has nothing to read. In both cases the plane stays off until the next
frame.

#### Colour key and pacing

The key is painted when the plane first shows in a window or clip and again after the plane was
off. A frame drawn over the key in place is not seen, so a sender that draws its own frame into the
window (VA's SGX path) stops the port first (XvStopVideo), as the header requires.

When the plane goes off, the key stays in the window until the client or the server draws there. The
driver does not paint over it: the client may have drawn its own picture there before it stopped the
port, and the driver would erase it. So the default key is a colour that looks black, `0x100010`. A
compositor that blends or scales the window, and a screenshot, show that colour too. Where another
window or the player's own controls lie over the film and have a pixel of exactly this colour, the
film shows through that pixel.

Pacing is the sender's. The kernel loads one image per vblank and makes SetPlane wait for the
previous load (the X server waits at most one refresh when two frames come within one). As a
result:

- a 30 Hz stream on a 60 Hz CRTC shows each frame for two refreshes and none is dropped;
- against a CRTC slightly off 60 Hz, now and then a frame shows for one refresh and its neighbour
  for three.

VA learns when the plane no longer reads a surface from the kernel's display pins.

#### Under Wayland

Under a Wayland compositor that is master, a VA surface (a CPU_WC NV12 BO whose stride and chroma
offset are multiples of 64) is already a valid overlay framebuffer
([Wayland](wayland.md#wayland-desktop)).
