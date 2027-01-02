# Engine frames

This page describes how the Gallium driver turns a context's draws into GPU jobs. Each
context owns an engine: it collects draws into frames, writes them with the shared
frame writer, and submits them to the kernel as jobs (`SUBMIT`); see
[jobs](../kernel/execution.md) and the [GPU engine](../kernel/engine.md#gpu-engine).

Below you will find:

- the frame and utility slots a context owns, and how frames are submitted;
- what happens when submission fails or memory runs short;
- the frame writer and the commands it builds;
- frames that render only part of their target (region frames);
- the rules that let a job skip loading or storing its depth attachment;
- raster-only jobs for simple utility copies;
- window buffers wider or taller than 2048, drawn through a stage.

Resources and their storage are on [resources, surfaces and samplers](resources.md).

## Engine frames

This section covers the per-context slots, job submission and its results, and how
the engine handles capacity shortages.

### Frame slots and utility slots

Each context owns an engine context, a frame writer, up to four frame slots and, from
its first util_blitter pass, a ring of 32 utility slots. An engine that draws none,
as a slice's, has none; one that cannot make them keeps every frame in frame slots.

A pass waits only for the job of the pass 32 before it. So a frame of at most 32 passes never
waits for its own passes' jobs.

#### Frame slot growth

The engine makes the first frame slot with the context. It makes another (initially 1.52 MiB)
only when a frame wraps onto slot 0 while its job still runs, without the kernel's
wait. A frame at another slot waits for that slot's job, and a made slot stays until the
engine's end.

So a context pins one slot at creation and more only once its frames ran ahead, and a
process grows at most 24 slots in all, so many contexts fit the BO budget. A capacity
refusal stops that engine's growth. At the cap or without room the frame waits for
slot 0's job, as a smaller ring does (one log line a process).

#### Vertex stream sizing

Each regular slot starts with 1 MiB. The engine rounds a job's used bytes up to a
multiple of 512 KiB and adds another 512 KiB, with a 1 MiB minimum and 4 MiB maximum.
For example, 900 KiB asks for 1.5 MiB. The ring shares one target. It rises immediately
and falls only after 120 consecutive smaller regular jobs, to the largest target among
those jobs. Utility jobs neither change the target nor resize their slots.

A slot takes the new size after its fence, before the writer opens. The engine tries
the new BO before freeing the old one, without waiting for capacity. A capacity
refusal keeps the old BO and defers speculative replacements for 120 regular jobs.
Four regular slots can hold 16 MiB of streams per engine. A replacement can temporarily
need up to another 4 MiB.

On a capacity miss the writer checks whether a full-size stream alone would let the
operation fit. If so, that demand also counts toward growth. Only an empty slot with
no prepared work may replace its stream to fit the first operation and retry it
immediately. This allocation is required and follows the usual capacity retry rules.
Once an address can be in use the stream stays put and the usual split path applies.
The engine never copies a partially built stream. The engine wait test covers the
size thresholds, shrink delay, refusal and the lifetime of an issued address.

#### Slot contents

| Slot | Buffers |
| --- | --- |
| Frame slot | a PDS BO, a 1–4 MiB stream for vertices, client arrays, converted indices and constants, and private CODE/background-object owners |
| Utility slot | the same buffers, with 16 KiB of stream and 16 KiB of draw PDS after the TA window |

#### Choosing a ring

While the context draws its own util_blitter pass (a mipmap level, a texture blit), a
frame its first preparation opens goes to the utility ring if that preparation fits a
utility slot, else to a frame slot.

- The writer bounds every open frame by its slot's buffers.
- An emptied utility frame closes.
- A batch an open utility frame cannot take ends it at a boundary, even with no draw
  (an empty frame slot takes any batch).

A frame cut by such passes thus never waits in a frame slot for the job before last:
a pass's job takes a utility slot.

Both rings submit to the one engine context, so jobs complete in order. Idle,
destroy, scratch-depth growth and unknown-owner checks cover every slot of both
rings. A slot's private CODE/background-object owners are written only while the slot is
idle; they do not belong to the shared program/layout cache.

#### Slot reuse

Slot reuse waits for its last job's fence (no client deadline: the kernel's job
timeout ends a hung job) and requires the [job's result](#a-jobs-result) to be a success.

- Pending or interrupted waits retain storage.
- Failed or unknown completion keeps the render and its storage in
  [HOLD](../../reference/glossary.md#hold).

#### Submission

The first draw takes the next slot. Flush emits one `SUBMIT` with the BO list,
TA/raster register tables, colour/depth storage and writer arenas. An absent depth
attachment uses scratch depth with no-depth ISP state. The kernel owns the scene
buffer, DPM tables and parameter pool.

#### Shader code writes

The kernel writes the CODE BOs, after [checking](../kernel/memory.md#checked-code) each instruction,
and Mesa does not map them. The CPU side of a CODE BO (`struct poulsback_code` in
[poulsback_frame.h](../../../src/raster/poulsback_frame.h)) is ordinary memory with the contents the
BO is to have:

- The frame writer puts its programs there as into any other buffer. `poulsback_frame_put` notes the
  span that changed; the same bytes again change nothing, so the load and continuation programs that
  every frame writes cost no request while they stay the same.
- The clear program holds the clear colour. Each colour has one of 64 places in a frame slot's code BO
  (`constant_code_at`), so a slot writes a colour once, and colours that take turns cost nothing more.
  A clear colour that is new in every frame costs one request a frame, as do two colours that share a
  place.
- The span belongs to the BO, not to a frame: one noted in a frame that is given up is written before
  the engine's next job.
- Before `SUBMIT` the engine has the kernel write each changed BO of its own, one `BO_CODE_WRITE` a
  BO over its whole span (`code_write` in
  [poulsback_engine.c](../../../src/gallium/mesa/poulsback/poulsback_engine.c)). A span is forgotten
  only when its write succeeded.

A failed write submits nothing:

| Error | Effect |
| --- | --- |
| `ENOMEM` | capacity: the frame and the span are kept for the [resubmission](#capacity-reclaim-and-split) |
| `EINVAL` for an instruction | a fault of our compiler or frame programs: stops the context, with a line that names the program, the instruction and its words |
| `EIO` | the loss, as from any request |
| any other | a broken invariant: stops the context |

An older kernel without the request (`BO_INFO` reports no `POULSBACK_BO_FEATURE_CODE_WRITE`) lets a
client map a CODE BO. There the engine maps and writes them like its other buffers, notes nothing and
sends no request (`bo_try`). So the kernel kept from before an upgrade still runs GL, X and video
output; it checks no shader code, as before.

### Submission results

Submission returns [publication](../../reference/glossary.md#publication) separately
from its primary error and completion reference.

| Publication | Meaning |
| --- | --- |
| NOT | Nothing was published: the attempt never entered SUBMIT, or the kernel refused it with an errno its result contract names, other than `-EFAULT` (`-EIO`, the loss, included: the kernel returns it before the push) ([jobs](../kernel/execution.md)). Writer references and its open reservation can be discarded before local owners are released. |
| MAY | `-EFAULT` and an errno outside the contract. |
| CONFIRMED | The ioctl returned success, not that rendering completed. |

A possibly published job without a trustworthy completion keeps its owners and
sequence in HOLD. Its owners are the buffers it lists:

- A job that has its depth attachment holds it (its planes no longer map, and their
  BO stays).
- A [Z-free](#z-free-frames) job's attachment is not one, so its planes are not
  marked held and still map, while the held context keeps its own references to them,
  through its destroy too.

An unknown slot cannot be retired through an older successful syncobj fence. No
submission error permits automatic replay.

### A job's result

A submission makes no sync file. Its completion fence (`poulsback_fence.c`) notes the job's number
among its context's jobs and the syncobj that SUBMIT filled, and asks when somebody wants to know:

- **By the numbers.** The kernel's [`CONTEXT_STATUS`](../kernel/execution.md#context-status) answers
  for all jobs of the context at once: a reap asks it once, however many jobs run, and a job whose
  number has been reached has succeeded.
- **By the job's own fence.** A syncobj wait does not tell an error, so the ended job's fence is
  exported as a sync file, asked once with `SYNC_IOC_FILE_INFO` and closed. This is the way from the
  context's first failed job, unclear SUBMIT or refused `CONTEXT_STATUS` on, for the context's life;
  on a kernel without `POULSBACK_BO_FEATURE_CONTEXT_STATUS`; and once for a job whose wait returned
  before its number came.

Each fence has a lock, held while it looks at its job; it stores the result as the last act of the
look and never looks again. So once a job has succeeded its slot's next job may take the same syncobj.
Where the last job is not known to have succeeded (a second job of one slot, a copy after a running
copy), SUBMIT gets a new syncobj, and the old fence keeps the old one: it reads that alone, asks the
context nothing more, and destroys it with its last reference. A fence that a client holds past its
context has its result or keeps its syncobj, so it never asks for a handle that is another context's by
then. After an unclear SUBMIT the fence gets no syncobj, as that may still hold an older job's fence.

A client's wait and an exported fence each use a sync file of their own. A process at its
file descriptor limit (`EMFILE`, `ENFILE`) could not read a result, so the driver keeps one descriptor
in reserve from the first engine's creation: a refused export closes it, exports again and takes it
back, or takes it at the next export that finds a descriptor.
Where that fails too, or for want of memory, a client's wait waits on the job's syncobj, and the numbers
still tell success. What stays unread then is no error of the fence: the next call looks again. Who needs
the result cannot go on without it. A wait for room inside a flush drops the frame, and the reap at the
flush's end stops the context; a context's other waits stop it at once. The error is that of the
context's failed job where `CONTEXT_STATUS` has told one, and counts as its loss, else `-EMFILE`, which
counts as none, so no context reports a reset for it. A look at a render's jobs, at a reap or before an
image goes to the display, holds the render with the look's error.

### Capacity: reclaim and split

When the next operation does not fit in a nonempty regular batch, the context
tries one boundary before reclaim. A frame with depth uses the same
[F32Z scratch](../compiler/index.md#splits-and-depth-precision) as a loop-budget
split when available. A store to D24S8 here can make an identical second draw
fail an equality test. Utility, wide and banded frames, and frames without
usable scratch, keep the ordinary flush.

Capacity is not a device error. `-ENOSPC`, `-ENOMEM`, `-E2BIG` and a preparation that
does not fit, met before anything of the operation is appended, reclaim:

1. The open frame is submitted.
2. The context waits (no client deadline) for its last job, whose completion retires every earlier
   job's kept storage. Then the screen gives back [the storage it keeps
   idle](resources.md#buffer-allocation-and-out-of-memory), empty slabs included.
3. The operation runs again.

The frame BOs and the scratch depth of that operation first ask the kernel for no
wait (`POULSBACK_BO_NO_WAIT`), so a refusal reaches the context at once. The retry
after the reclaim waits in the kernel, for the storage other files' jobs still hold,
which only the kernel sees. (An attachment's planes and the utility ring's slots ask with
the kernel's wait at once.)

After a failed job, or a wait that did not see the last job end, nothing is given back and
the operation does not run again.

The refusal of what the driver can do without starts no such reclaim:

| Refused | Instead |
| --- | --- |
| [another frame slot](#frame-slot-growth) | the frame waits for a slot the engine has, which makes no more |
| the utility ring | its frames take frame slots |
| a larger scratch depth for a [Z-free](#z-free-frames) end | the frame keeps its attachment |
| a [region frame](#region-frames)'s own state | the part is rendered at its whole extent |
| a truncation witness's BO | the draw stores to a sink that nothing reads |
| a texture's new storage for a write in the open frame | the frame is submitted first |
| a copy of a shadow whose parts changed | the shadow is built anew, with the retry |

A GPU draw that still has no room is split: its primitives become one canonical index list taking
half as many per slice, down to one primitive.

#### Shader code shared between contexts

Every context of a screen has its own engine on the screen's one DRM file, and the file's CODE
range (512 KiB windows: six on SGX535, four on SGX545) holds the shader code of all of them:

- each engine's frame slots;
- its utility ring (32 slots of 8 KiB);
- its writer's program chunks (132 KiB at most);
- the code arenas of its frame states.

A CODE BO the kernel refuses for room is asked again after the other engines of the file give
back their caches (`code_reclaim` in
[poulsback_engine.c](../../../src/gallium/mesa/poulsback/poulsback_engine.c)):

- Only an engine between frames is reclaimed: no frame, kept job or split chain open, and no job of
  its slots still running, since closing a BO waits for its jobs.
- It loses its writer's states and programs and its utility ring, and makes them again at its
  next frame or pass. A ring refused then stays refused, and its frames take frame slots.
- An owner claims its engine for each call that reaches its writer or slots, and keeps the claim
  while a frame is open. A reclaim takes only an unclaimed engine and never waits for one.

A new engine's BOs (its first frame slot, its query counters and its writer's indices) are first
asked for without the kernel's wait. After a refusal the other engines give back their caches and
the screen [the storage it keeps idle](resources.md#buffer-allocation-and-out-of-memory), and the
BOs are asked for once more, with the wait (`poulsback_engine_create_reclaiming`). Refused then, the
context is not made (`EGL_BAD_ALLOC`), rather than skipping its draws later. The file's limit of 64
contexts is no want of room and is not asked again.

A slice whose copied rows no frame holds (its row span past the 4 MiB stream limit: a
long loop's closing line, a fan's hub and far rim) first gathers its own rows instead. What has
no room after that is skipped with the `no room after reclaim and split` line and counted in
`skipped_draws`.

### Texture holds

A new texture also ends a frame in two cases:

- **Deleted textures.** The frame has draws and the textures it samples that the
  application has deleted (the frame holds their last reference) pass 32 MiB. They
  stay charged against the kernel's BO budget until the frame's job completes, and
  new textures, each drawn and deleted, would otherwise fill the budget within one
  frame. Each deleted [packed image](resources.md#write-combined-texture-memory)
  counts its whole BO, even when another deleted image shares it.
- **Hold count.** A new texture past the frame's 160 texture holds ends it too,
  whatever its draws. The operation then runs in the next frame, whose holds its own
  textures always fit (every advertised unit and the target load of each attempt).

Each packed image takes its own hold. Their common handle takes one place in the
128-entry submission list. `texture_room_holds` and `texture_room_deleted` count those ends
([run metrics](../../development/diagnostics.md#run-metrics)).

Each draw asks whether the frame holds its textures already. The context keeps, by a
hash of the image, the place in its list where it put it; the entry there decides, and
the list is searched only when it is another. The image itself carries no mark, because
contexts on several threads share it.

### Frames refused at submission

A frame refused for capacity by `SUBMIT` (nothing queued, after the kernel's own
reclaim wait) is submitted once more after step 2 of
[the reclaim](#capacity-reclaim-and-split) (Mesa is the only retrying layer), with a
[mask scratch](#without-the-scratch) if it lacked one. A frame whose flush finds no storage
before `SUBMIT` asks for it once more in the same way. Refused again, the frame is dropped,
named once and counted.

#### Volume slice frames

A volume slice's frame refused that way is kept instead, with its query units and
texture holds. The next flush, or the next operation before it appends anything,
submits the same job again, once, after step 2 of the reclaim; a flush that hands out a fence does
so itself, so that the fence covers the frame. Refused again, it is dropped like any other frame
and the operation goes on; a context destroyed with it gives it up, named and counted
with the dropped frames.

An operation after a framebuffer change that waits for the slice goes on as well: the
slice is resolved without the dropped frame and the new framebuffer bound. Only a
slice with a published part whose own jobs are refused too skips that operation, by
the same line as a draw without room.

#### Split parts and frames refused before SUBMIT

These are dropped like any other frame; the slice goes on without them:

- a split's part refused at its `SUBMIT`;
- a frame its render could not end;
- a frame of clears alone refused before it reached its `SUBMIT` (an allocation of the
  flush), after the one reclaim.

A frame with draws refused before its `SUBMIT` stays open with them once, and the next flush ends
it.

If it is refused before its `SUBMIT` again, that flush reclaims and, when the wait for the
context's jobs did not fail, acquires the storage once more. Refused then too, or after a failed
wait, it is dropped the same way.

So a wait for its queries and a framebuffer change that waits for it end while the refusal lasts.

#### Slices at context destroy

A context destroyed while a slice with a published part cannot submit its last part
resolves the slice from the published parts.

When the slice's raw or copy job has no room either, the slice is given up with its
context, named (`slice dropped with its context`) and counted with the dropped frames.
Nothing was queued for the refused job. The volume, which only the copy job writes, keeps
the bytes from before the slice; [without a 2D core](resources.md#rendering-into-volume-slices)
the raw jobs that ran have written their rows.

A stopped context submits none of its slice's jobs, with or without room: its destroy
gives the slice up the same way. A slice whose outcome is unknown keeps its context.

### Client errors and context stops

| Result | Effect |
| --- | --- |
| `EINVAL` or `ENOENT` from `SUBMIT` itself | a client error: the frame is dropped and named, the context continues |
| An image acquire's `EBUSY` at the flush (`target mapped`) | the same as a client error: a CPU transfer of the target's storage this thread holds open, or one whose CPU access could not end (an acquire waits for another thread's open transfer, which only copies and unmaps) |
| A capacity refusal of a framebuffer binding's own image (a stride staging image, a depth level's image) | the change waits, as a slice's does, and is made again before the next draw or clear, which is skipped and counted while it waits; the context goes on |
| The same errno from a driver guard (the writer, the engine, an image acquire's other refusals) | a broken invariant: stops the context |
| `EOPNOTSUPP` from the writer for a single prepared draw | the draw is [skipped and named](draw-state.md#a-draw-the-frame-writer-refuses), the context goes on; for anything else that was prepared it stops the context |
| A draw's `EBUSY` for a buffer that the drawing thread itself has mapped, or that another thread keeps mapped for more than 2 s ([maps beside open calls](draw-state.md#maps-beside-open-calls)) | stops the context |
| `EFAULT` and an errno outside the SUBMIT result contract ([submission results](../kernel/execution.md#submission-results)) | may follow a push: the job is never submitted twice |

A mipmap pass's level dropped in any of these ways is made on the CPU instead
([GPU mipmap generation](resources.md#gpu-mipmap-generation)).

Besides the rows marked so, only a device error, any other failure after an append and any unknown
publication stop the context.

A stopped context submits nothing more, the frame that was open when it stopped included. Its
destroy gives that frame up and frees the context with all its buffers. The same holds for a context
that its destroy's own last flush stops. What still keeps a stopped context to the end of the process
is a job of its own that failed or whose outcome is unknown, and a target drawn through a copy or a
staged depth level with a submitted job whose result is not written back yet.

At destroy a context that met capacity writes
`poulsback: capacity: R reclaims, S splits, K skipped, D frames dropped, L loop-budget jobs`.
L counts jobs started early because the open frame's charge would pass
`SGX_LOOP_JOB`, or what a job with loops may hold
([loop budget](../compiler/index.md#splitting-a-frame-into-jobs)). A frame with a depth
attachment splits through the engine's F32Z scratch, which keeps its depth exact, and without that
scratch through the attachment's own store, which rounds it once per split.

### No allocation after an append

What a frame needs is allocated before its appends:

- the engine allocates its first frame slot and the occlusion query BO when it is
  created;
- a further frame slot between frames;
- its utility ring before the first pass's preparation;
- the scratch depth of a frame without a depth attachment is sized while its first
  operation is prepared (and, to the size a [Z-free](#z-free-frames) part last missed,
  a frame with one's, which keeps its attachment when that fails);
- a draw's coalesced vertex rows are uploaded while it is prepared;
- the query frames are allocated with the first query.

Three allocations come later:

- a [region frame](#region-frames)'s own frame state exists only once the
  flush knows the region. It is built at the frame's end, and a failure renders the
  part at its whole extent (counted `region_whole`);
- the truncation witness BO is made at the first draw that has a witness, without the
  kernel's wait. Refused, the draw stores to a sink
  ([truncation reports](../compiler/index.md#truncation-reports));
- the [mask scratch](#the-mask-scratch) is sized again at SUBMIT, at the job's ZLS pitch.
  Refused, a job that can split is refused too ([without the scratch](#without-the-scratch)).

## Frame writer

`src/raster/poulsback_frame.c` is the shared plain-C command writer. It accepts
caller-owned BO operations and constructs commands without issuing ioctls. This
section lists what it writes, its limits, how Gallium plans operations against them,
and how clears and depth readback work.

### What the writer builds

`src/raster/sgx535/sgx535_frame_emit.c` writes the SGX535's words of the TA stream, the target, the
registers and the background, `src/raster/sgx545/sgx545_frame_emit.c` the SGX545's. What the writer
needs of its core for a GPU draw is in the record of `src/raster/sgx_frame_core.h`.
`poulsback_frame_end` writes the TA stream first. Then it describes the render in the terms of
`src/raster/poulsback_frame_desc.h`: the target and what is loaded and stored, from which the
target and register words come, and what the pixels are before the first object, from which the
background comes. One part of that description is in hardware words already: the texture of a
sampled background, as its texture words. Every buffer has its GPU address when its words are
written, so a word is written once, with its final value.

- **Frame state:** size and depth/no-depth select a persistent state
  (`sgx_frame_state`). It holds what every frame of that size shares: the
  vertex programs, the two fullscreen objects a stream can open with, the pixel
  event's programs and the scene's end. The PBE words name the target, so each frame
  writes its own (`sgx535_frame_target`), and the pixel event's data that points to
  them (the core's `tile_end`). The clear colour is not part of its identity.
- **Clear payload:** the chosen batch captures packed ARGB once. The constant
  background object, its program and its PDS programs are written into the idle
  slot's own buffers, which BGOBJTAG names. A later ClearColor setter without a
  clear cannot alter that payload. Cached or submitted code is never patched.
- **Continuation:** a frame without a sampled load (a clearing frame, or one loaded by a TA draw)
  also binds the sampled background object for its target into the slot's second
  CODE/background-object pair, its PDS leaf after the frame's background, and names it in SUBMIT's
  `continuation`; a frame with a sampled load names its own background.

    A linear BGRA8 target takes the stride load. Any other target (a twiddled square level or cube
    face, R5G6B5, A1R5G5B5, A4R4G4B4, A8, R8, R8G8) is sampled as one level of its own stored
    form, nearest and clamped: the texture unit returns the 16-bit forms in the tile's byte order
    and the 8-bit forms replicated, which the PBE packs back unchanged ([device
    witness](#continuation-witness)). An SGX545's unit returns the byte of A8 and R8 in the lowest
    place, and the background's program replicates it.

    Stride rows are read at the frame's width when their pitch is the texture unit's for it (rows
    of 32 texels), else at the rows' own width when that is a multiple of 32 texels; other rows
    name none, and their scenes cannot be split.

    The kernel uses the continuation only for renders after a partial render ([split
    scenes](../kernel/engine.md#out-of-memory)).

- **Split chain depth:** see [split chain depth](#split-chain-depth) below.
- **Region frames:** see [region frame state](#region-frame-state) below, and
  [region frames](#region-frames) for when the context asks for one.
- **Kind of draw:** where the colour comes from, a solid draw's colour and the culled winding
  select a state task and its programs (the core's `kind`), placed in the frame state's arenas.
  A CPU draw adds its vertex PDS program and its list (the core's `cpu_draw`).
- **GPU draw:** vertex code is placed once per program identity. Attribute DMA
  names VBO spans in place; client arrays and converted indices go through the
  stream.

    Each draw supplies vertex SECONDARY constants/PDS and an index list (the core's
    `gpu_draw`). When the
    constant table holds only literals and dwords of the bound uniforms, a draw names
    its block (`constants_serial`, the uniforms' change count). A draw with the last
    draw's program and name sends its SECONDARY state tasks with that block's address,
    in one frame only. A block with a bias, a texture word, a loop cap or an address
    has no name.

    The stream is write-combined, so a converted list that is rewritten
    afterwards (rebased, an odd-start strip's swapped pairs, EDGETRIS) is built
    in the context's cached scratch and copied into it once ([reading GPU
    memory](../kernel/memory.md#reading-gpu-memory-on-atom)).

    The draw's base TA entry is 44 bytes, before any extra pixel state.

- **Stream start:** see [stream start](#stream-start) below.
- **Backend pixel state:** the opaque variant's USE, pixel PDS, SECONDARY block
  and per-draw ISP groups are named by an additional TA state task. Uniform
  values are data, not part of the kind of draw.

    The frame keeps up to 64 pixel states, hashed by program, allocation,
    iterations, ISP words and constants; equal state reuses the earlier task, and
    two states of one hash slot replace each other. The memo resets at begin or
    discard.

- **Per frame:** header, ordered draw entries, trailer, event and target PBE
  fields. Each draw has one set of programs, whatever else its frame draws: a
  colour input travels as the four F32 components of TC0, which keeps the
  vertex/PBE channel order.

### Continuation witness

A device run draws one frame past the parameter buffer over one half of each target below. Only
the continuation's load and the PBE store move the other half, and every texel of both must stay
exact:

- twiddled square levels, 512 x 512: the -Y face of a BGRA8 and of an R5G6B5 cube, and level 0
  of an R5G6B5, A1R5G5B5 and A4R4G4B4 2D mipmap chain;
- stride rows, 2D textures of one level (a render target of one level is laid out as rows, but for
  [some squares](resources.md#drawn-squares)): A8, R8 and R8G8 at 512 x 512; A8, R8, R8G8, R5G6B5,
  A1R5G5B5 and A4R4G4B4 at 400 x 400 (rows of 416 texels, read at the frame's width).

Every form passes on the Dell Inspiron 1210 and the Fujitsu LOOX U/C50N with one and with two
partial renders and no reserve resume. With the continuation withheld
(`POULSBACK_NO_CONTINUATION` in a self-check driver), the same kind of frame takes the kernel's
one reserve resume.

On the SGX545 of a [Fujitsu STYLISTIC Q552](../../devices/tablets/fujitsu-stylistic-q552.md), tested by
[poulsback-remote-lab](../../devices/index.md#remote-lab), these targets of 512 x 512 pass with two
partial renders: stride rows and level 0 of a mipmap chain in BGRA8, R5G6B5, A1R5G5B5, A4R4G4B4, A8, R8
and R8G8, and the -Y face of a cube in BGRA8 and in the three 16-bit forms. The levels in A8, R8 and R8G8
are drawn into rows and copied.

### Split chain depth

A job of a split chain (the depth buffer given to `poulsback_frame_end` names a
`poulsback_frame_depth_chain`) keeps its depth between jobs in a separate F32Z scratch
buffer instead of in the attachment, whose D24S8 rounds it.

Hypotheses, not measured on a device:

- F32Z stores and loads back exactly;
- the two formats of ISP_ZLSCTL may differ;
- the scratch is untiled with the stencil plane after the depth plane;
- a load that follows an earlier job needs FORCEZLOAD.

Register setup:

- ISP_ZLSCTL loads the attachment or scratch when the job needs it. Every
  intermediate job stores the scratch. The final job stores the attachment
  unless it ends at a swap that [discards the window's depth](#discarded-window-depth).
- The side that is the scratch has ZLOADFORMAT or ZSTOREFORMAT F32Z, the other the
  attachment's format, and the extent is the attachment's row pitch.
- The load and store bases (0x484 to 0x490) name the scratch on that side, the stencil
  bases at the end of the depth plane in it. `poulsback_frame_scratch_bytes` sizes one
  or both planes, at the attachment's pitch and rows: every job of a chain renders the
  whole frame, never a [region](#region-frames), so each finds the stencil plane at the
  same offset.
- The caller sets `stencil` for every attachment with a stencil plane (Z24S8) and
  clears it for Z24X8. A scratch without one has no stencil load or store, and its
  stencil bases stay on the attachment.
- The scratch is listed once after the target, written only when the job stores it.

A job without a chain is unchanged. SUBMIT accepts a ZLS base on another BO than the
attachment's when it lies, extent included, in `0xcb0`'s 256 MiB window
([ZLS bases](../kernel/engine.md#submit-limits-and-zls-bases)).

### Region frame state

A target given `region_width` and `region_height` (a rectangle of whole tiles from
`region_x`, `region_y`) ends as a frame at the target's origin to the rectangle's far
corner, whose terminate record starts at its first tile (a depthless frame; no later
than its macrotile split, below), when the frame admits it.

Such a frame has:

- a real frame state of that size (its own TE screen, MTE screen, region arrays,
  mask/clear and kinds of draw; never the window's state with a patched size);
- each draw's group rebuilt under it;
- the colour and depth at the attachments' pitch (the PBE line stride, the ZLS extent
  from the window's depth rows). A frame without depth has only the colour's pitch and
  binds the engine's scratch without a store, as no later job loads it: a depthless
  frame makes no chain.

The context's clip-space objects (W 1) move to the region's viewport and keep their
pixels.

The sampled background object (the load, or a clearing frame's continuation) samples
the window's texture:

- DOUTT1's width is the unregioned frame's logical width W, never the target's
  stride / 4, its height the frame's;
- the geometry is the frame's w x h;
- the right-hand vertex's U is w / W (as a float; exactly 1.0 without a region, so a
  whole frame's object is unchanged).

Anything else ends the frame at its whole extent, unchanged: a top-left pixel off a tile, a
clip-space W other than 1, a depth attachment that already has its own pitch, a sampled object
whose stride pitch at W, rounded to 32 texels, is not the target's, or full groups or arenas twice.

The engine reports it and the Mesa driver counts it (`region_parts`, `region_whole` in the [run
metrics](../../development/diagnostics.md#run-metrics)).

### Boxes of wider rows

A frame without depth and without a region also ends into linear B8G8R8A8 rows that are wider than
itself, up to 2048 pixels: its target is a box of an image, given by the address of the box's first
pixel, the image's pitch, the bytes left from there (`end_fits`) and the pixels of a row before it
(`column`). X without a 2D core [renders so](../xorg.md#without-a-2d-core). Such a frame differs
from one of the whole image in these places:

- the PBE's line stride is the image's pitch, its clip the frame's size;
- the sampled background object samples a texture of the rows' width W, a quarter of the pitch in
  bytes. The texture begins at the start of the box's first row, as one from the box's first pixel
  would end behind the image's last row; the box's columns are U from column / W to
  (column + w) / W. The object reads the frame's own texels alone, so of the last row only they,
  rounded to 32 texels, must lie in the buffer.

### Stream start

A frame's TA stream opens with one 32-byte entry whose INDEXLIST, the stream's first,
sets IDXPRES3 and sends WRAPCOUNT `0x003fffff` after its word 2. The draws' lists after
it stay at five words without the word; what the hardware does with the counter in
later lists is unmeasured.

| Frame | First entry |
| --- | --- |
| With depth that it does not load | a full-screen clear at depth one; the background object's MASK bit sets the draw mask, and the clear covers every tile, so no tile is empty |
| Every other frame (one that loads its depth, one without depth) | a full-screen viewport-pass mask entry |

Inferred: the clear can be left out without depth, as no draw in such a frame compares
depth and it stores none (its scratch is bound for partial renders only).

### Writer limits

Up to 16 frame states and 256 COLOR0 draw groups per state are cached. PDS/code arenas use
bounded chunks; recycling waits for successful GPU completion.

The writer draws only what a preparation reserved: each draw takes one item of the last one, and
a draw without an item is refused, and what is left of that preparation is void.

A full state's groups are recycled only in a frame's first preparation, before its items or for
the first of them: an operation that needs more new groups than the state holds answers
`POULSBACK_PREPARE_NO_FIT` with the groups it resolved kept.

A refused draw uses its item and leaves the frame as it was: a CPU draw takes back its own ISP record, and a GPU
draw marks the frame's TA as sampling textures only once it is written.

One hardware batch holds what its slot buffers take, with no draw count of its own:

- each GPU draw takes its TA entry (44 to 60 bytes; on SGX545 40 more after points, for the
  [triangle before it](../../hardware/3d.md#draws-of-the-sgx545)), and each frame helper its own (28 bytes, or 36
  with ISP words of its own) and a 64-byte vertex PDS program, in the 64 KiB TA window at the
  start of the 512 KiB PDS slot;
- GPU draws' programs take the rest of the slot;
- draws take bytes of the [current vertex stream](#vertex-stream-sizing);
- a frame starts with 512 free program places;
- 92 additional BO places are guaranteed. The arenas of the kinds of draw and additional BOs
  share 107 places in the 128-entry submission list.
  After a draw, an operation with all its kinds built can also use the places
  for arena chunks the frame state has not allocated. A new kind
  ends the batch before it can take a borrowed place. A smaller region that
  would switch frame states falls back to the full extent while borrowing.
  The SUBMIT limit and the reserves for program chunks and other objects do not change.

The plan ends the batch where the first of these runs out. The window alone takes
1,086 to 1,480 GPU draws, and a caller that collects draws for one preparation (the
DDX's Render rects) collects at most 1,086. An item repeating the previous item's draw
is planned without a second pixel state, as the writer reuses it.

GPU index values must fit the supported domain. The writer's static u16 sequence
contains 65,536 entries.

### Planning an operation

Gallium plans each operation before appending any of its preservation, mask, stencil,
clear or foreground objects.

1. The plan accounts for object count, aligned stream/PDS storage, BO references and
   immutable program and state placement.
   One GPU draw in a frame with draws first asks whether it fits by the most a draw can use, with
   its programs placed already: then the plan could only agree and is left out. A `POULSBACK_SELFCHECK`
   build makes the plan as well and refuses the draw where the plan does not fit, needs more or has a
   program to place.
2. Preparation reserves those resources, including sampled-background slot owners.
3. Input emission then uploads and marks storage for the actual batch sequence before
   helpers or foreground are appended.

#### Load, clear and discard actions

Logical colour, depth and stencil initialization have independent
LOAD/CLEAR(value)/DISCARD actions.

- Absent attachments and the depth-only PBE sink have no logical store promise; their
  qualified physical stores/owners remain.
- A whole colour clear with live Z/S loads packed Z/S without sampling old colour.
- One-plane or masked clears use the existing write-enabled helpers so the other
  plane/bits survive.
- Z/S hardware loads/stores remain coupled; independent logical actions do not invent
  independent register bits.

#### Covering first draw

A frame part that no clear began loads its target's colour: the sampled background or a load
draw. Its first draw skips that load when the draw itself writes every pixel, whatever the
target held (`first_draw_covers` in `poulsback_context.c`): a video player's pass into an
uncleared FBO or window, which st's `glInvalidate*` does not reach. Every condition holds:

- one single-sampled colour target, no slice or fanout, no
  [mixed framebuffer](resources.md#mixed-framebuffers); a depth or stencil attachment only when
  the draw neither tests nor writes it (no depth test, depth write or stencil test): the
  attachment keeps its own load;
- no depth copy, no [face pair](draw-state.md#face-mode-pairs), and not a draw rendered in bands;
- no blend, logic op, alpha test, alpha to coverage or discard; the colour mask writes every
  channel the format stores (an X8 channel need not be written);
- filled, unculled triangles without stipple or clip planes, the viewport and the scissor (when
  on) over the whole target (each clips and masks the draw);
- the vertex program outputs one float input's x and y unchanged as the position, z and w
  constants with w > 0 and z inside the clip volume (`sgx_vertex_nir_position_input`);
- the sub-draw is 6 triangle vertices, or 4 of a strip or fan, each a corner of one
  axis-aligned rectangle whose two triangles are the halves of one diagonal, and that
  rectangle contains the target. The corners are the vertices' window coordinates as they are,
  off the target too: two different off-target vertices never pass as one corner. The CPU reads
  those few vertices (`poulsback_vertex_input_xy`);
- the operation draws all of the sub-draw from its first index (`whole` in `gpu_operation`):
  a slice of a capacity split, or a later part of a run drawn alone, keeps the load.

Anything else keeps the load. The part's colour then starts undefined, as after a colour
clear's DISCARD, and is the draw's. If the
[frame writer refuses the draw](draw-state.md#a-draw-the-frame-writer-refuses), the part is dropped
and the next one loads (both are counted). The `colour_loads_*`
[metrics](../../development/diagnostics.md) count the parts by load kind; `poulsback-draw-runs`
checks which first draws cover.

#### Pending clears

A framebuffer change normally submits the open frame. If that frame holds only a whole colour
clear (nothing drawn, no depth attachment, no slice, fanout, mixed surface, colour copy, mipmap
pass or query, and no view of the target bound), it is not submitted.

The clear is held for its target and the frame is dropped (`poulsback_context_clear_defer`). So
a client that clears the window, renders a pass into an FBO and then draws to the window gets
one window job that starts cleared, not a clear-only job and a reload of the window.

- **Replay.** A later binding of the same surface, whole and at the same size, starts its
  frame with the held clear again (`poulsback_context_pending_replay`). Nothing is loaded.
- **Commit.** Every other use renders and submits the held clear first, as its own job
  (`poulsback_context_pending_commit`):
    - a flush, so a fence or swap after the clear follows it;
    - `fence_server_sync` (glWaitSync), which keeps the clear ahead of the other context's work,
      as when the change submitted it;
    - a map;
    - a bound view;
    - `flush_resource`, which is a present;
    - a blit or copy that reads or writes the target;
    - `generate_mipmap`;
    - a binding of the target in any other form, such as another size or layer, or as depth;
    - the context's end.
- **Drop.** A held clear whose target only the context still references is dropped, because
  nothing can read it again (a resize or a deleted buffer).
- **Refusals.** A commit is a frame of its own, with the flush's rules for a capacity refusal: its
  job is submitted once more after a reclaim and, if refused again, dropped and counted; the use
  goes on.

    Only a stopped context ends the use; the held clears it can no longer render are counted
    as dropped frames.

    A framebuffer change that cannot be made yet (a capacity refusal, or a change awaiting a
    colour copy) leaves no frame for the clear: the named clears are dropped and counted
    before the use goes on, so a held clear never lands after a newer write.

Colour only: a framebuffer change submits a frame with a depth attachment. At most
`POULSBACK_PENDING_CLEARS` clears are held. Another context sees a held clear only after this
context flushes, as GL requires.

#### Ordering

A preserved attachment or pending query/store first submits any older observable
batch once. The new operation reserves storage and opens the slot before committing
nonsampled LOAD, even when no opener quad is needed. Readiness records a successfully
encoded pending operation, not completed GPU content; publication/completion keep
their existing ownership rules.

#### Operations that do not fit

A complete operation that cannot fit a nonempty batch submits that batch once,
preserves the logical attachment views and owners, and replans against a fresh slot.

- Colour/depth/stencil are loaded through the existing dependency ordering.
- An active query retains its accumulated frames and obtains its new counter only
  after the boundary.
- GPU draws and partial clears share the continuation and helper-commit rules.
- Helpers never count as query samples.

#### Errors

Capacity has a distinct preparation result.

- Negative allocation/validation errors preserve their primary error and stop the
  operation.
- A fresh oversized operation fails explicitly.
- An unexpected emission failure stops the context without replay, except the frame writer's
  [refusal of a single draw](draw-state.md#a-draw-the-frame-writer-refuses), which is skipped.
  What a refused submission does is in
  [frames refused at submission](#frames-refused-at-submission) and
  [client errors and context stops](#client-errors-and-context-stops).

A batch of clears alone renders with an object that writes nothing. Logical attachment
lifetime, clears and submission are owned by `poulsback_context_frame.c`.

### Clears and depth readback

A full colour/depth clear restarts the open frame at depth 1.0; a clear depth other
than 1.0 is then written by a quad. Such a clear without room for its quads is skipped
whole: the draws before it stay dropped and the frame's state is put back. A frame that
began with a load of its colour, also under a clear of depth or stencil alone, or with a
draw over the whole target loads the target again before the next draw. A depth or stencil
clear made earlier in such a frame is lost with the dropped draws: later draws test
against undefined values. A clear that does not start the frame over
(scissored, or of some buffers) is a quad after the frame's draws with its own ISP
words. A frame that no full clear began loads its colour and depth
([target path](resources.md#surface-and-sampler-ownership)).

A depth attachment maps for CPU reads (depth and stencil readback) once the open frame is
submitted and the jobs holding it are reaped: its stored D24S8 planes themselves, or on the
SGX545 [a converted copy](resources.md#depth-resources) in the same words.

A Z16 resource maps 16-bit rows instead: a copy of the box, read from the planes unless
the map discards, with each depth rounded to 16 bits:

- read: `z16 = (z24 * 65535 + 8388607) / 16777215`;
- unmap writes the copy back as the rounded inverse,
  `z24 = (z16 * 16777215 + 32767) / 65535`, keeping the word's stencil byte.

A stored 1.0 (0xFFFFFF) reads 0xFFFF and every 16-bit value survives a write and a
read. Rendering and blits keep the planes' 24 bits, so `GL_DEPTH_BITS` says 16 while
ordering is decided at 24.

In a frame that a whole clear starts, a separate full-target ALWAYS/REPLACE object writes
the Z24S8 stencil's clear value before the first stencil draw. A frame whose clear leaves
the stencil out, or has a partial stencil write mask, loads the planes instead, unless they
are a window's and hold nothing since its swap; a masked clear is then an object that writes
under its mask.

[Native state construction](../../hardware/3d.md#current-draw-state) owns the
ISP/MTE/PDS word contracts.

### Tests

[test_poulsback_frame_golden.c](../../../tests/unit/test_poulsback_frame_golden.c) (the
`frame-golden` CPU suite) writes frames to fake buffers: the draw kinds, sizes, culls, colours,
targets, loads, chains and a chain's last job, regions, a prepared frame, a raster-only one, frames
with every place for buffers taken, replaced vertex buffers and sampling programs. It reads each as
the hardware does, from the register tables to the TA stream, the state records and the programs, and
compares every address and word with
[poulsback-frame.golden](../../../tests/unit/poulsback-frame.golden). A change that means to alter
GPU words records the file again with the suite's binary, `--print`; `--frames` prints every frame
in full, to compare two source trees.

The `frame-lists` suite ([test_frame_lists.c](../../../tests/unit/test_frame_lists.c)) builds each form
of a frame on both cores again and again, each time with one other buffer moved. Where a word
of the job's buffers follows, it is an address in that buffer, which the job's BO list then must name.
The registers and the continuation name a buffer by its place in the list, and the suite compares each
such place with the buffer that belongs there. It also checks that the job flags the buffers that it
writes, and no other.

`poulsback-frame-writer` compares the words of the frame state and of the kinds of draw with
recorded ones, wherever the writer placed them; `poulsback-frame-gpu` follows state,
programs and constants from register tables on fake BOs, including mixed GPU/CPU draws
and memo reuse. These fixtures are CPU checks.
[Tests](../../development/tests.md#graphics-apis) owns how to run them.

## Region frames

A region frame renders only the 16-pixel tiles its draws touched, instead of the whole
target. This section covers how the driver tracks what a frame part drew, when the
result becomes a region, how the writer renders it, and how EGL partial-update damage
narrows it further.

### Tracking the frame's use

A frame part that drew only a rectangle of its target renders, loads and stores only
the 16-pixel tiles it drew: a small render before a copy ends the part, a top band, or
a compositor's damaged window.

The frame writer holds the frame's use (`poulsback_frame_use`) and adds every draw it
appends, so no append can go uncounted. Its box is the union of the draws' covers,
which the context names with each draw:

- a GPU draw's cover is its mask (viewport ∩ scissor, for wide points and lines the viewport
  [with their reach](draw-state.md#wide-points-and-lines-at-the-viewports-edge): what the ISP's draw
  mask cuts it to);
- an object's cover is the rectangle it writes (a partial clear's scissor box, the
  stencil's set-up over the whole target);
- draw-mask objects set the ISP's mask alone and have an empty cover.

The use is whole after any of these:

- a draw that names no cover (the load draw);
- a GPU draw without MTE viewport words of its own, as most under the window's default
  viewport (a smaller frame state would apply its own default instead);
- a whole-view clear, which the context marks: the frame carries it without a draw.

The context also starts the record over where its frame starts, since the writer opens
a frame only at the first append, which a clear may precede; the writer itself never
clears it.

### When a part becomes a region

At the flush, the box rounded out to 16-pixel tiles and clamped to the target is the
job's region when all of these hold:

- it is smaller than the target, or reaches the target's far corner from a tile past
  the origin in a part without a depth attachment (as a compositor's right or bottom
  half: the writer renders the whole frame from a later first tile, below; with a depth
  attachment such a box keeps the part whole);
- the part began from the target's colour through the sampled background;
- its depth and stencil need no load;
- the target is a single-sample BGRA8 stride image at its base, not a mixed
  framebuffer.

Depth and stencil need no load in three cases:

- **No depth attachment.** A window made without depth, or an FBO without one, whose
  colour is a renderbuffer, a stride texture or an imported dma-buf, as a compositor
  renders its output into (the DRI frontend gives an import neither a shared nor a
  scanout bind).
- **Z-free part.** The part ends [Z-free](#z-free-frames) into a window's colour (it
  neither reads nor writes them; its scratch takes the region's, and the attachment
  keeps all of its own).
- **Ephemeral window depth.** The window's are ephemeral and hold nothing since the
  swap (no slice, fanout, depth mip, texture or depth-only target). There the
  attachment's depth and stencil outside the region are what an earlier job stored, not
  the cleared 1.0 the whole part's TA depth clear would store. EGL leaves both undefined
  after a swap. GLX does not: after [a swap that left the store
  out](#glx-swaps-over-the-whole-screen) a program that looks there finds an older frame's.

The engine decides after its Z-free choice: a job that would load depth or stencil (a
part that asked Z-free and kept its attachment, or one after a split) and a split
itself render whole, counted `region_whole`.

- An FBO with a depth attachment is never a region.
- Outside the region the target keeps its colour.
- A part that uses depth or stencil with a valid entry is never a region.

A part whose box would be a region but fails one of these conditions is counted by the
first it failed (`region_declined_*`,
[run metrics](../../development/diagnostics.md#run-metrics)).

### How the writer renders a region

The writer renders a region as a frame at the target's origin to the region's far
corner, never with a moved origin.

#### Why the origin stays

The SGX535 holds a vertex position only at frame pixels -1024 to 3071.9375 (its X and Y are fixed
point with 12 bits and 4 fraction bits, offset 1024) and clamps one outside that range without
moving its varyings ([measured](../../hardware/3d.md#geometry-and-raster-conventions)).

A vertex a GPU program places is unknown when the region is chosen.

So a frame whose origin moved right by x0 would clamp every vertex left of x0 - 1024 that the
whole frame renders exactly: a full-width compositor surface under damage at x >= 1040, a surface
partly off the target, or one straddling two outputs.

Every draw keeps its viewport, its objects and its window pixels, and the colour stays
at its base.

#### The terminate box

The frame's TA terminate record names the render clip's tile box, the first and last
column and row; a depthless region away from the origin starts it at a later first
tile. The ISP renders only the box's tiles.

Such a frame writes a terminate record and state task of its own after its TA stream,
which ends with that task instead of the state's. When the TA window leaves no room for
them, the frame renders every tile from the origin (a `POULSBACK_TRACE` line says so).

#### Macrotiles and parameter pages

The tiler still bins the frame's mask and clear into all four macrotiles of the frame
(the scene's 2 x 2 split, each the first `((tiles + 1) / 2 + 3) & ~3` tiles of an
axis). The raster's DPM deallocation frees a macrotile's parameter pages as the ISP
renders that macrotile.

On the device a box that missed a macrotile left its pages allocated after the render
(the live DPM page count stayed above zero when idle). The first tile is therefore no
later than the last tile before the split on each axis, so the box reaches every
macrotile whatever the damage; a box inside the last macrotile also renders the tiles
back to the split.

The terminate box alone keeps the ISP off the other tiles; nothing restricts binning.
No source says which region headers the tiler writes outside a narrowed box (EMPTY
ones would be skipped with PROCESSEMPTY clear, as the frame keeps it).

#### Depth and whole-frame fallbacks

- A job whose box starts at a later tile stores without FORCEZSTORE.
- A frame without depth stores no depth at all, on a kernel that
  [splits such a job](#kernel-support).
- A frame with a depth attachment renders every tile from the origin.
- The frame ends whole when the region's top-left pixel is not a whole tile, and when
  the sampled load's texture, the frame's height in whole pitch rows, would not have
  the target's pitch.

### EGL partial-update damage

A window back buffer with an `EGL_KHR_partial_update` damage region
(`eglSetDamageRegionKHR`, the screen's `set_damage_region`) keeps the bounds of its
rectangles, flipped to target rows and clamped to the target, until the next set or the
swap's reset. Rectangles that cover nothing are the whole target.

`EGL_KHR_partial_update` leaves pixels outside the damage region undefined and the
buffer keeps them, so a frame part into it changes none there: its box is the draws'
within the bounds.

While the bounds round up to a region smaller than the target, its draws carry MTE
viewport words even under the window's default viewport, so that each names its cover (as a draw
with polygon offset units always does on SGX535).
A draw without a cover (the load draw, a CPU draw) still keeps the use whole. The
region is the tiles the box rounds out to, under the conditions above.

## Z-free frames

A Z-free frame part has a depth attachment but uses neither depth nor stencil, so its
job skips the attachment entirely. This section covers what the job binds instead, how
use is detected, when the engine takes the Z-free form, and how the attachment's
validity is tracked.

### What the job binds

A frame part with a depth attachment that neither reads nor writes depth or stencil
does not load or store its attachment. Its job binds
the engine's private depth scratch in the attachment's place, with:

- the attachment's depth state and pitch;
- no ZLS load (`no_depth_load`, so the TA stream keeps its depth clear);
- no store (`no_depth_store`: no later job loads the scratch; a partial render still
  stores and reloads there).

The attachment keeps its contents bit for bit.

No draw of a frame samples the frame's own depth attachment (such a view is refused by
name), so no draw's BO list names it either. The job neither lists nor fences the
attachment's BO and holds no reference to it, and a CPU map of the attachment
(`glDrawPixels` or `glReadPixels` of depth or stencil) or its release does not wait for
it.

### Detecting depth and stencil use

The frame writer ORs the part's use into the [frame's use](#region-frames) from the
words of every draw it appends: a draw's or an object's own ISP words
(`sgx_isp_uses_zs`). A draw uses depth or stencil when it has:

- a depth compare other than ALWAYS;
- a depth write;
- a stencil word with a value or write mask, either face.

A draw that takes its group's ISP state counts as using them. The context marks every
depth or stencil clear, which each part materialises.

### When the engine takes it

A part asks for it at every flush that is not a split, on a single-sampled attachment
of its own (no slice, fanout, depth mip or depth-only sink). The engine takes it
outside a split chain only, which holds the scratch, and when the scratch holds the
attachment's bytes at its pitch.

A part that asked while the scratch was short keeps its attachment. The next frame's first
operation grows the scratch to what that part needed: the larger of the attachment's depth bytes
and its pitch times its rows in 32-row units (about 4 MB at 1280 x 800, once per engine; a
context that never asks keeps its scratch as it was).

A failed allocation leaves the frame its attachment and is not asked again for that size.

A part that asked and kept its attachment is counted `zfree_whole`, a taken one
`zfree_parts` ([metrics](../../development/diagnostics.md)).

### Attachment validity

A flush marks the attachment's planes valid only for a part that used depth or stencil
(a split always: its depth is in the scratch for its chain).

- **Neither used.** The part leaves the entry as it was, taken Z-free or not: a valid
  entry stays exact, and an invalid one (a window's after a swap) stays invalid. So the
  part after it loads nothing, starts from the TA depth clear as the frame's first part
  does, and may be a [region](#region-frames).
- **Depth written.** A part that wrote depth, a region's too, makes the entry valid, and
  the part after it loads what it wrote.
- **Chain cut short.** A chain that ends without its last part (a part dropped or never
  begun, a whole clear, a stopped or destroyed context) leaves the attachment the planes
  it had before the chain. The entry loses the bits it gained since the chain's first
  split and never gains one, so an invalid window entry stays invalid and the next part
  loads nothing.

## Draw mask across partial renders

This section covers the mask scratch buffer that keeps a job's ISP draw mask across
the kernel's partial renders.

A job whose draws cut the ISP draw mask (a viewport or scissor smaller than the target)
keeps the mask in its stored depth only when that depth is F32Z
([HW-RASTER-006](../../re/register.md#hw-raster-006--the-draw-mask-across-a-partial-render)),
and attachments are D24S8 or D16.

On SGX545 the stored depth of any frame keeps the mask: such a job has `DRAW_MASK_CUT` alone, and
nothing below is made for it (`mask_in_depth` of the
[core's record](../../architecture/gpu-cores.md#the-frames-core)).

### The mask scratch

The context marks such a job (`job_mask_cut`, from its first cut until the frame ends).
At the first cut, before that operation appends anything, it asks the engine for its
mask scratch at the frame's extent or the depth attachment's, whichever is larger
(`poulsback_engine_mask_ready`).

| Property | Value |
| --- | --- |
| Count | one DEPTH-class BO per engine |
| Layout | 5 bytes a pixel (an F32Z depth plane, then a 1-byte stencil plane), rows and pitch padded to 32 |
| Growth | only when a larger frame cuts its mask, after the engine's slots |
| DEPTH class | the DEPTH class's 20 MiB BO holds the scratch of a 2048 × 2048 frame |

The engine names it in that job's SUBMIT (`DRAW_MASK_CUT`, `mask_bo`, `mask_stencil`)
when it holds the job's planes at the job's ZLS pitch and lies in the depth's 256 MiB
ZLS window, and sends `DRAW_MASK_CUT` alone otherwise.

No job or flush is added; a job that never splits binds the scratch and never touches
it. Submission sizes the scratch again at the job's ZLS pitch. Every cut job keeps a SUBMIT
place for the scratch (`POULSBACK_ENGINE_MASK_BOS`), in addition to the frame's places for its
continuation and its query.

### Without the scratch

A cut job that can split (depth planes and a continuation) needs the scratch. The
kernel refuses its SUBMIT with `ENOSPC` before publication, and its frame is dropped,
in two cases:

- the allocation is refused, at the first cut and after the reclaim that follows the refused SUBMIT
  (a later frame asks again; the smaller scratch it would have replaced stays and still serves the
  frames it holds);
- the scratch cannot serve the job: it lies outside the depth's ZLS window, or the job's
  list has no place for it.

The resubmission of a refused job, at once or by the flush after for a
[volume slice's](#volume-slice-frames), follows a reclaim. It asks for the scratch with the kernel's
wait and names it, unless the job names one already (`mask_pending` in
[poulsback_engine.c](../../../src/gallium/mesa/poulsback/poulsback_engine.c)). After a failed job it
returns that job's error instead.

The first refused allocation is logged, once a process. A job holding draws ends before that first
cut, once, as a batch that does not fit, so those draws still render.

The kernel counts a partial render of a cut job without the scratch as
`mask_noscratch` ([diagnostics](../kernel/diagnostics.md)).

## Discarded window depth

After a swap, a window's depth and stencil may be undefined, depending on the API. This
section covers when the driver can skip storing them.

### EGL

EGL leaves a window's ancillary buffers undefined after `eglSwapBuffers` (EGL 1.4
§3.9.1), and Mesa's EGL swap invalidates the window's depth/stencil buffer
(`pipe_context::invalidate_resource`) after the frame's last draw and before the flush
with `PIPE_FLUSH_END_OF_FRAME`. The context marks the attachment's planes invalid.

The frame's job stores no depth or stencil when both hold:

- the invalidated buffer is the open frame's own depth attachment of an ephemeral
  window buffer (non-sampleable, non-shared, beside one window colour buffer, no slice,
  fanout, depth mip or depth-only target);
- that flush ends the frame with nothing drawn or cleared since.

Then its ISP_ZLSCTL has no store bit (FORCEZSTORE included; the force bits only drop, so
no forced load meets an empty tile with PROCESSEMPTY clear), the attachment stays bound,
and the planes stay invalid. So the next frame loads nothing and keeps its TA depth
clear.

A split, a slice frame and a Z-free part do not take this skip. Of a chain only the last part
does: it loads the scratch and stores nothing, also where none of its draws uses depth.

### GLX and other flushes

GLX keeps ancillary buffers across `glXSwapBuffers` (GLX 1.4 §3.3.10 makes only the
back buffer undefined; §2.1 ties ancillary buffers to the drawable), and Mesa's GLX swap
invalidates nothing, so GLX frames store, but for those of the next section. These store, too:

- FBOs;
- flushes without `PIPE_FLUSH_END_OF_FRAME` (`glFlush`, `glFinish`, CPU access);
- a frame drawn or cleared after the invalidate.

An invalidate of any other resource only clears that resource's depth/stencil validity,
which only a depth attachment uses.

### GLX swaps over the whole screen

A game clears depth at the start of each frame, so nobody reads what its swap stored. For a
window that covers the whole screen the driver leaves that store out once it has seen the
program clear first, frame after frame, and at once for a [program that is known never to need
it](#programs-that-never-need-old-depth). That departs from GLX: a program that changes its
habit then finds [depth that is wrong until its next full redraw](../../using/limits.md#depth-after-a-whole-screen-swap).
[poulsback_context_swap_depth.c](../../../src/gallium/mesa/poulsback/poulsback_context_swap_depth.c)
decides at clears, at the ends of a frame's parts, at maps and blits and at swaps. A draw does nothing
for it unless it tests stencil, or the frame has cleared only a rectangle and the draw changes the
draw mask.

**The window.** Mesa's X11 loader says with the swap whether the window covers the whole screen
(`PIPE_FLUSH_POULSBACK_WHOLE_SCREEN`, [whole-screen-swap.patch](../../development/building.md#mesa)):
the X server has flipped to the last frame it completed, and the window has the root window's size
and place. A new size or a move of the window itself ends that at once. The loader hears of nothing
else: a window that something covers, whose parent moves or whose root window takes another size
ends it with the first swap after the server has reported a copied frame, one to three frames later.
A window over one of several monitors does not count.

**What is learnt.** A frame is clean when it clears depth and each of its uses of depth or stencil
lies inside what it has cleared before that use. The swap of the 300th clean frame in a row leaves
the store out, and so does each after it. The count starts anew when the window does not cover the
screen, after more than 250 ms between two swaps, and with another depth buffer: a new size or
another drawable. A frame that touches neither plane, such as a menu's, counts neither way and
leaves the stored depth as it was.

**What is cleared.** One rectangle of depth and one of stencil is known for each frame. A clear
under a scissor, as a game makes whose view leaves room for a status bar, adds its rectangle if the
two together are one, or if it holds the known one. Otherwise the known one stays: a box round both
would hold pixels that nobody cleared. A draw counts with the rectangle of its [draw
mask](draw-state.md#the-box-of-a-draw-mask), scissor and viewport together, with how far wide points
and lines reach past the viewport. Where its corners lie is not known: a draw under the whole
viewport uses depth everywhere. What the swap leaves out includes the pixels outside the cleared
rectangle, which an earlier frame may have written.

**Stencil** shares a word with depth. If the window's stencil was ever cleared, tested or written,
stencil has to be cleared in 300 frames in a row as well; if a frame leaves it alone, the swap
stores.

**The end of it.** A use of either plane that the frame has not cleared ends this for the context, for
good, whether or not it had learnt: each later swap stores. Such uses are:

- a depth or stencil test or write before the clear or past the cleared rectangle, and a stencil
  clear through a mask, which Mesa draws as a quad under the whole viewport;
- a map, copy or blit from or into the window's depth buffer after its first swap: `glReadPixels`,
  `glCopyPixels`, `glBlitFramebuffer` and `glCopyTexImage2D` of depth or stencil, and `glDrawPixels`
  of stencil (of depth alone it is a draw);
- a draw to `GL_FRONT_AND_BACK` that writes depth: the second buffer's draw tests against a copy of the
  window's depth;
- a use by another context, which the depth buffer remembers: a clear counts for the context that
  made it, and only until its next swap.

A part of a frame records its use of depth and stencil together. So a stencil test counts as a use of
depth, too; a clear counts for its own planes alone.

A swap that leaves the store out takes the path of EGL's with its conditions, and marks the planes
invalid. The next frame loads nothing; where it has not cleared, its depth tests see 1.0, and its
stencil tests an undefined value, which the background [does not
set](../../hardware/3d.md#pixel-pds-and-isp-words) and which that frame stores. A CPU read finds
what the last stored frame left. A flush inside a frame stores as ever, so the parts of a frame that
goes on after it are right, and a program that calls `glFlush` before each swap gains nothing.

The driconf option `poulsback_keep_swapped_depth`
([driinfo_poulsback.h](../../../src/gallium/mesa/poulsback/driinfo_poulsback.h)) turns it off.

#### Programs that never need old depth

Some programs are known whose tests come out the same whatever the frame before left, though their
frames do not look clean. For them the swaps of a window over the whole screen need no clean frames
first, and a test without a clear ends nothing. A map, copy or blit of the window's depth after a
swap still ends it for good. As above, a frame that the program submits before its swap has stored
its depth by then.

The Quake III engine is one, with both of its renderers. Each of its 3D views, be it the world, a
mirror or a head in the status bar, clears depth in its own rectangle first, and stencil if it uses
that. So a frame can have several rectangles far apart, of which only one would be known. Its 2D
pictures are drawn over that, or without any clear on a loading screen, at depth 0 and with
`GL_LEQUAL`, which passes against every depth. A frame without a 3D view ends in `glFinish`, so its
depth is stored all the same. What remains:

- A picture whose material says `depthFunc equal` needs old depth, unless one of the same frame has
  written depth under it. OpenArena's materials say that of walls and models only.
- A picture whose material has `deformVertexes` leaves depth 0 and is tested against old depth.
- `r_flares` and `r_measureOverdraw` read depth or stencil back within the frame, which ends it. The
  first number of `r_measureOverdraw` can be wrong. `r_postprocess` of OpenArena's own build copies
  depth in each frame, which ends it as well.

The engine is known by its file name up to the first dot: `ioquake3`, which Debian's `openarena`
starts too, `ioquake3_opengl2`, or `openarena`, OpenArena's own build. The names stand in
[poulsback_screen.c](../../../src/gallium/mesa/poulsback/poulsback_screen.c), for the reason given
for [names hidden from one program](index.md#names-hidden-from-one-program). The driconf option
`poulsback_drop_swapped_depth` says the same of another program. `poulsback_keep_swapped_depth` goes
ahead of both.

## Unchanged depth

A job that would only write back the depth it loaded can skip the store. This section
covers when that applies, the equivalent skips for depthless and Z-free jobs, and the
kernel feature all these skips depend on.

### Loaded and not written

A job that loaded its depth and stencil from the buffer it stores them to (no chain
part, whose sides differ) and that no draw or clear of its frame may have written
stores nothing. Its ISP_ZLSCTL loses its store bits, FORCEZSTORE included, as a
discarded one's do. The store would write back the bytes the load brought in, so the
buffer and its planes' validity stay what they were.

The frame writer ORs each draw's `sgx_isp_writes_zs` into the frame's use
(`zs_written`). These count as writes:

- a depth write (ISPA without NO_DEPTH_WRITE, whatever its compare);
- on a face with stencil words, a stencil op other than KEEP under a nonzero write mask;
- a draw that takes its group's ISP state;
- a GPU draw without fragment words;
- every depth or stencil clear.

So a frame drawn under `glDepthMask(GL_FALSE)` with stencil off or kept skips the store
on GLX and EGL windows and FBOs alike.

The record starts afresh with each frame part (a split's continuation is a frame of its
own), so it covers that part's draws alone. Every part after a split loads the chain's
scratch, so it cannot skip a store on account of unchanged depth. The last part can still
leave the store out at a swap that [discards the window's depth](#discarded-window-depth).
An intermediate part always stores the scratch for its successor. When a frame stores either
plane to the attachment it stores both because the attachment is packed D24S8.

A job without store bits still splits through the planes its store format holds
([split scenes](../kernel/execution.md)), its partial renders storing and reloading the
same bytes. A chain's last part does so with the attachment, in its own format.

### Depthless and Z-free jobs

A frame without a depth attachment and a [Z-free](#z-free-frames) part bind the
engine's scratch as their depth, which no later job loads, and store nothing into it
either (the writer's `no_depth`, the engine's `no_depth_store`); their partial renders
still store and reload it. Every job that a later one loads from keeps its stores, and so do
all parts of a chain but the last.

### Kernel support

Each of these skips (discarded, unchanged, depthless and Z-free) leaves a job without
store bits, which only a kernel that splits such a job can take through
parameter-memory overflow ([split scenes](../kernel/execution.md)).

The engine asks `BO_INFO` once at its creation (`POULSBACK_BO_FEATURE_NOSTORE_SPLIT`)
and passes the answer to the frame writer (`poulsback_frame_buffer.nostore_split`),
which drops the store bits only with it; the context takes EGL's discard only with it
too. On an older kernel every job keeps its store bits and EGL's swap keeps the planes
valid, as GLX's does.

## Raster-only utility frames

Some utility frames are a single full-target texture copy. This section covers how such
a frame runs as a raster-only job, which skips the TA pass, and what it must satisfy.

### Which frames qualify

A mipmap level's frame and a covering copy's frame (`blit_covers`), each one utility
draw of util_blitter's texture-copy program over the whole target, end as
[raster-only jobs](../kernel/engine.md#gpu-engine): a 3D job with no TA pass, which
takes no DPM context or parameter pages.

The context marks the draw (`poulsback_frame_gpu_draw.sample`) when all of these hold:

- the frame is not the [tail job](resources.md#tail-job-for-the-smallest-levels), which draws
  several levels;
- its read is unit 0's alone, the PDS's own (`poulsback_fragment_unit_varying`), in a
  plain form: no USE filter, wrap, decode or component move. An X8 target may take the
  X8 view's forced 1.0 alpha, its X byte then the sampled texel's, which X8 sampling,
  scanout and readback ignore; a dma-buf exported as X8 and imported as ARGB would see
  it;
- its result is written unchanged, and the target is not R8G8, whose tile holds R and B
  exchanged;
- no query counts it.

util_blitter's coordinates are normalized here: it copies through TXF only from GLSL
1.30 on
([what that needs first](draw-state.md#constants-flat-shading-and-ownership)).

The mark carries the read's texture words, as the draw's fragment makes them, and the blitter's
coordinates at the target's edges:

- 0 to 1 for a level, which reduces the level above it 2:1 under the same LINEAR words;
- the blit's source box over the source level's size for a copy, a negative height
  being the y-flip.

### Writer conditions

The frame writer ends a frame as such a job when its one draw is marked, and it began
cleared (no load), has no depth, no region and no chain. Any other frame, a second draw
included, keeps its TA path unchanged; `POULSBACK_TRACE` names the first rule a kept
utility frame failed (the context's, or the writer's).

### What differs from a TA job

The job keeps the frame's raster program, PBE words (a twiddled level's included) and
BO list; only these differ:

- the slot's background buffers hold the sampled object
  (the core's `background`) at the load's places instead of the
  constant one: the stride-load object with the caller's DOUTT0/1 at primary
  PDS data 2 and 3 and DOUTT2 (the address) at data 10, and one U/V pair per
  vertex (top-left, top-right, bottom-left) after the vertex block's three PDS
  state words. BGOBJTAG names it, TSPDATASIZE 2, under the frame's BGOBJ
  (MASK and ENABLEBGTAG);
- IPFMISC gains PROCESSEMPTY and ZLSCTL is 0; SUBMIT carries
  `POULSBACK_SUBMIT_RASTER_ONLY`, no TA registers and no continuation.

The draw's TA stream is still written but never read. Its pixels come from the same
texture words at the same coordinates through the same texture unit. Whether every byte
equals the TA path's (the background's coordinate setup against the TA's) is not derived
here: only a device comparison shows it.

The kernel keeps raster order in submission order, so a copy after its part and each
level after the one it reads keep their order with no sync words.

## Copies without a draw

`poulsback_frame_end_copy` ends an open frame that has no draw as a raster-only job: the copy of one
rectangle out of a texture, for a caller that knows the target's place and needs no program of its own.
X's copies on a GPU [without a 2D core](../xorg.md#without-a-2d-core) are such jobs.

The job is the one of a [sampled frame](#raster-only-utility-frames), with these differences:

- No draw was recorded, so there is no TA stream, no vertex program and no parameter memory, and the
  job waits for no change of that memory's owner. It still counts as an owner itself: the next vertex
  pass of another address space loads the memory's lists again.
- The rectangle begins at any pixel of the picture. The target's address is the multiple of 64 bytes (16
  pixels) at or before its first one, the stride that of the whole picture, and the render as wide as
  the rectangle and the up to 15 columns in front together. The first column in the target's words is
  the rectangle's (XMIN; on an SGX545 the store's first pixel), so the PBE writes the rectangle and
  nothing beside it, and nothing is loaded.
  Jobs of this form from every start column of 32, with widths from 1 to 129, were compared pixel by
  pixel on GMA 500 and GMA 600.
- Those columns save time. A job of 300 × 300 pixels from column 1 takes, in µs, with the rectangle's
  first pixel as the address, with the columns in front, and from column 0: 1250, 628 and 591 on a
  VAIO P, 1326, 645 and 607 on a LOOX U/C50N, 715, 584 and 583 on a Tunnel Creek board, 564, 494 and
  489 on a STYLISTIC Q550.
- The program at the end of a tile is one for every size, that of the smallest frame's state. Copies of
  many sizes build no further [state](#what-the-writer-builds).
- No depth buffer is named: the raster table's depth bases are 0, and `ZLSCTL` with them.
- Its BO list has the slot's buffers, the state's buffer with the program at the end of a tile, the
  target and the source; on an SGX545 also the state's PDS buffer, whose program without constants the
  background runs. When target and source are one buffer it is listed once, as written.

Without an `order` in the request the caller promises that no pixel is both read and written: one tile
may be written before another has read it. With one, on an SGX545 alone (`orders_tiles` of the core's
record), the job names the order of its tiles in [`ISP_RENDER`](../kernel/engine.md#registers): row
after row, from the left or the right and from the top or the bottom. A move to the right starts at the
right, a move down at the bottom, so that every tile is read before the job writes to it. That this is
enough rests on measurement alone. On a STYLISTIC Q552, 480 moves of six rectangles in the eight
directions by 1 to 64 pixels, alone and between frames of the same and of another client, were repeated
300 times, with the microkernel and without it, and no picture was wrong. The opposite order, as a
control, showed wrong pixels in every direction. The function refuses a target that is not linear
B8G8R8A8, rows off a multiple of 32 pixels or over 2048, a size over 2048 (with the columns in front)
and a rectangle past the buffer's end.

## Wide window stage

A window system's buffer or an imported colour buffer can be wider or taller than 2048: a window on
an extended screen up to 4064 × 4095. No frame targets it directly: the PBE's line stride and the
ZLS pitch end at 2048 pixels, and the render size at 2048 each way.

`poulsback_context_wide.c` draws such a drawable through a stage instead, up to what the 2D core
moves: rows of at most 16256 bytes (4064 pixels at 32 bpp) and 4095 of them, and at most 16 MiB a
buffer (`POULSBACK_IMAGE_MAX_BYTES`). A GPU [without a 2D
core](../../architecture/gpu-cores.md#without-a-2d-core) has no stage, and the drawable's draws are
refused.

`poulsback_texture_linear_layout` refuses a larger one where it is created, so no stage store fails
later. The DDX's Render stage for X targets over 2048 is the same idea ([targets over
2048](x-rendering.md#targets-over-2048)).

Mesa's DRI image creation refuses any image over `max_texture_2d_size` (2048), so a window's back
buffer would never exist. The vendor Mesa patch `backbuffer-size-limit.patch` lets a back buffer
(`__DRI_IMAGE_USE_BACKBUFFER`) past that check, and the driver's resource creation bounds it.
Other images, a texture's included, keep the 2048 limit.

### The stage

- Binding a framebuffer whose one colour buffer is such a drawable (BGRA8 or BGRX8, level 0,
  single-sampled) binds a stage image of its format instead, at most 2048 × 2048, standing at an
  origin of the drawable. Every frame targets the stage and is an ordinary frame.
- The context keeps the caller's viewport and scissor in drawable pixels and gives the frame both
  moved by the origin.
- Mesa caps a GL viewport at the advertised 2048, so one stage holds a GL draw's viewport. A draw
  whose mask (the viewport cut by an enabled scissor) leaves the stage submits the open frame and
  moves the stage over the mask: its corner aligned down to 32 pixels where the mask still fits
  (whole tiles), clamped into the drawable.
- The origin also keeps the viewport at -1024 to 2048 from it, inside the SGX535's vertex range
  (`poulsback_wide_place`): under a small scissor at column 1900 of a 3840-wide window, the stage
  stands at 1024, not 1792, so a vertex at column 0 stays in range.

    A GL viewport (at most 2048 wide, clipped to -1024 and the drawable's far edge) always has such
    an origin; a stage that holds the mask but not the viewport's reach moves too.

    A viewport whose clip band leaves the range all the same, far past a drawable's edge or at a
    stage deep inside it, has its part inside the range
    ([viewports past the vertex range](draw-state.md#viewports-past-the-vertex-range)).

- Mesa's own draws take the whole drawable's viewport: `glBitmap`, `glDrawPixels`, `glCopyPixels`'
  textured quad, a masked clear's quad (`clear_with_quad`), `glDrawTex` and util_blitter's scaled
  blits. Their mask is larger than the stage, or their viewport has no origin over a scissored mask
  that holds it, so their vertices decide.

    A program that passes its position through with a literal w moves the stage over the pixels its
    vertices cover where one stage holds them in the vertex range (`poulsback_wide_vertex_rect`).

    Otherwise a draw of two triangles that form an axis-aligned rectangle with affine attributes is
    drawn once per tile of its pixels of at most the stage's size. The conditions
    (`poulsback_vertex_rect_read`):

    - float elements, one instance, filled, no user clip plane;
    - under a program that passes the whole vec4 through as Mesa's st and util_blitter programs do,
      its w the same at every vertex, and the program's other outputs affine in its inputs: moves
      and MADs by constants, a clamped colour only as a copy of an input, the same at every vertex
      or within [0, 1], as the raster colour Mesa's glDrawPixels, glBitmap and glCopyPixels quads
      carry, `sgx_vertex_nir_position_passed`, `sgx_vertex_nir_clamped_inputs`;
    - flat-shaded, the colours' inputs the same at every vertex, as util_blitter's flat state reads
      none.

    Each tile is drawn as a fan of the rectangle's corners clipped to the tile on the CPU, wound as
    the original, each element's values interpolated there, from user vertex buffers that stand in
    for the bound ones for that draw (the program runs at the new corners, which its affine outputs
    make exact; an application's viewport never takes this route).

    Each tile's draw is charged its tile's pixels toward the loop cap and the job budget. The tiles
    are disjoint, so no pixel blends, tests stencil or counts for an occlusion query twice.

    Vertices that reach no pixel of the mask draw nothing. Any other such draw (the `GALLIUM_HUD`
    overlay) is refused and counted, named `a draw past the wide stage`.

    A tile refused in the replay (its depth drawn at another origin, or no room) is skipped and
    counted alone: the other tiles still draw, so the rectangle is cut at that tile's edge.

    A draw whose stage followed its vertices joins no later draw, and an empty draw moves nothing.

- util_blitter saves and restores the drawable's own framebuffer, not the stage. A blit from a
  drawable over 2048 has no sampler form; the CPU copies it. `GL_FRONT_AND_BACK` binds each of the
  two buffers alone, the first included, so each draws through the stage.
- `gl_FragCoord` stays the window's: the fragment state's `FRAG_X` word is the origin's column
  and its `FRAG_Y` height the drawable's rows less the origin's row
  ([constant kinds](../compiler/fragment.md#constant-kinds)). The polygon stipple reads
  `gl_FragCoord` and takes its row phase from the drawable's height, so it stays window-aligned.

### Load and store

- Before a job whose colour loads (`color_load`), the 2D core copies the drawable's pixels at the
  origin into the stage, unless the stage already holds them. A job after a whole clear loads
  nothing.
- After each job the 2D core copies the stage back to the origin. The copy reads the stage the job
  wrote, so the images' reservations order it after the job; its fence becomes the context's last,
  which a flush hands out.
- The stage holds the drawable's pixels after a store until the stage moves, another operation (a
  map, a blit) reaches the drawable, the context flushes or the framebuffer is bound again; then
  the next colour load copies again.

    Like a tile store, it never keeps pixels across a flush, so a context made current in between
    (Mesa flushes the one it leaves) or the window system's writes are loaded; a frame that begins
    with a whole clear loads nothing.

- A copy refused for capacity before submission is retried once after the context's reclaim.
- A store still refused stays pending, named `wide stage store awaits room`; the frame and the
  context go on. The stage holds the newest pixels: nothing loads over them, a draw that would move
  the stage is skipped and counted, and the next flush, access to the drawable, move or binding of
  another drawable stores them first. A flush hands out the failed fence meanwhile, after the
  context's last job has ended.
- A load or store that failed otherwise, or after submission, stops the context; the render keeps
  the images of an unknown outcome held ([HOLD](../../reference/glossary.md#hold)).
- While another framebuffer is bound (an FBO pass, a smaller drawable), the context keeps the
  drawable, the stage and the depth planes as long as anything else holds the drawable, so its next
  bind keeps its depth and reuses the stage.

    Once the context holds the last reference to the drawable (the window system dropped a resized
    window's buffers), the next binding or flush stores any pending pixels and releases the
    drawable, the stage and the planes; a depth attachment dropped alone takes its planes with it
    (`poulsback_context_wide_trim`).

### Clears

- A clear that fits a stage moves the stage over it, as a draw does.
- A larger clear is planned first: a part depth or stencil clear across the stage is refused and
  counted, and so is any clear while earlier fills or a store still find no room. A refused clear
  leaves the drawable unchanged.

    A masked colour clear never reaches this plan: without the `clear_masked` cap, st draws it as
    its clear quad, replayed per tile; the plan's refusal of a partial colour mask guards a call
    Mesa does not make.

- The stage's part is the frame's clear. Only after it stands do the parts outside the stage go,
  as one 2D job of up to four fills of the clear's colour (ARGB8888, GL's clamp). Fills refused for
  capacity stay pending whole, named `wide clear fill awaits room`, and go with the next store.
  A stage part that is refused drops the plan: nothing is filled.

### Region frames

EGL partial-update damage bounds apply to the stage too: `poulsback_context_damage` reads the
drawable's bounds and moves them into the stage's pixels, so a frame on the stage is a region as
on the window (the stage keeps the loaded pixels outside it, and the store copies them back
unchanged). Bounds outside the stage leave none of its pixels changed.

A frame with a depth attachment is not a region on the stage, and its planes are stored at a
swap: the stage's planes are not a window's ephemeral depth for those rules. It renders the
whole stage, which is correct and costs only the saving.

### Depth

A window's depth attachment over 2048 is metadata without planes (`poulsback_texture_wide_depth`: a
depth-stencil bind alone, within 4064 × 4095). The stage binds a stage-sized plane per origin, up
to four, the oldest replaced.

A whole depth clear and a whole stencil clear (a full stencil writemask) are tracked apart: each
clears the bound plane in its frame and reaches every other plane before its next frame, so a
depth-only clear keeps the stencil the planes hold.

A plane for a new origin starts from the last whole clears' values, or undefined as a window's
depth before its first clear; a whole depth-only clear in its first frame clears its pending
stencil first.

Without memory for the plane of a new origin the draw or clear is refused. The stage, its viewport
and the bound plane then stay as they were, and the next draw there tries again.

Each origin's depth lives in its own plane; there is no drawable-sized depth to load from. Each
plane records the drawable pixels whose depth, and apart from them whose stencil, its draws and part
clears wrote since the last whole clear of that buffer (one rectangle each).

A draw or part clear that tests or writes depth (stencil) over pixels another origin's plane wrote
is refused, named `depth drawn at an overlapping wide stage`: the bound plane does not hold them.

Split-screen views draw, each half at its own origin, as do draws at origins whose pixels do not
meet.

A replaced plane's pixels (more than four origins written since a whole clear) are lost: a use of
them is refused, named `depth drawn at a wide stage origin no longer held`, until the next whole
clear of that buffer.

A binding of the window without its depth (util_blitter's colour blit into it, mid-frame) keeps the
depth, its planes and its last whole clears; they are bound again with the depth. Only a binding of
another depth releases them.

The planes are the context's own, so the depth counts the draws and clears every context makes
through its planes (`poulsback_resource_depth_writes`).

A context holds none of the depth when its last seen count differs at:

- a use;
- its own write (another thread's write came in between);
- a binding without planes for the depth (another context drew or cleared it since, or this one did
  before it bound another depth).

All of it is lost then, every use refused as for a replaced plane, until a whole clear.

A depth nothing drew or cleared binds as undefined, as the window's depth before its first clear.

A binding of another wide image whose stage takes another size or format releases the planes but
keeps the depth: the pixels they drew are lost, a later use of them refused as for a replaced plane.

A CPU map of the wide depth (`glReadPixels` of depth or stencil, and a `glBlitFramebuffer` or
`glCopyPixels` reading them, which take the CPU route) is refused and counted, named
`a map of a wide window's depth`: its values are only in the planes.
