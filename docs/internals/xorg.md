# Xorg DDX

The Poulsback [DDX](../reference/glossary.md#other-terms) is the X server's display driver for
Poulsbo, Oak Trail and Tunnel Creek. It draws X operations through EXA, shares client buffers with Mesa through
DRI3, schedules display updates through Present and programs the outputs through
DRM/[KMS](../reference/glossary.md#other-terms). The Xorg and XLibre packages use their respective
server ABIs. [Desktop packages](../using/install.md).

The packaged `10-poulsback.conf` matches the kernel's Poulsback driver. The server can pass in its
logind or seatd file descriptor. `Option "kmsdev"` selects a node in an explicit Device section.
[Configuration options](../reference/configuration.md).

The platform probe opens the device and checks it before it claims the slot. It uses the server's
descriptor, or opens the node itself.

The kernel must run an engine on SGX535 or SGX545
([`GPU_INFO`](../reference/uapi.md#gpu_info)). A GPU without a 2D core is driven too:
[its copies and fills](#without-a-2d-core) are the 3D core's. A kernel without the query refuses it with
`EINVAL` and drives only SGX535 with both cores; any other error declines the device.

The kernel's buffer interface must be the DDX's: `DISPLAY_INFO`, a query of software state that
refuses nothing on a matching kernel, must answer the DDX's `abi`. A kernel with another layout, or
without the query, refuses it with `EINVAL`. The device must also have a CRTC and a connector.

A refusal logs one `poulsback: not driving <node>: <reason>` line and returns FALSE, so the server
offers the device to the next driver (modesetting, fbdev, vesa).

A failure in PreInit, after the claim, would end the server with "no screens found".

The DDX declines GPU screens and devices of another kernel driver without opening them.

## Why a dedicated DDX with EXA

The server's modesetting driver accelerates X only through glamor, which draws every operation
with GL on the 3D core, and its one Xv adaptor is glamor's textured one (xorg-server 21.1.7
`hw/xfree86/drivers/modesetting/driver.c`, `glamor_xv_init`). On this hardware that leaves out:

- the GPU's separate [2D core](../hardware/2d.md), which EXA's fills and copies, plain Overs
  and turned copies use through `SUBMIT_2D` while the 3D core draws clients;
- the display's [overlay plane](mesa/x-rendering.md#overlay-adaptor), which scales video with no
  GPU job, and [PBS1](mesa/x-rendering.md#pbs1-va-surfaces-on-the-plane), which puts a decoded VA
  surface on it with no copy;
- the placement of each Render operation on the GPU or the CPU from this driver's own raster
  builders, the ones Mesa uses ([EXA Render](mesa/x-rendering.md#exa-render)).

EXA keeps the X server's software fallbacks for everything else.

## Client DRI3 and server DRI2

The server and its clients use different paths to the GPU. Direct GL clients render on the render
node through DRI3; the X server's own GLX (AIGLX) uses a minimal DRI2 provider for setup only.

```mermaid
flowchart LR
    AIGLX[X server GLX] --> Provider[DRI2 connection and configs]
    Client[Direct GL client] --> Render[Mesa on render node]
    Render --> Pixmap[DRI3 dma-buf pixmap]
    Pixmap --> Present[Present]
    Present --> Flip[DRM/KMS flip]
    Present --> Copy[EXA copy to front]
    Copy --> Scanout[KMS scanout]
    Flip --> Scanout
```

### Server GLX (AIGLX)

The DDX advertises the Poulsback GLX vendor by default. Xorg's AIGLX sets up as follows:

1. It obtains the card node and the name `poulsback_glx` through the DDX's DRI2 provider.
2. It opens Mesa's `poulsback_glx_dri.so` DRIL stub for framebuffer configs.
3. The stub creates a GBM device on the server's card fd and initializes EGL.

The stub's configs include the accumulation-buffer variants in the Mesa build. If AIGLX cannot
initialize the provider, the server can offer its software GLX provider. Verify the renderer of
each client context. [Mesa build](../development/building.md#mesa).

### The DRI2 provider

The DRI2 provider supports the name and authentication handshake on the server's master fd. Its
buffer requests fail with `BadAlloc`.

Older X11 libva loaders also use the handshake and resolve the packaged
`poulsback_glx_drv_video.so` alias. The VA driver's X11 presentation uses the same DRI3 buffer
import mechanism as other direct-rendered clients where the selected path shares an image.
[DRI2 provider](../../src/xorg/poulsback_dri2.c),
[VA packaging](../../packaging/packages.json),
[playback](../using/playback.md).

### DRI3 import

GLX clients render on the render node through DRI3. The DDX advertises the DRI3 1.2 XRGB8888 and
ARGB8888 formats with the LINEAR modifier. Its importer accepts explicit LINEAR or the implicit
modifier value `DRM_FORMAT_MOD_INVALID`.

An imported buffer must meet all of these:

- a single dma-buf;
- a nonempty depth-24 or depth-32, 32-bpp pixmap;
- byte offset zero;
- a pitch that covers each row, fits a signed 32-bit pixmap pitch (below 2 GiB), and a buffer that
  covers the whole image (pitch times height, computed in 64 bits).

The server holds the import handle and CPU mapping for the pixmap's life. After a
[GPU loss](#errors-and-fallback) that holds the server's address space, the kernel refuses it a handle
for a new buffer (`EIO`). The pixmap is then made over the CPU mapping alone: windows show the client's
frames as copies, never as flips.
[DRI3 import and export](../../src/xorg/poulsback_drv.c).

## BO pixmaps and EXA

This section covers where X pixmaps are stored and how EXA (the X server's acceleration
architecture) batches 2D work, handles CPU access and falls back to software.

### Pixmap storage

The DDX uses EXA's driver-pixmap mode.

Storage depends on the pixmap:

| Pixmap | Storage |
| --- | --- |
| Ordinary A8, depth-24 or depth-32 | Write-back 2D-class [BOs](../reference/glossary.md#buffer-object), rows padded to 32 texels |
| Glyph pixmaps, other formats, pixmaps wider than 4064 or taller than 4095, failed BO allocations, any new pixmap after a [GPU loss](#errors-and-fallback) | System memory |
| The front and DRI3 imports | BOs |

The DDX tracks a GEM handle once a client can refer to it through import or export. When the last
pixmap releases the handle, the DDX closes it. The handle table is checked again at server
regeneration.

The DDX drops its own pixmaps with the server's `dixDestroyPixmap`, not the screen's
`DestroyPixmap`. On XLibre EXA releases the DDX's record and BO in a hook that only
`dixDestroyPixmap` runs; the screen's `DestroyPixmap` alone frees the pixmap's header and would
leave both. On Xorg the two do the same.

The DDX drops no pixmap once the screen closes: X has then freed EXA's private data, and a last drop
would abort X. It releases the BOs itself; the pixmaps' headers, and for some their small records,
stay until the process ends. The rotation shadow goes this way as soon as X has destroyed the root
window, because XLibre ends RandR, which gives the shadow back, before it calls the DDX's
CloseScreen.

### BO cache

Two page-count caches can reuse idle, private pixmap BOs:

| Cache | Entries | Total size | Lifetime |
| --- | --- | --- | --- |
| Buffers below 1 MiB in whole pages | up to 32 | 4 MiB | one second |
| Larger buffers | up to three | 16 MiB | five seconds |

The caches exclude imported, exported, scanout and still-busy buffers. A reused buffer has
undefined initial contents. The lifetime is checked only when a buffer is taken or returned, so an
idle server keeps its cached buffers longer.
[Handle tracking](../../src/xorg/poulsback_handles.c),
[BO cache](../../src/xorg/poulsback_bo_cache.c).

### Batching fills and copies

EXA batches fills and copies on 32-bpp 2D surfaces. They go to the 2D core when the CPU would read
write-combined storage or wait for GPU work, and to the CPU otherwise.

A depth-32 pixmap also copies into a depth-24 one, which is how X puts a redirected ARGB window on
an RGB root or a compositor's buffer. Only a Render request that is a copy pixel for pixel opens
that pair: Src, or Over from a format without alpha, with an exact filter, no transform, mask, alpha
map or source clip, and the rectangle inside the source. The other direction stays on the CPU.

The driver's 2D copy takes [equal formats only](../hardware/2d.md), so every surface is ARGB8888 and
a pixel's word goes over whole. A depth-24 pixmap's top byte is therefore whatever was last written
there, as it already is after a CPU draw or an `XPutImage`: its readers (Render's x8r8g8b8, a DRI3
or `GLX_EXT_texture_from_pixmap` import as XRGB8888, the display) take the pixel as opaque from the
format.

Any of these submits the batch:

- a full batch;
- an overlapping CPU access;
- pixmap destruction;
- Present's flush;
- the trigger of any `SyncFence` (a client's `TriggerFence`, Present's idle fence, DRI3's fences
  from a file descriptor): the shared-memory fence wakes the client without a reply or event;
- the block handler;
- `FlushCallback`.

A fill or a copy of at least 65,536 pixels has its own job; an Over or a turned copy that large goes
[as strips](mesa/x-rendering.md#composites-on-the-2d-core) in the open one.
[EXA implementation](../../src/xorg/poulsback_exa.c),
[native 2D contract](../hardware/2d.md),
[Render acceleration](mesa/x-rendering.md#exa-render),
[placement measurements](mesa/index.md#cpu-routes).

### Without a 2D core

Where `GPU_INFO` names no 2D core, the DDX sends no `SUBMIT_2D`. EXA's hooks and the batch stay as
they are, and the batch's submission (`poulsback_exa_flush`) gives the operations to the 3D core, on
the engine and with the programs of [EXA Render](mesa/x-rendering.md#exa-render):

- Each run of copies between the same two pixmaps is one job of textured rectangles in their order,
  or more when they do not fit. The program writes the source's word whole, as the 2D core does.
- Each run of fills of one pixmap with the same pixel is a job of solid rectangles, whose program
  writes the pixel whole. A fill goes there when the CPU would have to wait for the pixmap's jobs or
  a client holds it, and when it reads nothing of the target: every bit of its result is a constant.
  An idle pixmap is the CPU's to fill, at every size.
- A copy of one rectangle is a job that writes exactly its pixels, without a draw and without a
  vertex pass ([copies without a draw](mesa/frames.md#copies-without-a-draw)): it loads nothing,
  writes from any pixel of the target on and waits for no change of the parameter memory's owner. The
  next client's vertex pass still waits for one.
- A job with draws loads and stores every tile of its frame, so its frame is a box of the target, the
  *band*:
  the rows and the columns that its rectangles touch, in whole groups of 32 pixels
  (`poulsback_render_band_of`, `poulsback_render_band_columns`). The frame begins at the box's first
  pixel and steps by the target's rows ([boxes of wider rows](mesa/frames.md#boxes-of-wider-rows)).
  Composites, and Xv beside a 2D core, keep the target's full width, with which their
  [prices](mesa/x-rendering.md#exa-render) were measured.
- A copy out of write-combined memory between pixmaps that no job uses is made on the CPU while its
  slow read ([42 ns a pixel](kernel/memory.md#reading-gpu-memory-on-atom)) takes less time than a job:
  80 µs, and 11.4 ns for each pixel of the job's band (`poulsback_route_copy`, the [route
  table](mesa/index.md#cpu-routes)'s formula), and never more than 48,000 pixels, about 2 ms
  (`ROUTE_COPY_CPU_PX`): X stands still while the CPU copies and goes on beside a job, and where the
  rectangles fill little of their band, the band alone costs more than the read. All rectangles of
  the operation so far count together. The one that passes either limit and all after it are the
  job's.
- A copy within one pixmap whose two places share no pixel is one job. Where they overlap (a scroll by
  less than its size), it is one job on an SGX545, whose tiles are drawn
  [in an order](mesa/frames.md#copies-without-a-draw) that reads each pixel before it is written. The
  SGX535's record has no such order (`orders_tiles`), so there no job reads a pixel that it writes and
  the copy is two, through Render's stage. Each is made before the next copy, which may read what it
  wrote.
- Operations known not to be submitted are drawn by fb from the first such one on. After an unknown
  result nothing of that run is drawn again.
- The flush that CloseScreen makes is drawn by fb, since the pixmaps' EXA records are gone by then.

What a hook declines goes to fb, after a wait for the GPU where the pixmap is busy: fills that read
the target or have a planemask, copies with a function other than GXcopy, a pixmap over 2048 either
way or at another pitch than a render loads, a Render composite onto such a target and a copy turned
by 180 degrees ([CPU routes](mesa/index.md#x-drawing-and-pixmaps)). A plain Over is the 3D core's, as
on a kernel whose 2D core takes none. The path was run on the Fujitsu LOOX U/C50N (GMA 500) with a
driver built to report no 2D core: the X tests compare its pixels, and a copy of an overlapping
500 × 500 square takes 4.8 to 6.3 ms, against 2.3 to 2.4 ms on the 2D core. X has run this way on
the GMA 3600, which has no 2D core; its pixels were not compared there, only those of the
[copy job](mesa/frames.md#copies-without-a-draw) by itself.

A core's record names the least address at which X samples a pixmap (`texture_from`): on SGX545 the
start of [the class of images](kernel/memory.md#fixed-layout), where X's own pixmaps lie. An imported
pixmap may lie below it. It is then no source of a copy, a composite or a video frame, and no target
of a job either, as a job loads its target through the texture unit, too: fb draws from it and on it.
A video frame has no way through fb. Where the window's pixmap is such a buffer, nothing is drawn and
the player gets `BadAlloc`; Mesa's window images lie in the class.

The log names the first such source and gives a number at the end. It counts the draws that were
refused for the source's address alone, not those that another rule had sent to fb before, and no
targets.
[The copy](../../src/xorg/poulsback_render.c).

### Copies between X's own pixmaps

A GXcopy between idle write-back pixmaps, or within one, is made on the CPU inside EXA's copy
hooks. From 512 KiB (the L2 cache of these Atoms) the copy is written with
streaming stores, past the cache: an ordinary store first reads the cache line it replaces, so it
moves the data over the bus twice. The same copy serves:

- an image that a client puts into a pixmap (`XPutImage`, `XShmPutImage`);
- an opaque xRGB picture of that size drawn with Src or Over over a whole xRGB or ARGB pixmap, in
  row order or bottom row first, which is how GTK 3 draws an OpenGL frame (its transform only
  reverses the rows). Onto ARGB the copy sets each pixel's alpha byte, as pixman does;
- an ARGB pixmap made opaque that way, drawn with Src or Over onto another ARGB pixmap, box by box
  through the destination's clip: Over of an opaque pixel is the pixel. Under a compositor GTK
  draws its frame's buffer onto its window's so. Any later write to the source ends this: a CPU
  access, a 2D or Render job, a postponed fill, a client's use of the buffer.

Smaller copies, and at any size overlapping copies within one pixmap (a scroll), go through the
cache, where whatever reads them next finds them.
[The copy](../../src/xorg/poulsback_copy.c).

### Postponed fills

Toolkits paint each frame into a new window-sized pixmap: they clear it, fill the window's and the
widget's background and then draw a picture over all of it. The DDX therefore only notes a solid
GXcopy fill of one rectangle of a private write-back pixmap, of the whole pixmap or of a box of at
least 512 KiB:

- The next such fill draws it where the new one is not, then replaces it.
- A Src or Over of an opaque xRGB pixmap that has a texel for each of its pixels drops it.
- A copy from the CPU of 512 KiB or more, a solid Src of the fully covered box of a trapezoid
  request ([trapezoids](mesa/x-rendering.md#trapezoids-and-triangles)) and that box's fill draw it
  only around what they write; one inside what they write is dropped.
- Everything else that touches the pixmap draws it first: a CPU access, a 2D or Render job that
  names the pixmap, an export to a client, a move to scanout memory, a new pixmap header.

A pixmap that a client can reach, that a job still names or that a display can show is filled at
once. A fill of 512 KiB or more is drawn with streaming stores, like the copies above.

### CPU access and readback

EXA's `PrepareAccess` submits any relevant open work before waiting on the individual BO's fence
for a CPU read or write. Open work is relevant when it names the BO through any pixmap of its GEM
handle: a client's DRI3 re-import of an exported pixmap shares the handle.

The BO's dma-buf is the only fence the DDX can wait on, so each BO a 2D or Render job names gets
one before the job is submitted. A BO that no client shares gives it back when a poll or wait finds
the BO idle (a CPU access, a placement check, its destruction), which keeps the server within its
file descriptor limit.

When an export fails (`EMFILE`), the job is not submitted; the framebuffer implementation draws it
after the usual waits.

A job's fence is signalled even when the job failed (a held job's with `EIO`). Where the DDX trusts
a finished BO, for a staged `GetImage` copy by the 2D core and before a BO enters the cache, it reads its 2D
context's job snapshot (`CONTEXT_FENCE`), which keeps an earlier job's error; an error is the GPU's
loss.

For eligible `GetImage` reads of at least 4,096 pixels from write-combined storage, the 2D core, or
the 3D core [without one](#without-a-2d-core), copies rows into write-back staging:

- The copy can take up to four times the requested rows, since a client reads a large image in
  strips.
- Adjacent strips of an unshared pixmap can reuse the copy while its write generation matches.
- Shared pixmaps require a fresh read.
- A copy by the 3D core is not in the 2D context's snapshot. The DDX asks its Render engine, which
  waits for its jobs and has their results.

A smaller read goes through fb, whose `memcpy` reads the WC rows directly
([reading GPU memory](kernel/memory.md#reading-gpu-memory-on-atom)).

Stippled GXcopy fills, eligible solid fills, points and thin lines can reach the X server's
framebuffer implementation directly.

### Errors and fallback

The DDX classes `SUBMIT_2D` results as the [UAPI](../reference/uapi.md) does (a copy by the 3D core
follows [Render's rules](mesa/x-rendering.md#exa-render)):

| Outcome | DDX response |
| --- | --- |
| Invalid or refused (`EINVAL`, `ENOENT` or `EOPNOTSUPP`) | Draws through the X server's framebuffer implementation |
| Capacity failure (`ENOSPC`, `ENOMEM`) | Waits for relevant BO work and retries once before taking that route |
| Lost or unavailable (`EIO`, `ENODEV` or `EBUSY`) | Disables 2D acceleration for the server and queues damage for repaint |
| Any other error (`EFAULT`: possibly queued) | Treats the job as queued: its BOs are pending and nothing draws it twice |

A Render engine that CloseScreen finds failed or in an unknown state is kept, and counts as the
loss too: 2D stays off and a regeneration keeps the front.

After a loss the kernel's [HOLD](../reference/glossary.md#hold), if it took one, stays in effect. On
the display side, until X restarts:

- a mode change is refused (`EBUSY`); a set of the mode already shown works;
- X keeps its own framebuffers on the CRTCs when it leaves the VT;
- X stops with `the front cannot be shown after the GPU loss: <error>` when a CRTC that shows a
  client's flipped frame cannot go back to the front, rather than serve a desktop nobody sees. A
  busy display (`EBUSY`) does not stop it.

At exit,
the Xorg log counts accepted EXA hooks, submitted jobs, retries, software drawing, staged readbacks
and CPU waits. [Device loss](./kernel/execution.md#the-loss).

## Present and display release

Present shows a client frame by flipping the display to the client's buffer or by copying it into
the front.

### Vblank events

Present uses DRM vblank events and extends their 32-bit sequence to a 64-bit media stream counter
(MSC). It can execute a queued request immediately if the kernel refuses the vblank request.

### Flip conditions

A flip needs all of the following:

- The window covers the screen.
- Its pixmap has depth 24, 32 bits per pixel and a scanout BO matching the front's size and pitch.
- All enabled CRTCs can use the same front geometry and have DPMS enabled.

The DDX registers the framebuffer as XRGB8888. Depth-32 pixmaps can be shared through DRI3 and
continue through the copy path when presented.

Any of these sends the request through the copy path:

- an extended or rotation-shadow CRTC;
- a visible software cursor;
- a refusal to flip.

### Copy path

A covered fullscreen window can use the copy path too. After the copy, the Present flush submits
any open EXA batch before the client receives the pixmap idle notification. When the copy uses the
2D core, the BO reservations order the copy after the client's rendering and before its next write.

Mesa's `pipe->blit` preserves the back buffer when the client reallocates it at a change between
copy and flip.

### Flip sequence

1. The DDX flushes its own open 2D batch before requesting a flip.
2. The kernel waits for the client's write fence in commit work.
3. The kernel then latches the address at a vblank.

The DDX can accept an asynchronous Present request on this path because latching still occurs at a
vblank.

The final event of a multi-CRTC flip group completes the Present request. If a later CRTC in the
group refuses, the DDX returns any successful CRTC to the front and holds the client pixmap until
the return is safe.

The DDX also holds each flipped pixmap beside Present: from its flip until the event of the flip or
unflip that replaces it. X can end or regenerate with that event unread, since it destroys the
clients' windows, which unflips, and reads no more events. In CloseScreen, after X has freed EXA's
private data, Present then drops its reference to the shown pixmap, and the last drop there would
abort X; its reference to the pixmap of a flip still in flight is never dropped. The DDX drops
neither of its own there: CloseScreen releases the pixmaps' framebuffers and BOs once the console is
back, and only their small records stay until the process ends. A regeneration that keeps the front
after a GPU loss keeps these buffers too, until X ends.

A flip the kernel accepted but could not program (the pipe was found off, the display owner is
held, or the base update failed) still ends with its event, which carries no status. The DDX uses
the legacy flip ioctl, so it does not see the failure: Present reports the frame as shown while
the screen keeps the previous one. The failure is visible only on an atomic flip's out-fence.

The scanout pin stays with the display owner until display release, which may follow render
completion by more than one vblank.
[Present implementation](../../src/xorg/poulsback_present.c),
[display custody](./kernel/display.md#typed-display-lifetime-foundation).

If the kernel cannot confirm that a pipe stopped, it stops programming that pipe and keeps the
existing display resources in custody.
[Display stop and restore](./kernel/display.md).

### Scanout memory and promotion

Mesa can allocate shared BGRX or BGRA images matching the display layout in write-combined scanout
memory. Display scanout ignores the alpha byte. The DDX still checks the X pixmap's depth and the
CRTC before a flip. Ordinary window buffers can stay write-back.

Present can request promotion of an eligible private pixmap, such as a compositing manager's root
pixmap containing client pixels. Promotion works as follows:

1. The DDX allocates the scanout BO without waiting.
2. It copies the pixels.
3. It gives the pixmap the new backing.

Only a pixmap that a client's pixels reached within the last two seconds is promoted; a promoted one
without them goes back to write-back memory at a later flip check, once no CRTC shows it. After a
capacity error the promotion is tried again. The fallback and demotion costs are described with
the [placement measurements](mesa/index.md#cpu-routes).

### Composited fullscreen clients

A redirected fullscreen client draws into a pixmap that the compositor reads. With xfwm4
compositing this cost two fullscreen 2D copies per frame in the observed configurations: at
1280 x 800 about 18-20 ms on Poulsbo and 13 ms on Oak Trail.

The keyed Xv overlay takes a separate route when its destination is eligible. See
[overlay eligibility](mesa/x-rendering.md#overlay-adaptor) and
[desktop sessions](../using/desktops.md).

## RandR and KMS ownership

The DDX exposes KMS connectors and CRTCs through RandR, the X protocol for outputs, modes and screen
layout.

### Outputs and modes

Each connector has a RandR output from PreInit on, including a disconnected connector, so a monitor
plugged in later is one `xrandr` away. The KMS connector supplies EDID and available modes. The
panel fitter can scale a smaller mode to the panel.

A connector with the kernel's `scaling mode` enum (the panel) has the RandR output property of
that name (`output_create_resources`). It offers the kernel's value names in the kernel's order,
without `None`: Poulsback's kernel does not list it, and a kernel that does refuses it. It shows the
kernel's value at creation and at each read, and the DDX never sets one of its own.

A set passes the name's value to the kernel (`drmModeConnectorSetProperty`). The kernel's refusal,
a name not offered or a value other than one atom is RandR's `BadValue`.

The kernel applies the value at a [mode set](kernel/display.md#panel-scaling), so a mode the
output already shows is rescaled at once. The DDX's later mode sets keep it.

A mode change returns to a [legacy framebuffer](#console-framebuffer-handover) before it shows a
typed front again.

### Screen limits, cursor and gamma

| Item | Limit or behaviour |
| --- | --- |
| Screen-size range | 320 × 200 to 4064 × 4095 |
| Front buffer | 16 MiB cap, 128-byte row alignment |
| Cursor plane | 64 × 64 ARGB image |
| Gamma | 256-entry ramp; the DDX restores it and the cursor at DPMS-on |

DPMS-off keeps the panel's pipe and its vblanks running under a typed front, and stops HDMI's.
[Kernel display limits](./kernel/display.md).

### Rotation

RandR rotates a CRTC by 0 or 180 degrees, for a panel mounted upside down. It offers no 90 or 270
degrees, no reflection and no transform (scale): the plane's property has only the 180-degree value,
and the shadow has the mode's own size and turn.

```sh
xrandr --output <output> --rotate inverted
```

`Option "Rotate" "inverted"` in the monitor's section does the same.

There are two implementations:

- **Plane rotation.** Where the CRTC's primary plane has the kernel's rotation property with the
  180-degree value (Oak Trail's pipe A,
  [HW-GMA600-009](../re/register.md#gma-600-reference-fujitsu-q550c)), the plane turns. The CRTC
  shows the front and Present flips directly.
- **Shadow rotation.** Elsewhere (Poulsbo, Tunnel Creek, pipe B, or a turn the kernel refuses) a
  180-degree CRTC shows a shadow: a second SCANOUT front of the mode's size that the server redraws
  from the screen, rotated, after each damage. The redraw is xf86's rotation, a Render composite
  with a transform that the 2D core draws as [turned
  copies](mesa/x-rendering.md#composites-on-the-2d-core); without them fb reads the write-combined
  front on the CPU.

    Present does not flip on a shadow: a full-screen client's frames are copied and then redrawn
    into the shadow.

A shadow left by a refused unrotate is released once a mode set (or CloseScreen, unless
regeneration keeps the front) no longer shows it. Until then a new rotation:

- reuses it only at the screen's current size;
- replaces it after a resize;
- refuses while a CRTC still shows it.

Either way the server turns the hardware cursor's image and position (the cursor plane does not
turn). The plane goes upright before the console's framebuffer is shown, and the kernel's console
restore sets it upright on its own.

### Initial configuration

Each pipe shows X's front through its own framebuffer id (the kernel maps an id into one pipe).
X's initial configuration therefore lights every connected output in clone at the largest common
mode.

Where the outputs' modes differ in size:

- X takes the first connected one in the kernel's connector order (the panel, where there is one) that
  has a mode X can show.
- The others keep the console's picture.
- They are probed again after it, so RandR's first answers show them connected.

What the server's configuration lit decides, since it reports success with nothing lit. PreInit
fails when no output has a mode X can show.

Present flips every CRTC that shows the screen and notifies once all have flipped. A flip one pipe
refuses goes back to the front on the other.

### Turning outputs on and off, and layouts

`xrandr` turns an output on or off:

- Off: its CRTC goes back to its legacy framebuffer, which the kernel cannot turn off under a typed
  one, then off. The kernel's console restore lights it again when X leaves the VT or exits.
- On; `xrandr` also sets any layout within the screen's range. For example, this makes a 3200×1080
  screen of a 1280×800 panel and a 1920×1080 monitor:

    ```sh
    xrandr --output LVDS-1 --auto --output VGA-1 --auto --right-of LVDS-1
    ```

### Hotplug

The DDX watches the kernel's uevents from ScreenInit to CloseScreen. It reads the uevent netlink
socket's group, which any user may read: no udev, no root, so a server under logind gets them too.

A `change` of its card with `HOTPLUG=1` probes the outputs again and sends RandR's change events,
so a desktop's display settings see the monitor come and go. Oak Trail's HDMI has a hot-plug interrupt;
the kernel polls Tunnel Creek's HDMI every 10 seconds. VGA has no interrupt, and nothing polls it from
the load on ([why](kernel/display.md#sdvo-detection)): such a monitor is noticed when something probes
the outputs, as `xrandr` does.

- The DDX lights and turns off nothing on its own: the desktop, or `xrandr --auto`, decides.
- An unplugged monitor's CRTC stays as it was until RandR turns it off.
- A full uevent queue (its events lost) probes the outputs as a hotplug does.
- An output with no CRTC is switched by DPMS whenever the kernel routes its connector now.

[Hotplug implementation](../../src/xorg/poulsback_hotplug.c).

### Extended CRTCs

A CRTC is *extended* when it sits at another position than 0,0 or uses a mode of another size than
the screen's. The kernel shows a typed framebuffer only in a mode of its size, at offset 0, with the
legacy framebuffer's pitch or the mode's row aligned to 128 bytes
([kernel display](kernel/display.md)).

- At 0,0, where the front's pitch is one of those two, the CRTC shows an *alias*: a framebuffer of
  its mode's size over the front itself, which scans the front's top left. Nothing is copied. This
  is the VidMode case on a console of the panel's size (`alias_admitted`).
- Otherwise it shows its own shadow, a SCANOUT BO of its mode's size.

How the shadow is kept current:

1. Its mode set fills the shadow from its part of the screen and submits that copy before the
   shadow is shown.
2. While any CRTC is extended, a damage on the screen pixmap collects what X draws.
3. Before X sleeps (the screen's BlockHandler) the 2D core copies each damaged box that meets an
   extended CRTC into its shadow (EXA's CopyArea), and the damage is emptied. [Without a 2D
   core](#without-a-2d-core) fb copies from a front over 2048.

CRTCs that are not extended, and aliases, show the front's own pixels. Present does not flip while
a CRTC is extended, alias or shadow: it copies into the front, and with a shadow the BlockHandler's
copy is the second.

Rules and interactions:

- An extended CRTC is not rotated. A resize that would make a rotated CRTC extended is refused
  (`a rotated CRTC would be extended`: set again, a plane-turned CRTC would stay on the old front).
  An output beside a rotated one, or a rotated output's mode of another size, therefore needs the
  rotation off first.
- The overlay plane's destination is placed in its CRTC's coordinates, and the colour key it paints
  reaches a shadow through the damage.
- A CRTC turned off, or set back to 0,0 in the screen's size, releases its shadow, and the damage
  goes with the last one.
- A VT switch keeps the shadows, and EnterVT's mode sets fill them again. An alias's framebuffer goes
  with its pipe's, and each mode set makes a new one; the old one goes once the new one shows.
- A front an alias shows is kept across a resize until the CRTC is set again, as a shown front is.

[Extended shadows](../../src/xorg/poulsback_display_extended.c).

### VidMode mode switches

The XFree86-VidMode extension (`XF86VidModeSwitchToMode`, used by SDL 1.2 and Quake-engine games
for fullscreen, and the server's zoom keys) reaches the DDX through the screen's `SwitchMode` and
`AdjustFrame` hooks (`src/xorg/poulsback_display.c`):

- `SwitchMode` asks the server to set the mode on the enabled CRTCs, unrotated, as a RandR mode
  change does.

    The screen keeps its size, so a mode smaller than the screen makes its CRTC
    [extended](#extended-crtcs) and Present does not flip until the screen's own mode is back.

    At viewport 0,0 under a 32-bit console of the panel's size the CRTC shows an alias of the
    front; at another viewport, or under a console of another pitch, a shadow copied from the
    screen. The panel fitter stretches the smaller mode over the panel.

- `AdjustFrame` (the VidMode viewport) sets the compat output's CRTC again at the new position in
  its current mode, only when the position changed.
- The game's exit switches back to its starting mode, which releases the shadow. A game that was
  killed leaves the smaller mode. This sets the panel's preferred mode again (`<output>` is, for
  example, `LVDS-1`):

    ```sh
    xrandr --output <output> --auto
    ```

- A VidMode switch sets rotation 0: a rotated output comes back unrotated.

### Resizing the screen

A resize sets every enabled CRTC again in its mode and position, since `xrandr` sets only CRTCs
whose own configuration changes. When the kernel refuses one, the resize is undone: the old front is
the screen's again, the CRTCs set before it are set on it again, and RandR's request fails.

One older front is kept while a CRTC shows it. While a CRTC that an undone resize left on one still
shows it, a resize on the VT is refused until that CRTC is set again (`xrandr --output … --auto`,
or `--off`), since a kernel refusal on the way back could leave a second one shown. Off the VT,
where no CRTC is set, resizes are taken.

### Screens over 2048

A screen wider or taller than 2048 is over the 3D core's render maximum
([advertised target size](mesa/index.md#advertised-target-size)):

- Render composites of the 3D core ([EXA Render](mesa/x-rendering.md#exa-render)) and textured Xv
  ([Xv](mesa/x-rendering.md#xv)) draw through a staging pixmap.
- A GL window larger than 2048 (fullscreen across a 3200×1080 screen) draws through Mesa's
  [wide window stage](mesa/frames.md#wide-window-stage).

### Console framebuffer handover

A typed front replaces a legacy framebuffer of the pipe's mode: the console's, or X's own 32-bit
dumb buffer where the console's is not 32-bit XRGB or too small.

gma500's console drops to 16 bits when its one framebuffer for every lit output does not fit stolen
memory at 32 (for example with a 1080p monitor beside the panel).

Before X leaves the VT or exits, each CRTC gets the console's framebuffer and mode back (one the
console left unlit goes off). After a GPU loss X's framebuffers stay when it leaves the VT and
across a server regeneration, since the kernel would map no image of X's again.

When every lit CRTC ran in the console's mode over the console's own framebuffer, X keeps its
framebuffers, and their images stay mapped while it sleeps. The kernel then refuses (`EBUSY`)
another program's change to a legacy (dumb) framebuffer, or to another mode with one
([finish before a legacy change](kernel/display.md#static-source-and-cache-custody)).

## XVideo

The DDX exposes textured Xv and, when the plane is available, a hardware-overlay adaptor.

A VA client using `vaPutSurface` enters a separate API and can use these mechanisms through the VA
X11 backend. Capture the actual player output API before attributing a frame to an overlay.
[Xv formats and routing](mesa/x-rendering.md#xv),
[adaptor registration](../../src/xorg/poulsback_video.c).
