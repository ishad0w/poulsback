# Resources, surfaces and samplers

This page describes how the Gallium driver stores and shares graphics memory, and
how draws read it. It sits between Mesa's state tracker (st) and the
[winsys](../../reference/glossary.md#winsys): Gallium callbacks create images and
buffers, the driver keeps them in kernel [buffer objects](../../reference/glossary.md#buffer-object)
(BOs), and GPU draws bind them as textures or render targets.

Below you will find:

- the resource, fence and buffer callbacks and their limits;
- how buffer storage is suballocated, renamed and protected from GPU readers;
- sampler views, texture forms and the cases where the shader (USE) does work
  the texture unit cannot;
- render targets, depth attachments and mixed framebuffers;
- two coordinate corrections for LINEAR reads;
- GPU mipmap generation.

The frame writer and job submission are on [engine frames](frames.md#engine-frames).

## Gallium resource and imported-fence callbacks

This section covers resource creation, export and import, buffer callbacks and
fences: what each callback accepts, what it returns and when it refuses.

### Colour resources and export

Canonical colour resources are one-level, one-layer LINEAR B8G8R8A8/B8G8R8X8
images with FD import/export and CPU maps. Modifier allocation makes LINEAR images only: it takes a
list that holds LINEAR, whatever else is in it, or INVALID alone.

<a id="drawn-squares"></a>
A private one-level 2D square that is bound for exactly rendering and sampling starts as rows, like
any other. When the chip first draws into it, or copies into a quarter of it or more, it moves into
the unit's twiddled layout with its texels, once and for good (`poulsback_resource_target`). Small
pieces that are copied into it leave the rows, as each would load and store the whole level. The PBE
then writes the level that the sampler wraps and filters directly. Rows lose their POT shadow after
rendering and can need four nearest reads per filtered read under REPEAT: a draw into a square of
256 texels a side and a layer that repeats it took 58 ms on a GMA 500, and 6 ms twiddled.

The rule (`poulsback_texture_drawn_square`) takes BGRA8 and BGRX8 UNORM with a power-of-two side
from 128 through 512, and RGB565, RGBA4, RGB5_A1 and RGB5 UNORM from 32 through 512, with DEFAULT
usage and the state tracker's TEXTURING_MORE_LIKELY hint, which distinguishes GL textures from
renderbuffers. A direct Gallium allocation without the hint keeps rows, and so does every such
texture on an SGX545.

The trade-off is a separate draw to load the old colour where rows can use the sampled
background, and staging on a CPU map: the CPU writes or reads the texels through a second copy in
their order. That is why a texture that only the CPU writes keeps its rows, such as a light map,
which a game can change in each picture, and why larger squares do. At 1024 a side a write of the
whole texture and the draw after it took four times as long as with rows, and the unit's wrap saved
less than half of a draw. Smaller 32-bit targets keep rows for frequent short draws. The 2D core has
no such layout, so most plain copies from or into a twiddled square are draws of the 3D core
([Blits](draw-state.md#blits)).

The move makes new storage and waits for the jobs that still use the rows. An open frame that reads
them keeps them. The move is counted, and every context drops its kept texture words when the count
has changed: words of the rows could else be taken for the new storage. A square that is mapped, the
target of an open frame or without memory for the copy at that moment stays rows for good.

As for a private mip chain, there is no LINEAR descriptor for an export after the move. A caller
needing one requests SHARED, LINEAR or a modifier at creation. A square whose export was asked for
before keeps its rows. Imports, scanout, display targets and allocations with an explicit modifier list retain their
original layout.

`resource_get_param` supports plane/layer/level zero. It returns stride, offset,
modifier, plane count or an owned FD.

KMS handles are returned only in these cases:

- **New flippable scanout image.** For a newly created flippable scanout image on a
  primary node, it can also return the image's borrowed KMS handle in that node's
  namespace. Imported aliases share that owner.
- **Imported video plane.** An imported video plane on a primary node returns its
  BO's handle in that node's namespace, at its own pitch and offset, when the handle
  is asked of that plane's own resource in its `next` chain
  ([Wayland desktop](wayland.md#wayland-desktop)). `resource_get_param` takes any plane
  index of the chain, as `resource_get_handle` does. Its pitch, offset and modifier
  (LINEAR) come from the stored layout, so a render-node screen answers them too.

- **Other write-combined images and imports of one.** The image is imported into that node's
  namespace at the first request and closed with it.

Write-back images do not return KMS handles, and nothing does off a primary node. A request for one
on a non-texture image or on a video plane off a primary node is refused without a stderr line (GBM
and wlroots ask for every buffer, imports included).

The exception is a window image created on a primary node bound for scanout. The first such refusal
of a screen prints `poulsback: resource export (type 1 ...) refused (-95)`, since GBM would hand the
compositor handle 0 and its ADDFB2 would fail with ENOENT. `POULSBACK_TRACE` names each later one
with its size.

Lifetime and refusal rules for handles and FDs:

- A pending job retains the image and its handle. KMS waits on the BO's writer
  fences before showing it.
- Mapped, held or failed images refuse the handle.
- An FD export waits for the submitted jobs that still use the image, on its BO's
  fences, and then returns the dma-buf. An image with an open transfer, or one whose
  job failed, refuses it.
- Unsupported resource/query/map shapes refuse.

### Private mip chains and storage bounds

Ordinary laid-out textures of any sampled format and target (2D, cube, 3D, one level or a
chain) whose validated layout exceeds the shared-image bound use private storage in the 2D BO
class ([its kind of memory](#write-combined-texture-memory)), up to the winsys storage budget.

A mipmapped 2048 x 2048 BGRA8 texture is 21.3 MiB, a 512 RGBA16F cube chain 16.0 MiB, a 2048 x
2048 RGBA16F level 32 MiB.

The screen's `can_create_resource` answers as creation does, so st's proxy textures and its
glTexImage size check refuse only a layout past the budget (a mipmapped 2048 x 2048 RGBA32F,
85 MiB).

The UNORM and sRGB chains have the same layout and texture words but for the sRGB view's GAMMA bit
(word 0 bit 27).

| Storage | Bound |
| --- | --- |
| Private byte storage | the winsys storage budget (64 MiB) |
| Generic images, imports and explicit LINEAR allocations | their 16 MiB bound |
| Canonical PIPE_BUFFER allocations | the GENERAL BO class's 64 MiB individual bound |

A laid-out texture owns byte storage only, without image geometry, a LINEAR
descriptor or a shared handle, so its export refuses. A resource view gives a
level's and layer's dimensions, pitch, offset, plane count and span.

Transfers retain resources and serialize active aliases. A laid-out texture's
map is a linear copy of its box, written back at unmap. The screen's resource
domain keeps the largest released copy, up to 4 MiB, and the next map it fits
takes it (Z16 copies are still allocated per map): 32-bit glibc maps and unmaps
every allocation above 512 KiB
([reading GPU memory](../kernel/memory.md#reading-gpu-memory-on-atom)).

### Buffer allocation and out-of-memory

Uniform, vertex and index storage uses the buffer domain below
([buffer storage](#buffer-storage)). The 64 MiB bound on canonical PIPE_BUFFER
allocations applies independently of image layout limits. Their sum has no
userspace bound: the kernel's BO budget admits or refuses each creation.

When the kernel has no room (`ENOSPC`), a resource's creation and the new storage of
[a busy buffer](#writes-to-busy-storage) ask twice:

1. The first attempt asks without a wait.
2. The one retry comes after the screen has given back the storage it keeps idle, with the kernel's
   reclaim wait. That is the
   [storage kept for texture renames](#cpu-maps-of-textures-in-the-open-frame), the buffer storage
   whose jobs have ended, and the [empty slabs](#buffer-storage).

The storage of a context's own running jobs is not waited for here. A context's
[reclaim](frames.md#capacity-reclaim-and-split) waits for them first and then gives back the same
(`poulsback_resource_reclaim`), and so does
[a new context's engine](frames.md#shader-code-shared-between-contexts), without that wait.

The budget is the whole machine's, and the reclaim covers one screen: what other screens and
processes keep idle stays with them.

Large buffers get dedicated page-rounded BOs. A creation the kernel still refuses
returns no resource. Frontend paths that check the result report
`GL_OUT_OF_MEMORY`; Mesa's display-list vertex store (`vbo_save`) does not check it
and dereferences the missing buffer.

### Depth resources

Depth resources with attachment, sampler or both bindings carry canonical format,
size and sample metadata. First native use lazily allocates the same D24S8 layout
for logical Z16, Z24X8 or Z24S8; jobs retain their own native references.

The SGX545 has no such word: its planes are a 32-bit float a pixel and, for Z24S8 alone, one byte of
stencil a pixel behind them, both in rows (`stencil_apart` of [the core's
record](../../architecture/gpu-cores.md#where-the-cores-meet-the-driver)). They are never tiled, and
[a program reads the floats](#single-level-depth-textures) as they are. The CPU maps a copy in D24S8
words, of which the box is converted: `z24 = z * 16777215`, rounded, and back. In the 24-bit formats
a word whose depth the CPU leaves as it was keeps its float, so that an EQUAL test against what was
drawn there still passes.

Z16 is a view of those planes (2D only). The screen advertises
`mixed_color_depth_bits` so 16-bit depth configs pair with the 32-bit colour
formats. The CPU map converts, and a write keeps the stencil byte.

An attachment must match its resource's level, layer, dimensions (except in a mixed
framebuffer) and effective sample count. Foreign or unsupported surfaces refuse
before replacing references.

No format has two samples or more. `glRenderbufferStorageMultisample` takes one for a
colour renderbuffer. A draw to such a target goes out as to one that declares none, also
with GL's multisampling, which is on by default. Alpha to coverage and to one skip a draw
to it, by name. A depth buffer that declares a sample is refused when it is made.

Colour and depth attachments of different sizes in one framebuffer ([mixed
framebuffers](#mixed-framebuffers)) take any of the three depth
formats, which share the planes. A mipmapped depth level is staged as a level-0
image of the level's size ([depth mip chains](#depth-mip-chains)).

### Buffer callbacks

R8 `PIPE_BUFFER` operations support bounded upload, pattern clear and overlap-safe
copy, on the CPU.

- `clear_buffer` repeats an owned 1–16 byte pattern, including a partial tail.
- `resource_copy_region` between buffers supports same-domain 1D byte ranges only. Between textures
  the context's own hook copies on the CPU ([CPU routes](index.md#cpu-routes)).
- A buffer copy waits for another thread's open transfer of either buffer and is skipped when it
  [stays open](draw-state.md#maps-beside-open-calls).
- `clear_buffer` and a second map refuse only a range overlapping an open transfer, unless both
  only read: feedback and selection map an interleaved buffer once for each array. A write map with
  DISCARD_WHOLE_RESOURCE overlaps every open transfer.
- Foreign/image/depth resources and invalid spans refuse.

### Fences

A fence is a completion object that can also carry the error of its job (see
[completion](../../reference/glossary.md#completion)).

Fences support reference and a timed wait: libsync's `sync_wait`, then one
`SYNC_IOC_FILE_INFO` read of the status. A readable FD alone is not successful
completion.

- A wait returns once the status is terminal, a failed job's too.
- A stopped context's failure-only fence is finished at once.
- A flush whose work still waits for room hands out that fence too, but only after the context's
  last job has ended: a program may then write over what the job read.
- Callers read the error apart (`poulsback_fence_error`), so GL and EGL sync waits
  never spin on a failure.
- A context that has submitted no job flushes to its preallocated signalled fence,
  never NULL, because EGL's fence sync takes NULL for `EGL_BAD_ALLOC`. It is
  finished at once without error or I/O.
- GL sync objects (`GL_ARB_sync`, and `GL_APPLE_sync` in ES 1 and ES 2, which shares its enable)
  use the same fences. `glFenceSync` submits the open frame. `glWaitSync` waits on the CPU, since the
  driver has no GPU-side wait (`fence_server_sync`).

`caps.native_fence_fd` is on, so EGL offers `EGL_ANDROID_native_fence_sync`: every
job fence can be exported as a kernel sync-file.

- `fence_get_fd` hands the caller a new close-on-exec sync-file of the job (a failed
  job's error travels with it), or a duplicate of an imported one. For the signalled fence, and for a
  job that has succeeded, it exports a new signalled sync-file (a temporary `DRM_SYNCOBJ_CREATE_SIGNALED` syncobj). A failure-only fence
  has none (-1).
- `create_fence_fd` takes `PIPE_FD_TYPE_NATIVE_SYNC` only. It checks the fd once with
  `SYNC_IOC_FILE_INFO` and owns a duplicate, so the caller keeps its fd; waits on it
  poll that duplicate.
- A server wait (`fence_server_sync`) waits on the CPU; there is no GPU-side wait. A wait
  whose outcome is unknown (the sync-file's status query or poll failed) stops the
  context with the fence's error, as a job fence's does, or with `-EMFILE` where
  [no descriptor was left](frames.md#a-jobs-result) to read it; the following work does not run.
- Server signal, syncobj fds and a general external `flush_resource` handoff are not
  implemented.

### Completion ownership

Native submission prepares one completion owner before
[publication](../../reference/glossary.md#publication) and binds the queued
job once. The engine slot, winsys job and Gallium references share that
immutable owner.

Only a [validated result](frames.md#a-jobs-result) is cached; pending status and
status-query failures do not establish completion. The public wait's sticky error is
separate from this completion authority.

A reap asks the kernel once for all of its context's jobs, so its cost while they run is
one system call. Where the kernel's numbers do not serve, it looks at each unfinished job's
own fence.

### Buffer storage

`poulsback_slab.c` stores `PIPE_BUFFER` data in WB, GPU-snooped GENERAL BOs on the
resource domain's DRM file.

- A buffer up to 1 MiB gets a 256-byte-aligned span in a 1 MiB slab; a larger one
  gets its own BO.
- New/reused storage is zeroed. Storage that replaces busy storage is not, except as
  [Invalidated buffers](#invalidated-buffers) says.
- At most six empty slabs are retained (`POULSBACK_SLAB_KEEP`). They count in the BO budget, so
  [the reclaim](#buffer-allocation-and-out-of-memory) gives them all back.
- A suballocation returns only when its buffer is destroyed and its last GPU reader
  has finished.

#### Tracking GPU readers

Jobs have one increasing sequence per winsys client. The open frame reserves its
sequence. GPU draws mark each buffer read with it and pin it until the frame is
submitted or dropped.

Completion counts submitted jobs only, so another context's open frame holds only
the storage it reads. Reaping reports completion before busy checks and before each
buffer creation, because a stream uploader's UNSYNCHRONIZED maps make no busy check.
The GPU only reads these buffers, so CPU reads need no GPU wait.

#### Writes to busy storage

A write must not overwrite bytes that a GPU job can still read.

- **Rename.** Writes to busy storage by subdata, discard maps, clear or copy
  destination rename it and preserve bytes outside the write. The old span lives
  through its reader's completion. Without room for the new one, also after
  [the retry](#buffer-allocation-and-out-of-memory), a map returns `NULL` and the buffer
  keeps its storage.
- **In place.** `UNSYNCHRONIZED` range writes stay in place. The exception is a buffer
  whose [invalidation](#invalidated-buffers) kept busy storage. Writes of bytes that no
  job reads stay in place too, a map's without a wait: bytes that nothing has written
  before, and others of a [buffer written in parts](#buffers-written-in-parts).
- **Wait.** Other synchronized write maps flush, then wait without a deadline on the
  fences the storage's BO reservation holds (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`), so
  jobs of every context and process count. A hung job ends at the kernel's job
  timeout with `-EIO`, the loss. Storage still busy over an idle BO twice (another
  context's open frame reads it) renames, keeping every byte.
- **No block.** `DONTBLOCK` refuses.
- **Open transfer.** A buffer with an open transfer is never renamed (the transfer's
  pointer stays valid). A second write map beside it, a discard included, waits the
  same way and is refused with `-EBUSY` while the storage stays busy.

#### Buffers written in parts

A program may write a few bytes into a large buffer before each draw and draw those, as
Direct3D programs do. Each write finds the storage busy, though no job reads the bytes. A
renaming would copy the whole buffer at each draw, and a map would wait.

The first such write still renames the storage or waits, unless it is idle. From then on the
storage notes what jobs read, and a write of other bytes goes in place:

- **Small fetches are copied.** A draw that fetches at most `POULSBACK_COPIED_BYTES` bytes takes a
  copy as it is planned, and puts that into the frame's stream as it does a user pointer's bytes.
  No job then reads the storage. The copy is made under the lock of the screen's buffers, as
  another context may replace storage that no job reads at any other moment. After
  `COPIED_FETCHES` fetches without a write this ends until the next one.
- **The hull of the others is noted**, `read_first` to `read_end` in
  [poulsback_slab.h](../../../src/gallium/mesa/poulsback/poulsback_slab.h): a larger fetch, a
  direct index list, or everything for any other use. A write inside it renames or waits as
  before, and the hull starts empty again, as it also does when a write finds the storage idle.

Nothing is noted for a buffer that is not written again in part once a job has read it, nor
for one that is always written or invalidated whole. The screen counts the buffers whose fetches may
be copied, and a draw looks at its own only while there are some.

#### Invalidated buffers

`caps.invalidate_buffer` makes Mesa keep a buffer's resource and call `invalidate_resource`
(`poulsback_resource_buffer_invalidate`) in these cases, when the application has not mapped the
buffer:

- `glBufferData` without data and with the buffer's current size, usage and storage flags. Mesa's
  own `glBegin` vertex buffer is refilled this way once it is full and unmapped;
- `glInvalidateBufferData`, and `glInvalidateBufferSubData` of the whole buffer.

A partial `glInvalidateBufferSubData` does nothing, and maps do not depend on the capability.
Mesa writes the buffer unsynchronized afterwards, so no reader queued before may be left on
its storage. The context first draws its open calls, then:

| Buffer | Result |
| --- | --- |
| Nothing written since it was created or last invalidated | Nothing changes |
| Idle | The storage stays, and its bytes count as never written |
| Read by a submitted job or any context's open frame | New storage without a copy; the old one lives through its readers' completion |
| Busy, and mapped by a transfer or without memory for new storage | Storage and bytes stay. `UNSYNCHRONIZED` writes are then synchronized until one replaces the storage or finds it idle. Their map returns `NULL` when a discarding write still has no memory, when another context's open frame reads the storage and a transfer is open or memory is short, or when `DONTBLOCK` would have to wait |

Draws look up a buffer's storage each time, and results computed from its bytes are keyed by its
write count, which an invalidation changes; the bindings stay valid.

The new storage may be slab space that another buffer used. It is zeroed unless the caller is the
only context of the screen that has written buffer bytes, so an invalidation never shows a context
bytes that a context outside its share group wrote. A buffer over 1 MiB gets a new BO, which the
kernel zeroes.

`poulsback-vertex-upload` and `poulsback-draw-runs` check these cases
([Gallium fixtures](../../development/tests.md#gallium-fixtures)).

#### Transfers of textures

A transfer maps the box for the CPU:

- A stride image is mapped in place.
- A texture in the GPU's twiddled or stride layout is mapped in place when its own rows are what the transfer asks for
  (`poulsback_texture_rows`): a stride layout of one plane in the format's own bytes, such as an L8
  video plane. RGBA8 and BGRX8 are stored as BGRA8, so they are not.
- Any other laid-out box is a copy in linear rows. It is read first unless the caller discards the
  box, and written back at the unmap.

A read map waits for the jobs that write the texture, a write map also for those that sample it.

#### CPU maps of textures in the open frame

A CPU map of a texture the open frame draws into, or a read map of one it samples,
submits the frame first.

A write map (subdata included) of a private texture whose current storage the open
frame samples renames it instead ([CPU routes](index.md#cpu-routes)). A private
texture is a stride image or one in EMGD's layouts; it is never imported, exported,
shared or scanout. The rename needs all of these:

- no queued job writes or copies from it, nor does another context's open frame or a copy not yet
  submitted write it;
- no slice or transfer owns it;
- it holds at most 1 MiB, unless the write replaces every byte;
- the frame's renames stay within 4 MiB.

New storage takes a copy of every byte (none when the write replaces them all) and
then the write. The frame and earlier jobs keep the old storage (and its POT shadow),
so the draws before the write sample the old texels and the frame is not split. A
later write before the frame samples the texture again goes straight into the new
storage.

When the frame holds only the texture's POT shadow or apron copy (a REPEAT read,
never the image itself), no queued job writes, copies or samples the image and no other
context's open frame or unsubmitted copy writes it, the shadow is given up instead:

- the frame keeps its reference to it;
- the write goes into the image in place with no copy;
- the next draw builds a new shadow generation;
- its bytes are charged to the same 4 MiB budget.

A write that replaces the whole image renames it with no copy also when no open frame
samples it but a submitted job still does (`poulsback_resource_sampled_pending`), under the
same conditions and budget: the job keeps the old storage and the CPU does not wait for it.

Write-back storage that a rename replaces stays with the texture; write-combined storage does not
([below](#write-combined-texture-memory)). The next rename takes it once no frame holds it and no
job uses it, so a texture that is rewritten every frame alternates between two BOs.
All textures of a screen keep at most 8 MiB so, the renames of two frames: a rename that would pass
it first gives back what the others keep. [The reclaim](#buffer-allocation-and-out-of-memory) gives
back all of it, and a texture's export its own.

Any other case, or a refused allocation, submits the frame first.

#### Shadow and apron copies

A POT shadow or apron copy that a submitted job samples (`poulsback_ws_image_jobs`) is
never written in place. The next draw after a write of its texture rebuilds into fresh
storage, and the job keeps the old one. So the CPU does not wait for the GPU, and each
texture's shadows stay bounded by the jobs in flight plus one.

The given-up write-back shadows stay with the texture as spares (at most the engine's
frame slots plus one). Fresh storage is a spare that no reference other than the spare's
and no submitted job holds, so once the versions in flight exist a rebuild makes no
BO.

When only boxes of a one-level stride image's texels changed since the last build (an apron copy:
rows that do not wrap), the rebuild refreshes only their part of a write-back shadow: in place when
no job samples the shadow, else in a copy of it. A write-combined one, the first, is given up and
built again whole.

That copy is one memcpy between the two maps, both open at once (one CPU access per image). A POT
stride image's rows go from its own map into the shadow, with no staging.

Up to eight written boxes stay apart (`SHADOW_BOXES`), so small pieces scattered over a large
texture, as a game renews its light maps, cost their own texels. Two boxes are joined where the box
around both has no more texels than the two together: an upload by rows, or by squares side by side,
ends as one box. A ninth is joined where that adds the fewest texels. Boxes that cross
may stay apart, and what they share is then tiled twice. Where the parts have as many texels as the
texture, it is rebuilt whole, as after a write of every texel. An apron copy refreshes one band of
rows around all boxes.

A shadow or copy that no memory is found for is not given up for good. Where USE has a form for it
(below), the draw reads the texture without the copy, and so do the frame's other draws, whose words
are kept: asking again would read the whole texture through the CPU at each of them. The end of the
frame drops those words, and the next frame's first draw asks again. A draw without such a form is
skipped.

A nearest-filtered NPOT chain refused its container is read by its stride levels where USE has that
form (BGRA8), and takes no POT shadow in its place: one that stands keeps the container away, and
its texels are resampled. A chain of another format takes the shadow, as its draw would be refused
without one, and keeps it.

#### Write-combined texture memory

The chip reaches a write-back page through a snoop of the processor's cache, and a write-combined
one without. Texels that the CPU has finished with are therefore write-combined. The CPU reads such
memory at about a sixth of the speed, and with musl on the Atom Z5xx at a seventeenth or less
([why](../kernel/memory.md#reading-gpu-memory-on-atom)), so the driver reads a texture's there once
at most for the CPU's own use, and once for each copy into a shared BO or out of it (below).

Frames per second over the whole screen, beside the same driver with every texture write-back:

| Chip | OpenArena | Quake, lava | Quake | Doom | DarkPlaces |
| --- | --- | --- | --- | --- | --- |
| GMA 500 | +5 to +15 % | +8 to +19 % | +2 to +7 % | +1 to +3 % | 0 to +1 % |
| GMA 600 | +14 % | +13 % | +3 % | +3 % | 0 to +1 % |
| Tunnel Creek | +8 % | +6 % | +2 % | no difference | 0 to +1 % |

A window gains less. One whose speed the processor limits can lose: up to 3 % in OpenArena on one
GMA 500 machine.

| Storage | Memory |
| --- | --- |
| A texture's POT shadow, container or apron copy | Write-combined until the texels change. Every later one is write-back, as a refresh of parts reads the shadow before it. The write-combined one is no spare and ends with the last job that samples it, so a texture holds the two at once no longer than it holds two versions of a write-back copy |
| Own storage of a laid-out colour texture | Write-back as made. It moves to write-combined memory in the second picture that draws it, and back at the CPU's next use (below) |
| The levels of a mipmapped depth texture | Write-back: nothing moves them |
| The rows of a stride image | Write-back: the CPU reads them for each shadow |
| The copy of an import with a foreign pitch | Write-back: it is written again in each frame |
| Any of these up to 16 KiB except recurring samplers under BO pressure | Write-back: a BO of its own and its pages' attributes cost some 0.1 ms, and so few texels save a few microseconds a frame (estimated: a move pays after about 20 frames at 16 KiB, after 12 to 14 from 256 KiB on) |

A new copy for which there is no memory leaves the draw to the texture's rows, as above. The rule is
the same for every chip.

**Ordinary moves of own storage** (`poulsback_resource_texture_move`): in the second picture that draws
from it, when texture words are derived, or when it is bound as a target that the chip itself
writes. A texture of one picture would never pay for its move. A target does not wait, as each later
picture may find a job that writes it. A picture ends at its swap, or after 64 frames without one. A
pass that makes the texture's levels does not count as a draw of it.

New storage takes every byte. The open frame and the jobs that read the old storage keep it until
they end, and it is no spare. So loading a texture and making its levels on the CPU cost what they
cost in write-back memory.

- A picture moves 3 MiB at most, or one larger texture of up to 6 MiB. A small one counts as 64 KiB.
  A target counts, but moves in any case. The rest is drawn from where it is: the words of a texture
  that still has to move last until the picture ends, and the next picture asks again.
- During the copy both kinds of storage exist. The move limit counts texture bytes.
  A shared BO also reserves room for its unused slots.
- A texture does not move while a transfer is open, or while a frame, a slice or a 2D copy writes
  it. That counts from before the frame or the slice takes the storage's address, for the draw that
  loads the old texels, until its last job has ended. In that time no context gives the texture other
  storage, by a move, a return or a rename. Else the frame would load from one storage and store into
  another, and what a second context uploads between the two would be lost.
- A texture never moves if it is shared or exported, if the kernel had no memory for the move, or
  once the CPU has read it, or changed storage of up to 1 MiB, after its first draw: through a map,
  to make its levels, as the source of a copy, or as a level that is drawn through a stride image.

**It comes back for good**, with one slow read, before the CPU reads it (a read map, a write map
that does not discard its box, levels made on the CPU, a copy made from it) or writes storage of up
to 1 MiB. A write that replaces every texel takes new write-back storage without that read. The CPU
writes larger storage where it is, which reads nothing. Returns have no limit for a picture, as an
access of the CPU waits for each. A move or a return that finds no memory leaves the texture as it
was.

**Packing private samplers.** A job using at least 85% of its available extra
BO entries, including the unused arena places of the kinds of draw, enables packing for the rest
of its picture and the next. The latter covers the ordinary delay before a new
sampler moves. A quiet picture ends the prediction. Existing slots stay intact.

The first successful crowded submission outside a mipmap pass records its
standalone sampler handles in a 256-entry direct-mapped table in the context.
The table retains no storage. A collision may hide a match and a recycled
handle may suggest a different resource. Each move still requires the current
held image under the resource lock, without a writer or an open transfer.

- During ordinary moves after the first in a picture, eligible textures may
  share a BO. A target move or a failed pack uses separate storage.
- After submission, images seen in the previous picture's crowded job can
  also move from dedicated write-combined storage, or from write-back storage
  for textures of up to 16 KiB. This pass skips pictures that have already
  paid for moves. It uses at most 256 KiB of the usual 3 MiB budget with a
  minimum charge of 64 KiB per image. Failure leaves the original image
  intact and stops this pass.

Only private sampled 2D textures up to 128 KiB in the chip's own layouts qualify.
Their only other allowed binding is as a render target. A one-level RGBA8 texture is rows of
texels and stays where it is, unless it is a [square that was drawn into](#drawn-squares).
The levels and texel layout stay intact.
A texture that the application has deleted is not copied, nor one that a job has
written since it was packed: it may be written in the next picture again.
GPU addresses and CPU mappings start at the image's slot. The job lists the
common handle once.

Slots have the same size rounded up to 4 KiB. A BO holds one slot plus
as many more as fit in 192 KiB, up to four in total. Four 24 KiB slots
take 96 KiB, three 88 KiB slots take 264 KiB. A BO takes at most 288 KiB
and a single survivor can hold at most 192 KiB of unused space. Each page
count has one candidate BO with no reference of its own. The last view
releases the BO. Unused slots of a BO that is no candidate stay unused until
another of its images goes, so textures deleted in large numbers can leave up to
four times the bytes of the packed ones that remain, which a reclaim cannot give
back.
A fresh slot is immediately writable. A freed one is eligible only after the
parent's last submitted use has completed. Later CPU accesses synchronise on the
whole handle. A writable GPU target takes its own copy before acquisition, so
earlier draws retain their original slots. Packed images cannot be exported.

The Gallium fixtures `test_image_buffers.c` and `test_texture_memory.c` check
slot reuse, final release and the separate addresses of images on one handle.

## Surface and sampler ownership

This section covers who owns sampler and view objects, which format
reinterpretations a sampler view may make, how GPU draws read each texture form, and
how render targets are bound.

### Object lifetime

Sampler objects own copied descriptors; views retain resources and creator contexts.
Deleted objects remain alive while bound. A context has no object budget, and any GL
LOD values are taken (the texture words clamp them). Framebuffer surface replacement
validates the canonical resource before changing references.

### Format twins in sampler views

Sampler views may select the linear or sRGB twin of these storage formats:

- BGRA8, BGRX8;
- DXT1 RGB, DXT1 RGBA, DXT3 RGBA, DXT5 RGBA.

Each pair has identical channels, blocks and native layout. The view controls gamma
decoding, result form and swizzle; the resource keeps its format, allocation and
mip/face offsets.

RGB5 uses B5G5R5X1 storage with the same layout and target form as RGB5_A1, but
sampler views return alpha one and destination blending treats alpha as one. RGB5_A1
retains its stored alpha. The unused bit is not an alpha channel.

A BGRX8 sampler view may also ignore BGRA8 storage's alpha, as required by GLX RGB
texture-from-pixmap binding. The existing view swizzle supplies alpha one; storage
and ownership stay unchanged. The reverse view is refused.

Other format reinterpretations and render-target format changes are refused.

### Sampler units in GPU draws

GPU backend draws resolve only the sampler units their shader reads. This section
lists, per texture form, which reads the texture unit performs itself, which the
shader emulates in USE (the [shader execution engine](../../reference/glossary.md)),
and which are refused.

#### Plain 2D images

The current resource path accepts single-level 2D B8G8R8A8/B8G8R8X8 images, with rows
padded to 32 texels, normalized coordinates and component swizzles.

A linear RGB dma-buf with a different pitch can be sampled through a copy at the
texture's natural pitch. The copy is kept for the open frame. Client memory and export
retain the original layout. As a render target it is refused: the frame writer ends a linear
frame with depth only at the pitch of its width (padded to 32 texels) or under a depth of its own
pitch, and the context asks for no other. Its draws and clears are skipped
with that reason, a blit that would draw into it goes through the CPU, and the context goes on.
A target over 2048 a side is drawn through its [stage](frames.md#wide-window-stage), so its rows may
be wider.

A rectangle texture is one of these: Mesa exposes rectangle textures to every driver,
and the screen's `texrect` cap is off, so st normalizes their coordinates.

#### Wrap modes and filtering

| Wrap | Filters accepted |
| --- | --- |
| CLAMP_TO_EDGE | any, different minification and magnification filters included |
| GL_CLAMP, REPEAT, MIRRORED_REPEAT, CLAMP_TO_BORDER | any; different ones [by the LOD in USE](../compiler/fragment.md#one-level-under-two-filters). Nearest GL_CLAMP is CLAMP_TO_EDGE; repeats wrap coordinates in USE before a dependent read; a border read clamps, and USE takes the border colour outside [0, 1) |

<a id="textures-by-core"></a>
**By core.** A texture is stored and named as the GPU's core has it (`struct sgx_frame_core`), and
`struct poulsback_texture_facts` says what its unit does itself. This page describes the SGX535's
unit. An SGX545 differs in six points:

| Fact | SGX535 | SGX545 |
| --- | --- | --- |
| Levels, faces and slices of any size | Of power-of-two sides alone: others lie in rows, padded, or decoded from DXT, and a mipmapped one is read from a copy or level by level in USE | As they are, with the unit's repeat and mirror. Nothing is padded, copied or decoded for its size |
| Rows of any pitch | At the stride layout's pitch alone; an import at another one is read from a copy | In place |
| Two filters over rows | In the words, [with a bias](#two-filters-over-rows) | One filter. A texture that the CPU wrote is read from its twiddled shadow, at its own size ([CPU routes](index.md#cpu-routes)). One that was rendered to or shared has none, and USE filters by the LOD |
| sRGB | The unit decodes behind its filter | USE decodes behind the unit's filter |
| Rendering into a [volume's slice](#rendering-into-volume-slices) | Yes | Refused by name: the jobs know the order of a volume that is twiddled as a whole, not in tiles |
| DXT3 and DXT5 blocks whose first end colour is not the larger one | Read as GL has them | Stored in the other order ([below](#block-order)) |

A one-level BGRA8 texture that repeats and that the CPU wrote is read from that shadow, too, and the
unit wraps it: an SGX535 does so for power-of-two sides alone. Other rows repeat in USE on either
core. The [coordinate bias](#linear-coordinate-bias) wants CLAMP_TO_EDGE on S and on T. So that
shadow, and any other tiles that repeat or mirror on one axis or on both, are read without it: a
linear read is up to 1/64 texel low on each axis that is not a power of two, a clamped one too, and
in a vertex program as well. An SGX535 filters those reads in USE, or with a bias. Two reads have
less than on the SGX535. A view of several levels of a chain with one or two bytes a texel is
refused ("a texture's image or words") where it begins at a level that lies off a word boundary, as
the descriptor's address is a word's. And an sRGB chain has the whole levels of MIN_LOD and MAX_LOD
alone, since USE decodes it and so gives it no
[fraction](../compiler/fragment.md#fractional-colour-lod). What no program on an SGX545 has shown
yet is [on the hardware page](../../hardware/3d.md#texture-memory-of-the-sgx545).

<a id="block-order"></a>
**Block order.** An SGX545 has the four colours of a DXT3 or DXT5 block only where the first end
colour is the larger number ([hardware](../../hardware/3d.md#texture-memory-of-the-sgx545)). The
unmap (`poulsback_texture_order_blocks`) stores every other block with its ends exchanged and its
indices renamed, and one with two equal ends and an index 3 with index 0 throughout. The colours are
GL's. `glGetCompressedTexImage` then returns the stored block, which decodes to the same colours but
is not the program's own bytes: keeping those would cost such a texture half its size again, for a
call that is rare. The test `texture` checks both orders.

<a id="two-filters-over-rows"></a>
**Two filters over rows.** GL reads an LOD of 0 or less with the magnification filter, and one up to
0.5 where that is LINEAR beside `NEAREST_MIPMAP_*`. The texture unit changes at 0 on a twiddled
texture. On one in rows it counts the LOD as if each side were the next power of two, so it changes
to the minification filter too early, by the larger of the two sides' distances to it: 0.92 of a
level at 1920 x 1080, 0.68 at 1280 x 800 (measured on GMA 500 and 600 with 60 x 34, 60 x 20 and 20 x
60). A window drawn at its own size under min LINEAR and mag NEAREST, as sway asks for it, was
filtered so, with up to 4/64 of its neighbours in each pixel.

A fragment read's words therefore take that distance off their LOD bias
(`sgx535_texture_rows_bias`). The bias counts in eighths of a level, so the change is not at 0 but
within an eighth of it, and for a `NEAREST_MIPMAP_*` filter not at GL's 0.5. It is rounded to the
side on which a read at LOD 0 is NEAREST:

| Filters | Rounded | What differs from GL |
| --- | --- | --- |
| min LINEAR, mag NEAREST | up | a read shrunk by less than an eighth of a level (9 per cent) may be NEAREST |
| min NEAREST, mag LINEAR | down | a read enlarged by less than that, or not at all, may be NEAREST |

Without the bias almost a whole level was read with the wrong filter. LINEAR at LOD 0 would be worse
than NEAREST, which is exact there: the unit's coordinates are not exact ([linear coordinate
bias](#linear-coordinate-bias)). A texture that is scaled on one axis alone may change earlier or
later, as the bias is one for both. The words hold no bias below -3.875: under a sampler's bias
below about -2.9 only a part of the distance comes off, and at -3.875 none. A read at an explicit
LOD counts no sides and gets the bias back. Vertex reads keep their words: what their LOD does with
the bias is not measured.

Under equal linear filters in a fragment read of a 2D (not sRGB) image:

- the texture unit filters a MIRRORED_REPEAT axis after the USE fold (GL's taps
  across the fold are the edge texels its CLAMP_TO_EDGE reads);
- REPEAT on both axes of an image with a side that is not a power of two reads an
  apron copy: (w + 2) x (h + 2) stride texels whose one-texel border holds each
  edge's wrapped neighbours. The coordinate is wrapped in USE and mapped into the
  copy's texels (`poulsback_resource_apron_acquire`).

    The copy is kept, dirtied and disqualified as a POT shadow, and dropped when
    rebuilt twice within eight jobs of its previous build.

Both maps add 1/128 texel on a wrapped or folded axis: the unit samples an exact
texel centre 1/64 texel low otherwise. A clamped axis takes
the [linear coordinate bias](#linear-coordinate-bias). A draw that stays inside the
texel-centre box reads such an image without the copy
([below](#npot-repeat-inside-the-box)). Other mixes keep the USE filter below.

Laid-out POT textures also use their canonical mip levels, cube faces and volume
storage with hardware addressing.

A fragment read (of BGRA8 and BGRX8 also a vertex read) of a one-level 2D stride image with
power-of-two sides up to 2048, not sRGB, with REPEAT or MIRRORED_REPEAT on an axis (and no border or filtered GL_CLAMP on the other) first tries the image's
twiddled POT shadow, where the texture unit wraps and filters, each of the two filters its own
([CPU routes](index.md#cpu-routes)). The folds above serve the other images, and those without a
shadow (rendered to or shared); under different filters USE then reads and wraps every tap.

#### Float textures

A laid-out 2D RGBA16F or RGBA32F texture (two or four planes, sampled only) is
filtered by the texture unit only for RGBA16F under the hardware's wraps (a twiddled
texture's REPEAT, MIRRORED_REPEAT and CLAMP_TO_EDGE, a stride surface's
CLAMP_TO_EDGE), with any mip filter.

Its half-float filtering is a measured hardware property (observed only; no
source states the precision):

- the bilinear weights are the texel-space fraction truncated to 6 bits per axis;
- the filtered result is rounded to fp16 before the shader sees it.

It reproduces every byte measured on both chips, up to 3.49 LSB of an 8-bit target from an exact
fp32 filter such as llvmpipe's.

The same 6-bit weight truncation holds for every read the texture unit filters, in 8-bit formats too,
along a volume's third axis (a REPEAT blend of its last and first slices) and in the vertex stage
(measured on GMA 500): a filtered value can differ from an exact bilinear one by up to the difference
of two neighbouring texels divided by 64.

Every other filtered read of one level is a bilinear read in USE over nearest texture
reads, one per plane and tap ([compiler](../compiler/fragment.md#fragment-backend));
the sampler words then filter nearest. That covers a stride surface's REPEAT and
MIRRORED_REPEAT, CLAMP_TO_BORDER, GL_CLAMP, and every wrap of RGBA32F, whose planes
the unit does not filter.

In a fragment read, an RGBA32F texture has no form, and is refused by name ("a filtered RGBA32F
texture"), where its read may take more than one level under any other filters than nearest ones
with NEAREST_MIPMAP_NEAREST, and as a cube or a volume under any linear filter. Of two filters the
one that the [LOD clamps leave](#lod-clamps-that-leave-one-of-two-filters) counts.

One level has nothing to blend with, so there its mip filter counts only where the LOD chooses
between two filters. That holds for the border colour as well, which is USE's in every format.

#### GL_CLAMP on levels

A filtered GL_CLAMP read of twiddled levels the texture unit filters itself (under a
mipmap filter, from a first level above 0, or one level under different minification
and magnification filters) clamps to the edge instead: the unit's CLAMP_TO_EDGE, as
NVIDIA's drivers do by default.

GL blends the border colour into the outer half texel of each level; no USE form
over the unit's levels reads that half texel.

One level read bilinear in USE keeps GL's GL_CLAMP, and so does a BGRA8 stride chain, but no sRGB
one, with linear filters and a LINEAR mip filter ([level
selection](#level-selection-on-stride-chains)).

A fragment program's other reads of a stride (non-twiddled) chain across its levels under a linear
filter and GL_CLAMP are refused.

#### LOD clamps that leave one of two filters

A fragment read whose [LOD clamps leave one](../compiler/fragment.md#lod-and-level-selection) of two
different filters takes a form for that filter. Words hold whole levels, and those of a chain in
rows one level. A read whose clamps leave more is refused by name ("... whose LOD clamps leave one of
two filters and more than its words hold"), as no other form reads it:

- a padded cube, where a LINEAR mip filter would blend a part of level 1 in (a MAX_LOD below 1);
- a 2D chain in rows that reads its own levels under any wrap but CLAMP_TO_EDGE on both axes, where
  several levels are left, or one and a part of the next (a MIN_LOD and a MAX_LOD of 1.5 under a
  LINEAR mip filter). REPEAT and MIRRORED_REPEAT read the own levels where the MAX_LOD is below 1 or
  the chain has [no copy](#bgra8-stride-mip-chains-with-a-linear-mip-filter), GL_CLAMP and
  CLAMP_TO_BORDER always;
- twiddled 2D levels under CLAMP_TO_BORDER, where a LINEAR mip filter has a MIN_LOD or a MAX_LOD with
  a fraction, or where the words start below the level that GL reads at a MIN_LOD under
  `NEAREST_MIPMAP_*` (`words_min_lod`: 3.75, or 2.75 with a bias of -1);
- a 2D texture or a volume of RGBA32F, where they start below that level. A cube of it is read: USE
  has its LOD.

Under CLAMP_TO_EDGE on both axes a chain in rows without a copy is read where the clamps leave one
level, or one and a part of the next, which is dropped. Several whole levels are refused there, as "a
texture's image or words".

USE blends the levels of a 2D BGRA8 chain in rows, not sRGB, under a LINEAR mip filter, so that
one is read with every clamp. Inside control flow one read has a shorter form: under two filters and
CLAMP_TO_EDGE on both axes, with a whole MIN_LOD and a MAX_LOD before the next level (3 and 3.5). It
takes the MIN_LOD's level, without the part of the next (`held_level_texture`).

#### Volumes and borders

A POT volume with nearest min/mag filtering accepts border wrapping independently on S/T/R where the
read takes one level: without a mip filter, or of a view of one level. The GPU tests coordinates
below 0 or at least 1, clamps the sampled border axes, and selects the border colour after format
conversion. On every target the border colour of a normalized format, a depth one's included, is
clamped to [0, 1] in the draw's constants; RGBA16F and RGBA32F take it as set.

A read of one level of a single-plane POT volume with equal linear filters uses eight nearest
reads in USE for CLAMP_TO_BORDER on any axis, including mixed hardware wraps. So does GL_CLAMP
without a border, of the first level and without a mip filter.

Borders of RGBA16F and RGBA32F volumes work with nearest filters only; under linear ones they
are refused, and a filtered GL_CLAMP on RGBA16F is the texture unit's edge clamp
([GL_CLAMP on levels](#gl_clamp-on-levels)). Cube direction coordinates do not take this override.

#### NPOT cubes

A cube whose side is not a power of two is stored padded
([texture memory](../../hardware/3d.md#texture-memory)) and transfers to it work. A
draw's read of it maps the direction into its logical texels in USE
([HW-TEX-005](../../re/register.md#hw-tex-005--a-cube-of-a-side-that-is-not-a-power-of-two))
in three cases:

- one level under equal minification and magnification filters (with any mip
  filter, LOD bias or minimum LOD);
- a cube stored with one level under different filters, without a mip filter;
- a mipmapped chain only under nearest filters and NEAREST_MIPMAP_NEAREST.

The last two take no sampler LOD bias, no minimum LOD above 0 and no maximum LOD of 0 or less, but
for clamps that leave one of two filters: that read is one under
[equal filters](../compiler/fragment.md#lod-and-level-selection), and refused where they leave [a
part of level 1](#lod-clamps-that-leave-one-of-two-filters) too.

The other forms, different filters on a mipmapped cube among them, are refused by
name.

A face level is a render target. Its logical level sits in the top-left corner of
the stored level, so a twiddled target keeps the stored level's PBE surface size and
line stride with the clip at the logical size, the
[mixed-framebuffer](#mixed-framebuffers) sub-rectangle write, not measured on a
device. Stored levels under 16 x 16 render through the copied route.

A power-of-two cube's mipmapped chain read by a fragment program under nearest filters and
NEAREST_MIPMAP_NEAREST is read at a LOD that USE computes ([its
level](../compiler/fragment.md#the-level-of-a-power-of-two-cube)). With the texture unit's own LOD,
rows on a face edge read a neighbouring level's colour, and so they do in the reads that keep it:
those inside control flow, and those under a linear image or mipmap filter, the usual ones of a sky
or a reflection, where USE's LOD would cost 39 instructions a pixel. In these the fraction of a
minimum LOD between 0 and 1 has no effect either. A read with a LOD of its own takes that LOD, raised
to the minimum where the chain is read under nearest filters and NEAREST_MIPMAP_NEAREST.

A view from a level above 0, and a minimum LOD of 1 or more, have a form of their own (`POT_BASE`)
under any filters whose minification and magnification agree. A vertex program's read has it under
nearest filters without GL_LINEAR between levels.

#### Cube map edges

A linear read within half a texel of a face's edge weights two texels across it. Under REPEAT and
MIRRORED_REPEAT the unit takes them from the face that lies there on the cube, so no seam shows; GL
2.1 wraps the coordinate within the face, and takes the texels at its opposite edge or repeats the
edge's own. The driver leaves this to the unit: GL's own rule would take four nearest reads and
their weights in USE, and shows a seam. CLAMP_TO_EDGE repeats the face's edge texel, as GL has it,
and is what a cube map with a side that is not a power of two always takes. `seamless_cube_map`
stays false: the unit's texels at a cube's corners are not known.

#### NPOT volumes

A single-plane, uncompressed NPOT volume is padded independently per axis.
USE wraps and maps logical coordinates into the stored volume for reads without a shader bias.

| Sampler state | Read |
| --- | --- |
| Equal nearest or equal linear minification and magnification at its selected base level, no mip filter; with a border also a mip filter on a view of one level | accepted |
| Different minification and magnification filters (no GL_CLAMP or LOD bias, no LOD clamp but one that leaves one filter, which makes equal ones) | the bilinear read in USE, which picks per pixel from rho squared of the logical volume (GL's c is 0): its nearest form where the chosen filter is NEAREST; the native words are the equal-linear read's |
| A mip filter (no GL_CLAMP or border) | GL's lambda (bias and LOD clamp included), filter and level(s) computed in USE; each level read through its own words ([HW-TEX-006](../../re/register.md#hw-tex-006--a-padded-volumes-level-words)), a LINEAR mip filter two levels blended |

A draw of the mip-filtered form is charged to the job's sum. A large one goes in bands; one whose
band is still estimated past a draw's budget is refused by name
([its charge](../compiler/index.md#mip-filtered-padded-volume-reads)).

sRGB NPOT volume reads take equal nearest filters without a mip filter only. An explicit LOD takes
the place of GL's lambda in each of these reads (a [vertex program's](#vertex-texture-reads) have
forms of their own); compressed and multiplane NPOT volumes are not allocated.

A single-level whole-volume 3D sampler view accepts either layer spelling, `0..0` or
`0..depth(level)-1`, with identical native words. Sliced views and a nonzero layer
range across levels are refused.

#### Rendering into volume slices

BGRA8 and BGRX8 volume slices render through an ordinary padded 2D staging image. A BGRX8 volume's
fourth byte is copied as the staging image wrote it; no read returns it (its alpha reads one), and
the destination alpha of a draw into the slice blends as one (the surface's format). sRGB volumes have
the same texels, which only their sampler decodes, and st attaches a slice as the UNORM twin.

The 16-bit forms and A8, which a 2D framebuffer renders, have no 3D claim: st stores their volumes
as BGRA8 or BGRX8, so a slice of any volume that makes a complete framebuffer renders
(fixture `poulsback-framebuffer-formats`).

The formats st still keeps on a volume (L8, LA8, I8, float) have no slice target and make no
complete framebuffer (st's check asks a 2D render target of their format).

A private GPU frame preserves the full physical mip in padded linear scratch and replaces the
selected logical slice, in bands of at most 2^17 scratch texels per job (64 rows of a 2048-texel
scratch: a 128^3 mip takes 16 jobs; in one job it would come near the kernel's 2 s job timeout). An
exact-span ARGB8888 GXcopy commits that mip to canonical storage.

On a GPU [without a 2D core](../../architecture/gpu-cores.md#without-a-2d-core) the same jobs render
into the canonical mip itself, with no scratch and no copy. The scratch has the mip's own word order,
so each pixel reads the word it replaces and no other, as a frame that loads its target does. A slice
given up between its bands then leaves some of its rows new.

The raw pass has its own render and no application shader, viewport, blend, query or
condition state.

Ordering and failure handling:

- All jobs' userspace owners, programs and scratch storage and the first band's frame
  are prepared before accepting the application frame. Each later band's frame
  follows its predecessor's submission.
- The slice owns the volume before its programs take the address of the volume's storage, so
  that storage stays until the copy into it is submitted.
- Kernel capacity refusals retain the unpublished phase (and band); only that phase
  retries. A possible publication retains the complete graph in
  [HOLD](../../reference/glossary.md#hold).
- A context's destroy is the exception: a phase still refused there gives the slice
  up ([engine frames](frames.md#engine-frames)).
- An unsubmitted writer blocks foreign contexts with EBUSY. Local map, sampler, copy
  and mip access resolves the writer before canonical access.
- Resolve destruction waits for the final job, so this path currently serializes each
  completed slice batch.

An upload into a volume does not come here: Mesa writes its texels in a map of the texture
([CPU routes](index.md#cpu-routes)).

Other volume render formats, mipmapped volume borders, array layers and anisotropy
above one are refused.

#### Single-level depth textures

A Z16, Z24X8 or Z24S8 depth resource is sampled through its stored planes, rows of 32 pixels as
a stride surface has them, and USE makes the sampler's shadow comparison and every filter. Nothing
is copied. `depth_texture` chooses the texel once for both stages:

- On an SGX535 the unit returns the D24S8 word, whose depth USE rebuilds: the hardware must not
  filter packed bytes.
- On an SGX545 it returns the float that the frame stored, which needs no decoding.

The levels of a [mipmapped depth texture](#depth-mip-chains) are D24S8 words on both.

- Non-shadow reads whose minification and magnification filters are both
  linear take four nearest taps before interpolation, including per-tap
  clamp/border weights.
- A shadow comparison under linear minification and magnification
  compares each of the four taps (1.0 or 0.0) and weights the results (GL 2.1
  3.8.14); with CLAMP_TO_BORDER or GL_CLAMP, the outside weight takes the
  comparison against the border depth.
- A nearest shadow comparison with CLAMP_TO_BORDER compares the border depth outside.
- Different minification and magnification filters are chosen
  [by the LOD in USE](../compiler/fragment.md#one-level-under-two-filters).
- A 1D texture is read as a 2D one a texel high, at its centre.

#### BGRA8 stride mip chains with a linear mip filter

A 2D stride mip chain that a fragment program reads under a mip filter normally takes a power-of-two
copy of the texture, which the texture unit reads with its own mip levels:

- under nearest image filters and a LINEAR mip filter, the container: each level unscaled in the
  corner of a power-of-two level;
- under a linear image filter, the resampled POT shadow; also where the
  [LOD clamps leave the nearest](../compiler/fragment.md#lod-and-level-selection) of two filters,
  under other wraps than GL_CLAMP. The unit's LOD is higher on its larger levels, by up to 1: the
  words' bias takes that back in eighths, but for a read at a LOD of the program's own.

An sRGB chain whose LOD clamps leave one level under NEAREST_MIPMAP_NEAREST or
LINEAR_MIPMAP_NEAREST (a MIN_LOD and a MAX_LOD of 1.5) makes no copy: that level is read from its
own rows, whose texels are not scaled. Nor does one under a LINEAR mip filter with a linear image
filter and CLAMP_TO_EDGE on both axes, whose MIN_LOD is a whole level and whose MAX_LOD comes before
the next one (3 and 3.5): it reads the MIN_LOD's level alone, exact up to that LOD and without the
part of the next level above it. Under other wraps, and under two nearest image filters, it takes the
copy. Other formats take the copy in all of these, unless the clamps are whole levels.

An sRGB chain's copy holds the encoded values, which the unit filters and then decodes, as it does a
power-of-two texture's ([gamma](#gamma-and-dxt-decoding)). The resampled one is also scaled on the
encoded values, so an edge between two colours is darkened a second time. At worst, half way between
black and white, a texel of the copy holds code 128, where a blend of the decoded values would give
188. Alpha is stored linear and is scaled right, and the container, which scales nothing, has the
texture's own texels.

A sampler with NEAREST for both image filters and a NEAREST mip filter takes neither: such a read
picks one of the texture's own levels.

[CPU routes](index.md#cpu-routes) describes both ("GL sampled NPOT mipmap POT shadow"). A texture
that is rendered to (other than by its own mipmap generation) or shared has no copy, and
CLAMP_TO_BORDER does not take it, nor GL_CLAMP but where both of the program's filters are nearest.

Without a copy, a BGRA8 chain with nearest image filters and linear mip filtering uses per-level
nearest descriptors. USE selects the two levels and interpolates their decoded channels after
applying the sampler LOD bias and clamps. The view may start above level zero. An sRGB chain without
a copy draws only under nearest filters and NEAREST_MIPMAP_NEAREST or no mip filter; its other reads
across levels are refused.

Compiler and descriptor limits still apply; other formats and filters are under
[level selection](#level-selection-on-stride-chains).

##### NPOT chain within one period

The texture unit repeats a container at its power-of-two edge, not at the texture's, so USE wraps
the coordinate of a REPEAT axis whose size is not a power of two. A draw whose coordinates stay
within one period has nothing to wrap: the vertex program scales them into the container, and the
texture unit reads them as it reads any chain, before the fragment program starts.

A draw of filled triangles or points reads a container so when all of these hold:

- each axis clamps or repeats (MIRRORED_REPEAT keeps USE), and the sampler has neither a LOD bias nor
  LOD clamps that cut the chain;
- the coordinate is a varying that the vertex program copies from an attribute, and every read of the
  varying is such a read with the same map;
- over every vertex that the call can fetch, a REPEAT axis with a size N in a container of P texels
  runs from a whole number k of periods to at most k + 1, both ends included; on an axis that the
  unit repeats k is the whole number below the middle of the range, and 0 on one that clamps;
- |k| P is at most 8192, and no coordinate less k lies farther than 256 texels from zero;
- no triangle or point has that axis at k + 1 on every vertex, where GL reads the texel at k;
- the call fetches at most 256 vertices, by at most 1536 indices.

The map of such an axis is `u N / P + (1/128 - k N) / P`, on an axis that the unit repeats `u - k`,
and on one that clamps `u N / P`. The 1/128 texel is the one USE adds
([above](#wrap-modes-and-filtering)). An interpolated coordinate may round past either end: below
the first texel the sampler words clamp, and past the last one the container holds its copy, so the
end's own texel is read. (A pixel centre exactly at k + 1, on a triangle's edge, also reads the last
texel, where GL wraps to the first.)

A coordinate that the PDS issues is less exact than one from USE, for a container as for any other
texture ([HW-TEX-H003](../../re/register.md#hw-tex-h003)). Runs on the GPU fit a perspective
division good to about 2^-16 of the coordinate, and gradients from coordinates of 14 significant
bits; both are inferred from the texels and levels read, no document gives them. The error grows
with the coordinate, not with its fraction. So whole periods come off on every axis that repeats,
and at 256 texels from zero the coordinate errs by some 1/256 texel and each end of a gradient by at
most 1/64: at one texel a pixel the level is then within about 1/45 for one axis. Farther out USE
reads.

The CPU finds the range as for the [texel-centre box](#npot-repeat-inside-the-box), in rows read at
each call, and the primitives' vertices only where the range ends at k + 1; a context that has read
no container asks nothing. The call then takes its containers once and holds them for every
operation it is split into: a filtered read of the same texture at another unit replaces the
container for good. Where one cannot be taken any more, the wrap stays in USE for the whole call. So
it does where the program with the unit's own reads is refused. Reads past the
[pixel PDS's iterations](../compiler/fragment.md#texture-reads-and-derivatives) are no reason: USE
makes them, without the map.

#### Depth mip chains

Mipmapped 1D and 2D Z16, Z24X8 and Z24S8 uploads use image-backed stride chains,
retaining native low-24-bit Gallium depth bytes and, for Z24S8, the stencil byte.

Their views supply one nearest descriptor and its actual size per accessible level,
including a single-level view above level zero. USE selects descriptors and
dimensions into TEMP, decodes each nearest tap before interpolation, and applies
nearest/linear image and mip filters, mixed min/mag, LOD bias and MIN/MAX_LOD clamps
relative to BASE_LEVEL.

- A shadow comparison compares each tap inside each level read and blends the
  results by the image and mip filters, any of them.
- Outside, CLAMP_TO_BORDER takes the border colour or, compared, the border depth's
  comparison. GL_CLAMP does so under a linear filter; under a nearest one it is
  CLAMP_TO_EDGE.
- The CPU mip callback averages complete depth values through the existing
  mapped-image path and preserves each Z24S8 destination level's stencil byte.
- Chains use private native staging for depth attachment access.

#### Rectangle textures of depth, float and sRGB formats

Single-level Z24X8 and Z24S8 rectangle textures use the same planes and normalized
coordinates; a depth cube has no form and no claim.

The two float forms (RGBA16F, RGBA32F) and the two sRGB ones (BGRA8, BGRX8) are also
rectangles (a one-level 2D layout, claimed as sampled only), since st has no fallback
format for them. A frame renders into an sRGB one as into the 2D texture ([sRGB
targets](#rendering-into-srgb-textures)). Its coordinates are computed ones, so a linear
filter blends decoded texels ([gamma](#gamma-and-dxt-decoding)), where a direct 2D read
blends the encoded ones. Every other internal format Mesa picks for a
rectangle falls back to BGRA8 or BGRX8, which a frame renders. (Any other laid-out
rectangle is refused as a frame target, so a sampled-only claim for the 8-bit and 16-bit
forms would take render-to-texture away.)

#### Frame references to sampled resources

A frame cannot sample its own depth attachment. The resource makes its planes before
the first CPU upload. The open frame holds each sampled depth BO, as it holds images.
The open frame retains each sampled image and its resource until submission.

### Vertex texture reads

A vertex shader's texture reads take the same capture from the vertex stage's
bindings (the screen reports 8 vertex samplers, `POULSBACK_VERTEX_TEXTURE_UNITS`). A draw captures
the units its vertex shader samples, each at the operation (the fragment stage's per-unit cache is
not used).

#### Accepted forms

A vertex texture read takes the fragment stage's capture of the same view and state:

- a 1D (a 2D texture of height 1) or 2D texture, twiddled or a stride surface. A
  power-of-two one under REPEAT or MIRRORED_REPEAT is read from its twiddled POT shadow, as
  the fragment stage reads it;
- a cube map, stored as a cube or padded (an edge that is not a power of two), and a
  power-of-two cube viewed from a level above 0;
- a 3D texture, read through its CDIM 2 words, or padded (sides that are not powers of
  two) with its levels under a mip filter;
- a chain of stride levels (a side that is not a power of two) under the filters and wraps that the
  refusals below leave, and a depth texture's chain;
- every texel class the fragment stage samples: a packed dword of 8-bit channels,
  RGBA16F (two F1616 planes), RGBA32F (four F32 planes, under every filter and mip filter
  of a 2D texture), an sRGB texture's storage, and a depth texture's depth, compared or not.

What the texture unit does not do alone from vertex state words is made in USE
([expanded reads](../compiler/vertex.md#expanded-reads)):

- a wrap of a stride surface (REPEAT, MIRRORED_REPEAT, GL_CLAMP);
- the border colour;
- a bilinear read over nearest taps;
- the NPOT coordinate bias of a linear read ([linear coordinate
  bias](#linear-coordinate-bias));
- the planes of a float texel;
- the depth decode;
- the sRGB decode of each texel before any filtering;
- a 2D depth compare, per tap before the filter's weights;
- GL's lambda under a LOD bias or clamp;
- GL's level: each level of a stride, depth, padded-volume or sRGB chain through its own
  words, the padded maps of a cube or a volume, and the sRGB level choice.

A 2D view the texture unit would filter wrongly, or not at all, takes its levels from the
view's first, each through words with nearest filters and without gamma (`vertex_levels`),
GL's filters, mip filter and decode made in USE:

- an sRGB one it would filter encoded (a linear filter other than one level's bilinear
  read, or a LINEAR mip filter; the fragment stage takes the unit's gamma read there);
- an RGBA32F one past one level's bilinear read (the fragment stage refuses it across levels as
  "a filtered RGBA32F texture", which a vertex read of a cube or a volume keeps);
- one whose wrap USE makes (every wrap but CLAMP_TO_EDGE of a stride surface, the border of a
  twiddled one) under different minification and magnification filters or a mip filter that no
  other form reads, and one level under different filters where USE decodes it;
- a colour chain of stride levels under a mip filter, except nearest filters throughout and
  a 2D BGRA8 texture's equal filters under a LINEAR mip filter, which have forms of their own.
  The fragment stage reads most such chains from a power-of-two copy; a vertex read makes none.

Refused by name ("a vertex texture read that needs USE: ..."):

- the depth compare of a cube (no GLSL 1.20 shader or ARB program makes one);
- an sRGB view the unit would filter encoded that the per-level form does not take (a cube, a
  volume, a compressed texture, more than 12 levels);
- the fragment-only level choices (a fractional LOD clamp's words, a power-of-two cube chain rebased
  by MIN_LOD);
- a texture copy with an apron.

An array texture is refused as "a vertex texture other than a 1D, 2D, rectangle, cube or 3D one
(an array)".

A program whose expanded reads do not fit the program's limits is refused as "a vertex texture read
past the program's limits". The per-level form adds code for each level: a program has room for one
read of an sRGB chain of twelve levels (a side of 2048) under GL_LINEAR_MIPMAP_LINEAR, 2352
instructions, not for two. Each texture also takes constants for its levels: four textures with a
side of 60 do not fit. Of one such texture eight reads fit under REPEAT and CLAMP_TO_EDGE and six
under every wrap, fewer of RGBA32F and sRGB texels.

Before a draw is refused for its constants, the vertex program reads uniforms from the draw's copy to
make room for them ([expanded reads](../compiler/vertex.md#expanded-reads)). A lit, skinned mesh with
four bones a vertex in an RGBA32F texture draws that way beside 110 dwords of uniforms.

#### Program variants and state

These key the shader's program variant (`struct sgx535_vertex_sampler`):

- the texel class and swizzle of each unit;
- whether its sampler is min `NEAREST_MIPMAP_*` with mag `LINEAR`. GL's magnification
  reaches LOD 0.5 there, the texture unit's only 0;
- the texture's target, each coordinate's wrap, the bilinear read and the coordinate
  bias, the sRGB decode, the compare function, and whether USE computes the lambda;
- the levels and the mip, min and mag filters a level choice makes, the padded volume,
  the sRGB level choice and the padded cube's map (`expand` when any of them is made in
  USE).

What the LOD clamps settle for every read is stated in the binding first (`settle_lod`), so no
instruction asks for it:

- a MAX_LOD at or below the cutoff: level 0 by the magnification filter;
- a MIN_LOD and MAX_LOD above it: the minification filter alone;
- a MIN_LOD at or past the last level, or not below a MAX_LOD that is a whole level: the view of a
  1D or 2D texture is that one level. The filters made in USE then count in that level's texels.

A sampler whose level or filter still follows lambda takes GL's lambda from USE under what
its words cannot carry:

- a LOD bias (whether a vertex read's replace adds a word's bias is not measured);
- a MIN_LOD above 0 that leaves more than one level: it moves the words' first level, from
  which the unit counts an explicit LOD;
- a MIN_LOD of 1 or more on a cube's levels, one level left or more: a cube's words cannot start
  past its first level;
- a MAX_LOD that is not a whole level;
- the cutoff pair above under a LOD clamp (the cutoff tests lambda).

Lambda is the shader's LOD plus the bias within its limit, clamped to MIN_LOD and
MAX_LOD, then the cutoff.

The sampler's words then carry no bias or minimum LOD and name the whole view.
Under a MAX_LOD of a whole level the words stay as the fragment stage has them.

The unit's three state words go into the draw's constant block at the shader's
texture constants ([vertex programs](../compiler/vertex.md#vertex-programs)), and an
expanded read's words (each plane's, the size, the border colour, the LOD words) at
its state constants, filled as the fragment stage fills the same constant.

The TA reads the textures in its own phase, so the draw lists their BOs (once each,
as the pixel program's are) in the job. The draw's second capture, at the operation,
must give the forms the program was linked for, or the draw is refused ("a vertex
texture's form changed").

#### Device results

The texture unit takes a cube's read as three coordinates and selects the face itself.

Known failure: dEQP-GLES2's vertex texturecubelod at LOD 7 and above (cause not found).

[Vertex programs](../compiler/vertex.md#vertex-programs) has the detail.

### Stride, sRGB and DXT forms

This section covers gamma decoding, DXT storage and level selection on stride
textures, which the texture unit cannot step through as a chain.

#### Gamma and DXT decoding

The texture unit decodes a texel (its GAMMA bit) of every uncompressed layout: twiddled or in rows,
of a cube or a volume, with a bias, and at a coordinate wrapped in USE. So a read of a BGRA8 sRGB
view takes one `smp` and no decode in USE, whichever coordinate it has, but for the first three
below. A direct read's DOUTT carries the same words.

On an SGX545 [every read decodes in USE](#textures-by-core), and the unit filters as the program
asks, compressed texels too. Where USE has to filter, it decodes each nearest tap before. It takes
four for a bilinear read of level 0 alone of a 2D texture, at any coordinate, and for a filtered read
of one 2D level with a wrap that it makes or, in rows, under two filters; and eight for a volume's
bilinear read with a border. On an SGX535 four reads take a descriptor without GAMMA and decode in
USE, 18 instructions for three channels:

- the bilinear read of one 2D level at a computed or wrapped coordinate, four nearest taps, each
  decoded ahead of the interpolation;
- a padded cube's, behind the unit's filter, whose descriptor keeps the program's filters (the
  other three have nearest ones);
- that of a mipmapped 2D texture in rows under nearest filters and NEAREST_MIPMAP_NEAREST, each
  level through [words of its own](#level-selection-on-stride-chains);
- every read of DXT storage.

The screen claims no sRGB S3TC format: their reads filtered across levels or cube faces have no
form. GL still takes GL_COMPRESSED_SRGB*_S3TC_DXT* through EXT_texture_sRGB, so st decodes those
uploads on the CPU into B8G8R8A8_SRGB (`patches/s3tc-srgb-fallback.patch`), which the unit filters
with GAMMA at any level: four times the memory of the blocks.

Where the unit filters, it interpolates the encoded values and decodes the result
([HW-TEX-008](../../re/register.md#hw-tex-008--srgb-under-a-linear-filter)), at a direct and at a
computed coordinate alike: GL 2.1 allows the conversion after filtering. An edge between two
colours then reads darker than with a decode-first filter, by at most 73 of 255, between black and
white. A padded cube's read has the same order. USE gets its filtered value in 8 bits, a step
of which is up to 2.3 of 255 once decoded, near white.

The reads below, the exact USE choice included, serve resources created past the claim.

A compressed sRGB POT chain under min NEAREST_MIPMAP_NEAREST and mag LINEAR makes GL's
choice in USE:

1. rho squared at level 0's size is compared against 2;
2. the implicit read and a four-tap read of level 0 both run on every pixel;
3. a predicated copy selects.

Bias, a rebased first level, MIP_LINEAR, cube and 3D reads keep their refusal; any
other filtered read of it across levels refuses.

#### NPOT DXT

DXT with a side not a power of two has no witnessed stored form: EMGD's blocks are
twiddled on power-of-two sides and a stride type with blocks is unobserved.

Such a texture stores RGBA8 stride levels the CPU decodes on each write, as any NPOT
stride texture, and keeps its blocks behind them in the same storage for transfers
(`sgx535_texture_layout_encoded`). It costs the decoded size plus the blocks.

A fragment read of its levels under a mip filter takes the
[power-of-two copy](#bgra8-stride-mip-chains-with-a-linear-mip-filter) of the decoded levels, where
an RGBA8 chain does. The first such draw makes the copy, and it goes with the texture. A write of
blocks renews the levels it touches at the next draw.

A cube is a padded RGBA8 cube ([NPOT cubes](#npot-cubes)), and behind it lie the
blocks of all levels, face by face (`encoded_face_bytes` apart). Its sRGB view reads
the stored encoded bytes through the BGRA8 route above, not the DXT one.

#### Level selection on stride chains

The texture unit has no chain to step along a stride texture. Sampling across its
levels under min and mag NEAREST and NEAREST_MIPMAP_NEAREST, from level 0, chooses in
USE:

- rho squared is computed at level 0's size;
- every level is read through its own words on every pixel;
- level k's result is kept where rho squared > 2 * 4^(k - 1), by predicated copies;
- sRGB decodes once after.

Each level reads every plane (two for RGBA16F, four for RGBA32F). A nine-level read
costs 9, 18 or 36 reads per pixel for one, two or four planes. The constants budget
refuses chains whose per-plane words do not fit. This nearest-level form refuses
a sampler LOD bias or a minimum LOD above 0, a rebased first level and borders; a shader's bias and
its own LOD are taken. In a program with per-pixel flow it refuses a read at an LOD of its own, and
any read inside control flow.

For BGRA8 stride chains without the
[power-of-two copy](#bgra8-stride-mip-chains-with-a-linear-mip-filter), the fragment path also
selects adjacent levels in USE and
interpolates their samples. When spatial filtering is linear, four nearest reads at
each selected level implement bilinear filtering before the level blend; address
modes and border weights apply per tap. Constant, temporary and instruction limits
apply. Not measured: this path on a device.

#### Rendering into sRGB textures

An sRGB texture renders through its UNORM twin's view, raw bytes without encoding (the
driver exposes no framebuffer sRGB). A colour target without a form leaves no
framebuffer; draws and clears into it are skipped and named in the log, also after a blit or a
mipmap generation that the driver drew in between.

### Render targets

This section covers which colour and depth attachments a frame can render into, how
the frame loads their previous contents, depth blits, and framebuffers whose
attachments differ in size.

#### Colour target and load

The target path uses one single-sample colour attachment and optional matching
Z16/Z24X8/Z24S8 storage. Changing the framebuffer flushes the open frame. When a full
clear does not begin a frame, the GPU samples the previous colour target.

- The sampled background object takes single-sample BGRA8 stride targets within the
  ordinary window extent, with rows padded to 32 texels. It can load colour with or
  without a depth attachment.
- Other admitted layouts use the load draw, which reads the target through its
  format's channels (an A8 target's alpha is the read's one byte).

The frame's depth/stencil load state preserves its attachment, or uses the engine's
scratch binding for colour-only rendering. Full D24S8 clears initialize the stencil
with a draw object before the attachment can be stored or read back.

#### Depth-only targets

Canonical single-sample level-zero Z16, Z24X8 and D24S8 attachments can also be bound
alone within the ordinary frame extent, 1…2048 on each axis. The logical framebuffer
has no colour attachment; a private BGRA8 PBE image follows its complete extent.
Replacement allocation succeeds before the old sink reference is released, and
pending jobs retain their storage leases.

Z16 2D and Z24X8 and Z24S8 1D and 2D mip levels can be bound alone or with one colour
attachment:

- A private native depth attachment of the level's size imports the selected packed
  level before rendering.
- After a completed frame, its equal-format texture transfer resolves depth and
  stencil into that level before readers can use the chain.
- A write lease excludes other access until resolve; an uncertain result keeps the
  lease and its owners.
- No other mip level is modified.

#### Small and one-row twiddled targets

Colour-only square BGRA8, BGRX8, RGB565, RGB5, RGB5_A1 and RGBA4 UNORM twiddled views
of 8×8, 4×4, 2×2 and 1×1 also use the ordinary target-load draw and the one-tile PBE
footprint. Tiny A8 views, views starting between two words (a packed 16-bit cube's
later faces) and tiny colour-plus-depth views have no direct target: their frames draw into a
stride image of the level's size, copied in and back by the CPU
([CPU routes](index.md#cpu-routes), "GL draw into a texture level without target words"). On an
SGX545 every twiddled level below 16×16 takes that copy, and a larger one whose depth buffer is
smaller than the level: [its tiles lie by the frame's size](../../hardware/3d.md#frames-of-the-sgx545).

Canonical colour-only BGRA8 UNORM levels whose stored span equals one row also render
in place. Axis-drop twiddling makes their x addresses linear; the PBE uses an aligned
stride while its clipped write span excludes final row padding. The resource keeps its
original sampler layout, mip offsets and neighbouring levels. A loaded render uses an
address-equivalent stride view; square levels, including the 1×1 tail, keep their
twiddled target form.

#### Drawing into depth-only targets

Packed clears and GPU triangles use the original depth and stencil storage. The
ordinary GPU index generator also normalizes filled triangle strips, fans, quads and
polygons for this route. Points and lines, one pixel or wide, draw into the same sink
with their own ISP objects, as polygon-mode outlines do. In particular, Mesa's masked
stencil clear uses its four-vertex fan and native clear shaders.

- Absent stencil is ignored on Z24X8; a stencil-only clear does not consume an
  unselected depth value.
- For a draw under a query the pixel program writes its colour into the private image,
  zero for an empty fragment shader, so the ISP counts its tagged samples.

#### Depth and stencil blits

Nearest depth blits between canonical Z16 and Z24X8 attachments (their planes are the
same, in either direction) or between Z24S8 ones use Mesa's utility shader and the
same private sink. Positive, equal-size rectangles inside level zero copy depth and
preserve destination stencil.

A frame cannot sample the depth it writes. A blit within one depth attachment first
ensures a linear source, then takes two passes through a private attachment of the
same class. A self-blit that fails packed-copy admission, or whose first pass is skipped
or dropped, takes the CPU copy path.

A depth blit whose draw is refused is the CPU's, as a plain copy on the SGX545 is: between equal
formats, and between Z24S8 and Z24X8. It takes rectangles of equal size, either way up and cut by
the blit's scissor, and keeps the destination's stencil. The CPU skips one between
Z16 and another format. On the SGX545 the copied depth is rounded to 24 bits.

Stencil has no utility draw: the screen has no shader stencil export.

- Rectangles of equal size of Z24S8 textures or attachments copy their stencil bytes through the
  CPU map of the stored planes, keeping depth. The box may run either way up, as between a window
  and a framebuffer object, and the blit's scissor cuts it, as Mesa asks for one that is partly
  outside a buffer.
- A combined depth and stencil blit between them copies the planes' words the same way
  (glCopyTexImage from a window).
- Scaled blits are refused, and so is a rectangle past an edge without such a scissor.

The utility's four-vertex fan becomes two indexed triangles. On the SGX535, the only
core that draws it, its packed depth sample feeds DEPTHF, followed by a zero-colour store into the
sink.

#### Mixed framebuffers

Mixed framebuffers: single-sample colour and depth attachments of different sizes
render their intersection, the framebuffer's extent (`poulsback_surface_mixed`).

Every colour form the binder takes pairs with every depth attachment:

| Colour forms | Depth forms |
| --- | --- |
| stride images: 2D, rectangle, 1D; laid-out 2D and 1D levels and cube faces; slices of BGRA8 and BGRX8 volumes, sRGB ones too | Z16, Z24X8 and Z24S8: 2D, rectangle, 1D |

A volume slice renders into its staging image of the framebuffer's size, whose
resolve writes that area of the slice alone and keeps the rest. The common clip
limits clear and draw coverage.

Each attachment keeps its own storage, pitch and tail:

- When a width differs, the ZLS stores and loads the depth at its own pitch (whole
  16-pixel tiles of the 32-rounded area, so a band up to the 32-rounded edge is
  rewritten, unchanged when loaded).
- Stride colour keeps its LINESTRIDE in every format (a 16-bit form writes pixel
  pairs, so an odd area width rewrites one column past it).
- A twiddled level keeps its PBE surface size and line stride with the clip at the
  area (`level_width`, `level_height`).

Not measured: the resulting sub-rectangle writes on a device. A level without
PBE words draws into a stride image of the level's size (CPU routes).

The load draw samples the corresponding portion of the colour, and the job's register copies
carry the physical pitches and leave the cached frame state as it is.

A BGRA8 stride frame whose colour rows are wider than its own pitch keeps a continuation that
samples the rows' width, so the kernel splits it as a matched frame.

A 16-bit or MONO stride frame samples its rows at their own width when that is a multiple of
32 texels, and a twiddled frame samples its own level
([continuation](frames.md#what-the-writer-builds)). Other rows name none, so their scenes take
one resume. `mixed_frames` counts these frames.

The screen sets `mixed_framebuffer_sizes`, so st advertises GL_ARB_framebuffer_object.
EXT_framebuffer_object renders the same paths, among them a laid-out colour level from
1 with a 2D depth of the level's size (BGRA8 with Z24S8 included) and Z16 or Z24X8
depth mip levels with a colour attachment.

#### FBO qualification

FBO viewports of positive Y and scissored clear objects are supported. What passes per device is
under [Devices](../../devices/index.md).

### NPOT REPEAT inside the box

An NPOT image under REPEAT normally takes the apron copy (see
[wrap modes](#wrap-modes-and-filtering)). This section describes when a draw can skip
the copy because its coordinates never reach a wrap.

#### Why the box is safe

Inside [1/(2w), 1 - 1/(2w)] x [1/(2h), 1 - 1/(2h)] GL's REPEAT LINEAR taps are the
CLAMP_TO_EDGE ones: x = u w - 1/2 lies in [0, w - 1], and the upper tap has weight 0
at w - 1.

#### Which units qualify

A unit qualifies when its texture would take the apron copy above: a one-level NPOT BGRA8/BGRX8
2D image, not sRGB, its rows the stride layout's, REPEAT on S and T, LINEAR filters or two filters of
which the LOD clamps leave LINEAR (`poulsback_context_box_texture`). An SGX545 wraps the
[shadow](#textures-by-core) of any size, so there only an image without one qualifies: it was
rendered to or shared, and outside the box USE wraps and filters it.

Such a unit is read instead as that image's stride CLAMP_TO_EDGE words, the PDS's own read with
no USE, when the draw stays inside the box (`gpu_draw`'s `box_units`, per call of filled
triangles or points; a line's end fragments, and an outlined polygon's, lie up to half a pixel
past its vertices).

The draw stays inside the box when all of these hold:

- Every read of the unit takes one smooth varying's s and t unchanged, and no other
  use reads that varying (`poulsback_fragment_unit_varying`). A projective read stays
  apron unless the unprojected variant drops it.
- The vertex program copies them from one F32 input through MOVs in straight-line code
  (`poulsback_vertex_shader_tc_input`).
- That input's element is R32G32[B32[A32]]_FLOAT without a divisor.
- Over every vertex the call's sub-draws can fetch (index bounds plus bias, at most
  8,192 vertices per unit) its s w and t h lie within
  [1/2 - 1/512, w - 1/2 + 1/512] (`poulsback_vertex_input_bounds`).

Outside the box by d texels REPEAT and CLAMP_TO_EDGE differ by at most d times the
edge texels' difference, half an LSB at the tolerance. The units sharing a varying
share the verdict and the size.

#### Coordinate bias

The unit samples a centre 1/64 texel low without the apron map's bias. So the draw's vertex program
adds 1/(128 w) and 1/(128 h) to
the varying: a biased IR, two MADs of two `SGX535_VERTEX_TC_BIAS` constants the draw
fills. The layout keys on which coordinates carry a bias, so every texture size shares
one program (`poulsback_vertex_shader_program_biased`).

This brings the read as close to GL's as the apron path. When the biased program does not link, the
draw keeps the apron copy.

The unit slot and the binding cache keep the verdict in their keys, so a draw outside
the box never reuses the clamp form. Counted in `box_*`
([diagnostics](../../development/diagnostics.md#run-metrics)).

### Linear coordinate bias

The texture unit's LINEAR reads land slightly low on some axes. This section explains
the error, which textures the driver corrects, how (vertex words or a USE map), and
where the constants come from.

#### The error

The unit truncates the sub-texel fraction to 1/64 texel, and a coordinate on an axis
whose size is not a power of two arrives a hair low. So a LINEAR read at an exact
centre samples 1/64 texel low (4/255 per axis on an 8-bit channel, always on the low
side); power-of-two axes sample exactly.

#### NPOT textures corrected

The driver corrects an NPOT axis on a texture the unit filters itself at level 0
(`poulsback_context_bias_texture`). The texture qualifies when it is:

- a 2D view of level 0, not sRGB, under LINEAR filters (or two of which the LOD clamps leave
  LINEAR) and CLAMP_TO_EDGE on S and T, the plain sampler forms otherwise;
- of one of these:
    - a one-level BGRA8 or BGRX8 stride image;
    - a laid-out texture in the stride layout read without a mip filter: BGRA8, BGRX8,
      RGBA8 or RGBX8 (a chain st allocates while a mipmapped minification filter other
      than its default is set, or for glGenerateMipmap); R8 or R8G8 (any NPOT 2D RED or
      RG texture, which is stride, and an imported video plane, such as NV12's Y and UV
      or a lone GR88 layer); L8, A8, I8 or L8A8, which have the layout and texel words of
      R8 and R8G8;
    - on an SGX545 the same formats in tiles: a one-level L8, I8 or L8A8 texture, into which no
      frame renders, and level 0 of a chain of any of them read without a mip filter;
- with at least one axis that is not a power of two.

A vertex read whose words keep two different filters takes no bias, whatever its LOD bias.

R8, R8G8, L8, A8, I8 and L8A8 read 1/64 texel low without the bias like the 8-bit BGRA channels.
So do one-level L8, I8 and L8A8 tiles on an SGX545: of a 160 x 120 texture, read without it at the
texel centres, 77 % of the values were 2 or 4 of 255 off, and none of one of 128 x 128. A chain in
tiles takes the same bias by the same rule: with it, level 0 of a 160 x 120 RGBA8, RG8 and R8 chain
was exact at the texel centres there, and within one step of 255 half a texel beside them.
The POT vertex route below stays BGRA8 and BGRX8 only.

A RECT view of a one-level RECT image qualifies the same way. The shader lowers its unnormalized
coordinate to the normalized one (coordinate times 1/size), the program-computed kind the bias
exists for. So a GL_TEXTURE_RECTANGLE source and a 2D source of the same bytes read closer.

(piglit fbo-attachments-blit-scaled-linear compares the two; 8 of its 25 scales still differ by
3-4/255 at one pixel, cause unknown, a named known failure in
[gl-extensions.json](../../../src/gallium/mesa/poulsback/gl-extensions.json).)

Its reads use the texture's own words; only the coordinate moves, and only on its
NPOT axes.

#### POT stride images

A POT one-level BGRA8 or BGRX8 stride image under the same filters and wraps
(`poulsback_context_stride_bias_texture`) keeps the vertex route's 1/128 texel on every
axis. The draw's vertex program adds 1/(128 w) and 1/(128 h) (`bias_vertex`; a
fixed-function copy and a GLSL vertex output alike, any primitive) when every use of
its varying is a read by such units, all of one size
(`poulsback_fragment_varying_readers`), of either:

- its s and t, or
- a pair the linker packed into its p and q.

The words and the link are the box route's (straight-line vertex programs only). When the
biased program does not link, a draw with box units or containers within one period links
their words alone, else the unbiased program (`bias_link`). Each biased pair costs at most
two vertex instructions and two SECONDARY words.

Measured on GMA 500 with images of 32 x 32 to 512 x 512 drawn at 256 x 160, the bias cuts the mean
error of a magnified or minified POT read against Mesa llvmpipe by a third to a half.

#### How the correction is applied

Such a unit's correction is `sgx535_fs_npot_bias_steps(n)` / 1024 texel on an NPOT
axis of n texels ((n / 64 + 1) within 14 and 16 below 1024 texels, 15 above), 0 on a
POT axis. The driver applies it in one of two ways.

**Vertex words.** When every read of the unit is a read of an unchanged varying that
the vertex route biases (`poulsback_fragment_unit_slots`; every use of each varying
such a read by units of one size, as above), the draw's vertex program adds it:
k / (1024 n) on each NPOT axis of s and t and of a pair packed into p and q
(`bias_vertex`). The reads stay the PDS's: the capture's map is dropped for that draw
(`gpu_operation`). Examples:

- wlroots' tex_rgbx on a 1280 x 800 surface stays the PDS read and one colour word;
- mpv's NV12 pass, whose R8 Y and R8G8 UV coordinates the linker packs into one varying
  split into two slots, takes each plane's words on its own slot and keeps both PDS
  reads.

**USE map.** Any other read keeps every read of the unit USE's. That covers a coordinate the
program computes (gl_FragCoord, other arithmetic on a varying, a projective read), a varying with
another use, and a biased program that does not link. A varying shared at another size and a
varying times uniforms first take [coordinates of their own](#coordinates-of-their-own).

It adds the same bias in USE before the read (the unit's form `SGX535_FS_APRON_BIAS`, one FMAD
per axis of the apron map, `SGX535_FS_CONSTANT_APRON`), and its varyings take no words, which the
map would add to.

A wrapped or folded axis of the apron routes keeps 1/128.

Vertex words and the map move the read alike: byte for byte where measured (GMA 500, R8 and R8G8
images 120 to 1920 texels wide).

Costs of the two forms:

| Form | Cost |
| --- | --- |
| USE map | the coordinate copy, two FMADs and the sample in USE instead of the PDS read; the program also loses what a PDS read allows: `.skipinv` (a USE sample at the quad's LOD runs in every instance), the single-word colour form and a byte source of a read result ([compiler](../compiler/fragment.md#fragment-backend)); the map's four SECONDARY words and its temporaries count against the program's limits |
| Vertex words | at most two vertex instructions and two SECONDARY words per biased pair |

#### Coordinates of their own

A slot's words are one size's, and a read the program scales is not the PDS's. Two common shapes
would therefore keep the USE map:

- Mesa's lowering of an external image (NV12, I420) reads one varying through planes of two
  sizes: GstGL's glimagesink on `samplerExternalOES` reads `v_texcoord` at the R8 1920 x 1080
  luma and the R8G8 960 x 540 chroma plane;
- GstGL's 2D convert reads each plane at `v_texcoord * tex_scaleN`, a varying times a uniform.

For a draw that runs the bound program itself (no stipple, sprite, unprojected or uniform-value
variant), `twin_prepare` (`poulsback_context.c`) groups the units the bias route takes:

- a unit whose every read takes a varying's s and t times two float uniform dwords moves to a
  slot of its own (`poulsback_fragment_unit_coordinate`);
- a unit whose every read takes a varying's s and t unchanged moves when every use of that
  varying is such a read by bias-route units and the varying's first reader's texture has
  another size;
- units of one coordinate and one size share their slot.

The variant (`poulsback_fragment_create_twins`) reads each group at a TC slot after the program's
own; a slot whose reads all moved gives its place to its first group.

The vertex program fills a new slot from the same output on a copy of its own
(`SGX535_VERTEX_TWIN`), scaled by `SGX535_VERTEX_TC_SCALE` words from the draw's fragment
constants and biased by its own words: one MAD per component (`sgx535_vertex_nir_bias`).

Every slot then has one size, the bias route applies as above, and the reads stay the PDS's. The
products leave the fragment program.

Limits:

- only texture coordinates (TEX0-TEX7) and generic varyings take slots of their own: never
  gl_PointCoord (a sprite fills slot 0 alone) nor a colour;
- the variant needs a free TC slot per group (ten in all, `SGX535_VERTEX_TCS`) and no derivatives
  in the program;
- a scaled variant needs a straight-line vertex program. When the variant's coordinates do not
  link with the bound vertex program (or a scale dword is past the bound constants), the program
  draws, decided before the draw counts anything; the variant stays refused for that vertex
  program only. A vertex program that a draw makes for itself (a narrower viewport's, line
  stipple's) goes without the variant and does not refuse it for the program it is made from;
- when the fragment backend refuses the variant before anything of the call is drawn, the
  program draws the call and the grouping stays refused (that call's box and bias metrics
  count twice, once); after a drawn part the refusal is that operation's alone, so nothing
  is drawn twice;
- a variant whose units do not take the bias keeps their map, as the program would.

The per-unit coordinates and the candidate units are found once per program
(`poulsback_fragment_twin_candidates`): a program without candidates costs one mask test per
draw. The last two groupings are cached per program. A new variant costs one IR copy, its first
draw's backend body compile (as any program's) and the uniform-value variants' compile token
(`fold_admit`: one a frame per program, else the program draws;
[what a frame is](draw-state.md#cache-and-compile-budget)). It is made at the grouping's first
draw, but not while a new uniform value waits in the same draw: that value may need the frame's
compile.

#### Measuring the constant

The constant comes from 1:1 draws compared with Mesa llvmpipe, with a varying plus an offset and
with gl_FragCoord alike.

- NPOT axes from 37 to 800 texels are exact at 14/1024 and 15/1024, 900 at 15/1024 and 1000 at
  16/1024.
- Axes above 1024 keep a floor at any bias. The size decides whether 15/1024 or 16/1024 leaves less;
  the driver takes 15/1024.
- Below 14/1024 no size is exact; above 16/1024 the errors grow on every size.

Magnified reads prefer less: with the bias their mean error against llvmpipe is up to 0.09/255 higher
than without it, the maximum the same (4/255). Minified reads do not change.

#### Excluded reads and the hardware floor

A level above 0, a mip filter and a NEAREST filter keep their reads.

With the bias, a 1280 x 800 random image drawn 1:1 is exact except at the 128 of 1280
columns that stay one step low at any bias (a hardware floor,
[HW-TEX-007](../../re/register.md#hw-tex-007--linear-sub-texel-step)). Counted in
`bias_*` ([diagnostics](../../development/diagnostics.md#run-metrics)).

## GPU mipmap generation

`glGenerateMipmap` reaches Gallium's `generate_mipmap` callback. This section covers
which textures the GPU route takes, how each level is rendered, the coalesced tail job
for small levels, and the fallback to the CPU.

### Admission

The GPU route admits single-sample, single-layer square twiddled or NPOT
stride B8G8R8A8 or B8G8R8X8 2D textures within the validated texture-layout bounds,
and any consecutive allocated mip range.
Not measured: NPOT stride chains on a device.

- It preserves the base and all levels outside the generated range.
- The last destination must fit inside the private allocation before submission.
- Every requested span and source view is checked before rendering starts.

### Per-level jobs

Each job samples the preceding level with linear filtering and overwrites the
destination level; a plain read's job is
[raster-only](frames.md#raster-only-utility-frames).

### Tail job for the smallest levels

The five trailing levels coalesce into one job for a complete square twiddled
power-of-two chain when all of these hold:

- `width0 >= 32`, `last == levels - 1`, and `base` above the `16×16` level;
- the `16×16` offset is 4 KiB-aligned with at least 4 KiB remaining in the BO.

The five trailing levels (`16×16` through `1×1`, 1,364 bytes) then become one 32×32
twiddled TA+3D job at the `16×16` level offset:

- Five disjoint `util_blitter` sub-rectangles at `y = 0, 16, 24, 28, 30` (sizes
  `16, 8, 4, 2, 1`) land at the exact Morton offsets of those five levels.
- Each samples the `32×32` level directly: one bilinear tap for `16×16`, cached
  `2×2`/`4×4`/`8×8`/`16×16` box-filter fragment shaders for `8×8` through `1×1`.
- Trailing bytes `1364..4095` in the page-rounded BO are cleared to zero.

Partial ranges (`last < levels - 1`), smaller chains, ranges starting at or below
`16×16`, or BOs without the 4 KiB slack keep the per-level raster-only path.

The `2×2`..`8×8` shaders are straight-line; only the `16×16` one keeps a capped loop,
so the tail job holds one capped draw, within the per-job loop budget that mipmap
passes do not split.

Each box tap sits on a texel corner and is biased by 1/128 texel, so the unit's 1/64
fraction truncation (above) still weights it 32/64 when the interpolated coordinate is
slightly low.

`8×8` through `1×1` are one rounding of a direct box over the `32×32` level. So they
may differ by a few LSB (one rounding per chained step) from the
per-level chain and from the CPU route, which rounds each 2×2 step (a capacity refusal
takes the CPU route).

### Formats and ordering

A B8G8R8X8 level is written in the PBE's B8G8R8A8 form. Its X byte holds the 1.0 alpha
the sampled source returns (a raster-only level's: the source's X byte), which X8
sampling ignores.

The source and destination share a BO, which appears once as WRITE in the submit. Its
reservation orders the next level after the preceding completion fence.

The blitter saves application state and pauses query counting while it draws. Its
internal render also admits full-initialized twiddled levels below 8×8; ordinary tiny
BGRA8 views use the target-load route described above.

### CPU fallback

Other shapes take the existing CPU route, and so does a texture whose levels lie in tiles (an
SGX545's), as the passes draw into levels that are twiddled as a whole.

A level that queues nothing, at any level of the range, takes the same CPU route for the whole
range ([CPU routes](index.md#cpu-routes)).  A level queues nothing when its draw is refused, or
its job is refused before `SUBMIT` queued it (capacity after the context's one retry, or
`SUBMIT`'s own `EINVAL` or `ENOENT`).

The CPU route waits for the levels already submitted and makes every level of the range again
from the base, and the context goes on.

A job that may have been published (unknown GPU state) or a failed completion stops
the context, with the normal fence and resource ownership rules. The native submit
receipt is visible with `POULSBACK_TRACE=1`.
