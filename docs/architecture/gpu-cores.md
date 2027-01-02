# GPU cores

The module drives two PowerVR SGX cores:

| Core | Revisions | Graphics | What works |
| --- | --- | --- | --- |
| SGX535 | 1.2.1 | GMA 500, GMA 600 and Tunnel Creek | Display, 3D, 2D and video |
| SGX545 | 1.0.13 | GMA 3600 and GMA 3650 (Cedar Trail) | Display, 3D and video, within [these limits](../using/limits.md#cedar-trail); it has no 2D core |

Both are single cores of one register architecture. The parameter management, tiling, raster, USE,
PDS, event and BIF registers sit at the same offsets, and the address translation has the same
tables, page bits and 16 directories. What differs is data, so the module has one engine and a
profile holds the differences. The engine drives both cores.

SGX545 is not a master with slaves: that arrangement belongs to the multi-core SGX543, SGX544 and
SGX554. It has four USE pipes and two PDS pipes where SGX535 has two and one.

## The core profile

`struct poulsback_gpu` ([poulsback_gpu.h](../../kernel/engine/poulsback_gpu.h)) describes one core;
[poulsback_gpu.c](../../kernel/engine/poulsback_gpu.c) holds both profiles.
Each chip's `psb_ops` names its profile by PCI ID, and the probe then checks the core's own identity
words against it before it takes the display over. A mismatch, of the revision too, leaves the device
unbound.

| Field | SGX535 | SGX545 |
| --- | --- | --- |
| `CORE_ID`, `CORE_REVISION` offsets | `0x010`, `0x014` | `0x01C`, `0x020` |
| `CORE_ID` | `0x01130000` | `0x01150000` |
| Clocks at power-on | `CLKGATECTL` `0x00111111` | `CLKGATECTL2` (`0x004`) `0x00AAAAAA`, then `CLKGATECTL` `0xA6AA` |
| Clocks at a power-down | `CLKGATECTL` 0 | `CLKGATECTL` 0, then `CLKGATECTL2` 0 |
| `CLKGATESTATUS`, which a [recovery records](../internals/kernel/diagnostics.md#the-recovery-lines) | `0x004` | `0x008` |
| `SOFT_RESET`, every unit | `0x7F` | `0x3F`; no 2D bit, so the units after the BIF sit one bit lower |
| Shader code | The high word decides | A list of its own, both words and the branch targets: [checked code](../internals/kernel/memory.md#checked-code) |
| BIF fault event | `EVENT_STATUS2` bit 4 | None: only `BIF_INT_STAT` shows it, where a job's timer looks every 100 ms and [every loss, too](../internals/kernel/execution.md#a-core-without-a-fault-event) |
| `BIF_INT_STAT` | Requesters 13:0, no valid page 14 | Requesters 15:0, kind 18:16, bit 19 stands at rest |
| `EVENT_STATUS2` bits a program waits for | 3:0, the free lists' loads | Those and 12, the TA's state clear |
| `EVENT_STATUS2` bits the start-up leaves | None | 10, acknowledged once after the free lists' loads |
| BIF pause before the reset | Yes ([HW-BOOT-005](../re/register.md)) | No |
| Requesters that skip the page tables | `BIF_CTRL` stays as the reset leaves it | `BIF_CTRL` bits 15:8, which the driver clears at every reset; that of a core at rest left them clear |
| 2D core | Yes; its registers are read and its request base is checked | No; nothing lies at the offsets, and they are never read |
| Host events of an engine without a microkernel | `0x1A04300F` | `0x0204300F` |
| Code window *w* | Vertex bank 3 + 2*w*, pixel bank 4 + 2*w*, six windows; banks 0 to 2 unused | Vertex bank 10 + *w*, pixel bank *w*, four windows; banks 4 to 9, 14 and 15 unused. A file's CODE buffers lie in the windows that have a bank |
| Images, the 2D class | `0xD0001000`–`0xDFFFEFFF`, what the 2D core reaches | `0xF0000000`–`0xFFFFEFFF`, what the texture unit may sample, with the depth class in it; no scratch page |
| [Registers a job sets](../internals/kernel/engine.md#registers) | 7 for the TA, 26 for the raster | 5 and 18, and one more that it may set: the order of a raster-only job's tiles |
| Depth and stencil planes | Depth of 16, 24 or 32 bits, the stencil beside it or apart | [32 bits of depth, 8 of stencil apart](../internals/kernel/engine.md#depth-word-of-the-sgx545) |
| Scene memory, TA and raster programs | [`sgx_engine`](../hardware/3d.md#engine-plans) | [`sgx545_engine`](../hardware/3d.md#the-sgx545s-plans) |
| Start-up words | The 17 actions of `sgx535_engine_bootstrap` | The 40 writes of `sgx545_engine_start_up` |
| USE pipes | Two: task slots `0xAA4`, `0xAA8`, pixel tasks `0xB08`, `0xB14` | Four: task slots `0xAA4`, `0xAA8`, `0xB80`, `0xB84`, pixel tasks `0xB0C`, `0xB18`, `0xB88`, `0xB94` |
| Tiles | 16 × 16 pixels | 32 × 16 pixels |
| Tiles of a raster-only job | A region table of the driver's | A box of tiles, `ISP_RENDER` 3, with two more bits for the order of the tiles if the job names them, and the last tile in `0x410`; no table |
| Table of free parameter pages before a load | Zeros: the core takes the following page | Each page's two neighbours, `0xFFFF` at the ends |
| Loads of the two free lists | Waited for together, then `0x6A8` ← 1 and its event | Each waits for its own event; no `0x6A8` |
| Before a raster with no TA beside it | A reset pulse of the ISP and TSP | Nothing |
| End of a raster | Its events | Its events, then `CLKGATESTATUS` (`0x008`) bit 0 clear, awaited for 100 µs at most |
| At rest, before the [power goes off](../internals/kernel/engine.md#teardown) | The events, the 2D core, the BIF and the task slots | Those (no 2D core), and no clock in `CLKGATESTATUS` but the DPM's (bit 5) |
| 3D jobs in the engine at once | 27 | One: a context's scenes share the TA's three state pages |
| DPM contexts | Two in turn | The first; a partial render draws from the second |
| Resident microkernel | Ours, with the `mk` parameter | [An image of its own](../hardware/microkernel.md#the-sgx545s-image) without 2D jobs and the job chain, with the same parameter |
| A scene that runs out of parameter memory | [The reserve or partial renders](../internals/kernel/engine.md#out-of-memory-and-partial-renders), the limit raised page by page first | Partial renders, [the limit raised once after one that did not help](../internals/kernel/engine.md#the-limit-on-sgx545); a TA whose vertex unit alone asks for a page runs out of its global list first. A scene that cannot be split is lost at once: the core is reset, and every client with a job on it or waiting in the engine [loses that job](lifetime.md#sgx-recovery), too |
| Pages held back from a TA at its start | 477 of 8192 | 4 of 8192 |
| Registers the engine leaves alone | None | The 2D core's, and two status words of the ISP (`0x4E0`, `0x4E4`): debugfs and dmesg show 0 for them |
| Registers the [hang dump](../internals/kernel/diagnostics.md#the-sgx545s-registers) adds | None | 20: the USE pipes' tasks and both passes' progress |

A Fujitsu STYLISTIC Q552 has confirmed, at the module's probe, SGX545's identity, the clocks, the reset
of every unit without a BIF pause and the cleared `BIF_CTRL` bits. It has also
confirmed the engine's rows, on an i686 and on an x86_64 kernel: the code window, the free lists'
links and loads, also a second client's without a reset (each list made anew; one loaded as its client
left it has not run there), the start-up words, what all four pipes and the events show while the core
rests, the interrupts of a TA's and of a raster's end, the last tile in memory by then as far as the
processor can see, the raster without a reset pulse and the pages it gives back, the tiles of a
raster-only job, a fault that shows in `BIF_INT_STAT` alone, the recovery from such a fault and from a
TA or a raster that stops, and the words of a job and of the programs for scenes of up to 2048 × 2048
pixels and 21,845 triangles. Scenes that ran out of parameter memory were split by partial renders and
came out right: over a picture that the background loads, with a depth and a stencil plane, in 33 parts
from 64 pages of parameter memory and in 225 from 16. The limit was raised only by force. The driver
makes no scene over 2048 pixels wide or high; one of more triangles is not confirmed. The
clearing of `BIF_CTRL` bits 15:8 changed nothing there: the register reads 0 after the reset. The
profile names the microkernel's image with its event masks and its event program's words.

Userspace asks the same profile through [`GPU_INFO`](../reference/uapi.md#gpu_info): the identity, the
2D core and the engine. A limit joins its answer when a client reads it.

Rules for the profile:

- Code asks the profile for a value. A test of which core it runs on, outside
  `poulsback_sgx.c`, is a defect.
- A field exists only while code reads it. A step both cores share stays a literal in the code
  that does it.
- A step that one core lacks is skipped through its field, never written with a neutral value: the
  offset can be another register there (`0x008` is `CLKGATECTLOVR` on SGX535 and `CLKGATESTATUS` on
  SGX545).
- What belongs to the chip and not to the core stays in `psb_ops`: the power island, the display
  and the SGX's offset in BAR 0.

## The frame's core

In userspace the frame writer has a record of its own for the core, `struct sgx_frame_core`
([sgx_frame_core.h](../../src/raster/sgx_frame_core.h)):

- The same word with another number or a few other bits is a field.
- Another layout of the word is a function of its own, which takes the same request.
- A program with the same layout and other numbers has one builder, which takes the core and reads its
  numbers from a table by core: `sgx_pds_target` for the PDS programs of the vertex side.
- Code outside the two files that fill the record asks it and not which core it is; the ISP words and
  the X driver's overlay limit are the exceptions.
- A field comes with its first use.
- What a core cannot draw yet is refused by the function that would write it, before SUBMIT.
- The record's `lacks` says it for Mesa, which must know before a frame has begun: a small twiddled
  level is drawn through a copy, and a draw without another way is skipped and counted
  [by name](../internals/mesa/draw-state.md#a-draw-the-frame-writer-refuses). The context goes on.
  Words for one of these come with the removal of its bit.

The record answers for a whole frame: its lasting state, both kinds of draws, the end of a tile, the
background and the registers. On SGX545 it refuses [these parts](../hardware/3d.md#frames-of-the-sgx545).

A name with `sgx_` serves both cores, one with `sgx535_` or `sgx545_` that core alone. The
raster files of one core lie in `src/raster/sgx535` and `src/raster/sgx545`. In the kernel the
driver's own names begin with `poulsback_`, as `sgx_` means another thing in Linux. The gate
[`core-names`](../development/tests.md#quality-gates) counts what shared code still names of one
core: a count only falls, and a new difference becomes a field of the record.

### How a program gets its core

`poulsback_gpu_caps` asks the kernel for the core. Mesa's screen, the X driver and every engine call it
once, and VA takes the engine's answer. None draws on a core that `poulsback_gpu_caps` does not know, so
none is drawn on as an SGX535. Mesa and the X driver draw on both cores that it knows.

From there the core is a value that goes along. The context has the screen's, and Render's programs
have the X driver's. A fragment or a vertex program is made for a core and keeps it through its
variants, and the ISP and iterate words of a draw are those of its program's core. A build with `POULSBACK_SELFCHECK` compares the core of
both programs with the frame writer's in every preparation; a normal build does not.

## Where the cores meet the driver

The table says what the cores share and what SGX545 has of its own. The module has its part of that: the
profile's values (events, code windows, the free lists, the raster's start and end, the number of 3D
jobs), the register programs of a scene, the table of a job's registers and the [instructions a shader
may use](../internals/kernel/memory.md#checked-code). In userspace the shader compiler and the raster
state have those parts, and there are the paths [without a 2D core](#without-a-2d-core), which an SGX535
can take, too.

| Component | Shared | Separate |
| --- | --- | --- |
| Reset, clocks, identity, idle events (`poulsback_sgx.c`) | The sequence | Values in the profile |
| Buffer objects, address spaces, page tables | All of it; every GPU page lies below 4 GiB on both | The [range of images and depth buffers](../internals/kernel/memory.md#fixed-layout). On SGX545 every sampled surface should lie there: the texture unit may lose bits of an address, and one whose upper bits are ones is the least exposed. [Reads on two tablets](../internals/kernel/memory.md#fixed-layout) were right inside the range and outside it. Decoded pictures lie there too, and buffers of the general class that a client imports lie elsewhere. The kernel refuses no job that samples them; the X driver [leaves such a pixmap to fb](../internals/xorg.md#without-a-2d-core) |
| Scheduling, fences, HOLD, recovery | All of it | The number of overlapped jobs |
| Register programs for a scene | Order and registers | Cache-done masks, tile width (32x16 against 16x16), screen packing, bootstrap words |
| Job admission | The ioctl and its table walk | The register table, the depth and stencil control layout, the [instructions a shader may use](../internals/kernel/memory.md#checked-code) |
| 2D | None | SGX535 only; its users have [other paths](#without-a-2d-core) |
| Resident microkernel | The sources, the ring and its protocol | The image, its event masks and its event program's words |
| Shader compiler | Front end, both intermediate forms, register allocation, most encodings | A target record: instruction forms, pipes, PDS output words |
| Raster state in `src/raster` | The frame description; a texture's levels, faces and planes and the type that carries its words | Texture layout and words, target, pixel-event, iterator, TA stream and MTE words. The pass types in an object's first depth word are the same on both, 3 for the draw mask included; an SGX545 has one more, 7, which sets the polygon offset. The kernel reads no such word: it lies in a buffer of the client's |
| Video | The MSVDX core and the MTX firmware | Registers, strides, clocks and the power island, by chip: the [decoder record](../internals/video/va-driver.md#decoder-record). Without a 2D core a job may also list [BOs in the images' range](../internals/video/va-driver.md#submission-and-validation) |

## Without a 2D core

The `twod` field of the profile decides for the whole stack: `SUBMIT_2D` answers `-EOPNOTSUPP` before it
reads the request, and `GPU_INFO` leaves out `CAP_2D`. Each user of the 2D core then has the path below, or
refuses the work by name. None is a second copy engine.

| User of the 2D core | Without one |
| --- | --- |
| Mesa: an unscaled blit | util_blitter's draw, a [raster-only job](../internals/mesa/frames.md#raster-only-utility-frames) where it covers its target; the CPU's copy where no draw reaches or where it is refused |
| Mesa: a large read of a write-combined image | [Read directly](../internals/mesa/index.md#staged-reads-of-write-combined-images), which is correct and slow |
| Mesa: rendering into a slice of a volume | On an SGX535 built without it the raw jobs [write the volume in place](../internals/mesa/resources.md#rendering-into-volume-slices); an SGX545 [skips the draw](../using/limits.md#what-opengl-skips-on-cedar-trail) |
| Mesa: a window over 2048 pixels | No path for draws and clears: [refused and counted](../using/limits.md). The CPU copies an unscaled blit to or from it |
| X: copies | The 3D core, by [the DDX's Render engine](../internals/xorg.md#without-a-2d-core): one rectangle as a job without a draw, several as textured rectangles, a scroll over its own pixels as one job on an SGX545 and as two through a stage on an SGX535; the CPU for small ones of idle pixmaps |
| X: plain Overs | The 3D core's composite, as for every other operator |
| X: fills that read nothing of the target | A solid rectangle of the 3D core where the CPU would wait for the pixmap, else the CPU |
| X: large `GetImage` of write-combined pixmaps | Staged as with a 2D core, by a 3D job |
| X: other raster operations, turned copies, pixmaps over 2048 | fb on the CPU |
| VA: staged reads, skipped VC-1 pictures | The [CPU routes](../internals/mesa/index.md#va-api), from the start |

SGX535 has the core and takes none of these. To run them on an SGX535 board, build the module with
`.twod = false` in `poulsback_sgx535` (`kernel/engine/poulsback_gpu.c`); nothing else needs a change.
Every client follows the profile. The reset then leaves the 2D core's request base unwritten, and the
engine's start does not check it. The host's idle events keep the 2D core's bit, and nothing raises it.

## 64-bit kernels

The Cedar Trail processors run x86_64 as well as i686, and some firmware offers only i686. The
module builds for both. Ioctl structures have the same size and layout in both, and
`drm_compat_ioctl` lets a 32-bit client run on a 64-bit kernel. The packages for
[Debian 12 amd64](../development/building.md#debian-12-amd64) have run on a Cedar Trail board, with Xorg.

A page the SGX reads carries `__GFP_DMA32`, because page-table entries hold 32-bit addresses. On
i686 the kernel's direct mapping ends below 4 GiB and would hide a missing flag.

## What SGX545 still lacks

An SGX545's frames [refuse](../hardware/3d.md#frames-of-the-sgx545) some work that OpenGL 2.1 allows, as
rendering into a slice of a 3D texture: Mesa skips such a draw and names it
([the list for users](../using/limits.md#what-opengl-skips-on-cedar-trail)). `src/raster` has no words
for it yet. A scene that needs the raised limit of parameter memory by itself has not run on a board.

OpenGL 3.0 comes after these. Its largest part serves both cores: typed integers in the compiler's
two intermediate forms. Several colour buffers take one raster pass each.
