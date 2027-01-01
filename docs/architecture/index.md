# Architecture

Poulsback connects applications to the graphics, video and display engines in Intel GMA 500
and GMA 600. Mesa prepares 3D draws, the X display driver batches 2D operations, and the VA
backend prepares decode jobs. The Linux DRM/KMS driver owns submission, synchronization and
display. The three paths can meet at a shared buffer.

## From a draw to scanout

An application supplies vertices, textures and shader state through Mesa. The Gallium driver uses
the shader compiler to produce USE programs and builds the job buffers for supported draws. The
[screen's admission rules](../internals/mesa/index.md#screen-admission) bound the available API
operations.

The vertex backend runs accepted programs on the GPU. A refused vertex program has its draws
skipped and counted.

The kernel validates each submitted job, schedules it on SGX535, and handles completion for the
client fence. On the eligible resident-microkernel route, tiling completion hands off to raster,
which can wait for an earlier raster pass. The host controls other jobs, including raster-only
submissions that omit tiling.

```mermaid
flowchart TD
    A[GL or GLES application] --> B[Mesa state tracker and Gallium]
    B --> C[USE compiler and draw builder]
    C --> D[DRM submission and SGX scheduler]
    D --> E[Resident microkernel route]
    D --> F[Host control]
    E --> G[SGX tiling when needed, then raster]
    F --> G
    G --> H[Kernel completion and client fence]
    H --> I[Window system or compositor]
    I --> J[KMS framebuffer admission and writer ordering]
    J --> K[Plane update and independent display retirement]
```

On X11, Present can flip an eligible image into scanout or copy it to the front buffer, using the
2D core for supported copies. A compositor may produce a new image before presentation.

For a typed primary framebuffer, KMS orders display against the writer fence. It can show the
buffer after a writer's `-EIO` or after a writer error that arrives once a nonblocking commit has
been accepted. In those cases the image contents can be undefined.

The [graphics guide](../internals/mesa/index.md#frame-path) describes per-draw preparation and Present.
The [microkernel guide](../hardware/microkernel.md#flows) explains the hardware events and host
handoffs. The [display guide](../internals/kernel/display.md#typed-display-lifetime-foundation) describes
the writer checks and when the previous image can be released.

## An X11 fill or copy

The X server passes eligible pixmap operations to EXA. The display driver collects rectangles,
surface descriptions and buffer handles into a typed 2D request. The kernel validates the request
and encodes commands for the blitter. Plain Overs and turned copies take the same path.

Before pushing the job to the scheduler, the kernel installs its fence in the buffer reservations
to order later access. On the successful hardware path, the fence signals after execution
completes. A page flip has its own display lifetime.

```mermaid
flowchart TD
    A[X11 client] --> B[X server and EXA]
    B --> C[Display driver fill or copy batch]
    C --> D[Kernel validates and encodes, then installs the fence]
    D --> E[Scheduler queues the blitter job]
    E --> F[Blitter executes admitted operations]
    F --> G[Kernel completion signals the fence]
```

The [Xorg and XLibre guide](../internals/xorg.md) owns EXA and presentation integration, and says
[why the DDX is not modesetting with glamor](../internals/xorg.md#why-a-dedicated-ddx-with-exa).
The [native 2D guide](../hardware/2d.md#kernel-submission) owns the request and command contract.

## From a compressed picture to a displayed image

The VA backend translates picture and slice parameters into codec commands and render messages.
The kernel validates the buffer objects, messages and commands. For the built-in firmware
it also checks the codec. It repacks the command stream into private storage. MTX firmware
dispatches the decode work and replies to the host. The kernel checks the reply and completion
conditions before signalling the fence.

For X11, an eligible `vaPutSurface` uses DRI3 and the `PBS1` Xv path to show the image on the
overlay. Other `vaPutSurface` images can use a 3D draw. A player can also export the decoded
buffer through PRIME. On Wayland, the compositor can put an eligible dma-buf on a display
plane or compose it into another buffer.

```mermaid
flowchart TD
    A[Player and VA backend] --> B[VA builds render messages and a command buffer]
    B --> C[Kernel validates and repacks]
    C --> D[MTX firmware dispatches and replies]
    D --> E[Kernel checks the reply and signals completion]
    E --> F[Eligible X11 overlay via DRI3 and PBS1 Xv]
    E --> G[X11 3D fallback and Present]
    E --> H[PRIME export and Wayland plane or composition]
    F --> I[Display]
    G --> I
    H --> I
```

The [video guide](../internals/video/va-driver.md#hardware-decode-path) describes the decode and
presentation routes.
The [MTX firmware guide](../hardware/video-firmware.md#flows) follows the decoder's work.
The [playback guide](../using/playback.md) describes how to select a presentation path.

## Memory and address spaces

One DRM device serves rendering and display. The kernel resolves typed buffer handles within the
submitting DRM file. A Poulsback BO shared through PRIME on the same device is mapped into the
importing file's own graphics address space.

MSVDX uses a separate directory with the submitting file's mappings of the BOs a picture lists, in the
GENERAL class or, without a 2D core, also among the images, and private decoder regions. Display reads go through the display GTT. A `SCANOUT` allocation supplies storage
eligible for KMS framebuffer admission, which checks the image separately. Graphics and display
mappings can therefore have distinct owners and release conditions.

See [graphics address spaces](../hardware/memory.md) for the hardware translation paths, [kernel
memory](../internals/kernel/memory.md) for buffer ownership and [resource lifetime](lifetime.md)
for completion, release and HOLD.

## Component boundaries

The [graphics guide](../internals/mesa/index.md#screen-admission) owns API admission and the limits
of the
supported shader and draw profiles. The [desktop guide](../using/desktops.md) identifies the
available display paths and the configurations in which they were exercised. A static
modeset and continuous presentation are separate observations. The
[userspace API](../reference/uapi.md) owns request admission independently of those results.

### Kernel components

| Path | Contract |
| --- | --- |
| `kernel/engine/` | [Per-file contexts, job admission, scheduling and execution](../internals/kernel/execution.md) |
| `kernel/gem/`, `kernel/memory/` | [Buffer objects, PRIME and graphics mappings](../internals/kernel/memory.md) |
| `kernel/gma500/`, `kernel/display/` | [KMS framebuffers, the display GTT and scanout lifetime](../internals/kernel/display.md); [overlay plane](../internals/kernel/overlay.md) |
| `kernel/source/`, `kernel/integration/` | [Source epoch, writer admission, ownership and loss](../internals/kernel/memory.md#physical-source-transaction-boundary) |
| `kernel/cpu/` | [CPU power controls](../hardware/cpu-power.md) |
| `kernel/debug/` | [Error sites, tracepoints and debugfs records](../internals/kernel/diagnostics.md) |
| `kernel/compat/` | [The interfaces that differ between kernel series](../development/building.md#kernel-series) |
| `kernel/engine/mk/` | [Resident SGX microkernel](../hardware/microkernel.md) |
| `kernel/video/` | [MSVDX decode and surface custody](../internals/video/va-driver.md#hardware-decode-path) and [MTX firmware](../hardware/video-firmware.md) |

### How the module relates to gma500

`poulsback.ko` replaces Linux's gma500 driver. Its display side, `kernel/gma500/`, is a fork of
that driver for the chips this one supports, kept as ordinary sources; everything else is the
project's own. No Linux file is patched but, for x86_64, the Kconfig entries of [Tunnel Creek's
companion chip](../development/building.md#kernel-configuration). The [kernel builder](../../tools/build-kernel.py):

1. extracts the Linux source that the [kernel series'](../development/building.md#kernel-series)
   [`sources.lock.json`](../../kernel/linux/6.1/sources.lock.json) locks;
2. replaces its `drivers/gpu/drm/gma500` with every source under `kernel/` (the Linux inputs in
   `kernel/linux/` excepted), the three UAPI headers and the `src/` files listed under
   [Repository layout](#repository-layout), flat, built by [`kernel/Kbuild`](../../kernel/Kbuild)
   and configured by [`kernel/Kconfig`](../../kernel/Kconfig);
3. builds the project's own kernel, with the module as
   `drivers/gpu/drm/gma500/poulsback.ko` ([kernel
   packages](../development/building.md#upstream-linux-kernel-packages)).

The module keeps gma500's directory and `CONFIG_DRM_GMA500`, so one kernel never has both drivers.

The quality gates build the same staged directory as an external module (`make M=`) only to check it
([module gate](../development/tests.md#module-gate)).

The display side starts from Linux's gma500 driver because gma500 already drives the displays of
these chips. That is a practical starting point, not a tie: the GPU engine, the GPU's memory
management and video decode are the project's own code in separate files. GPU and video jobs go
through Poulsback's own interface; mode setting is standard DRM.

The project's own code is written from hardware facts that the project recorded
([sources and exceptions](../re/sources.md#attribution-and-implementation-boundaries)). Others can
check and reuse these facts. The aim is the most complete driver this hardware allows. We are open
to collaboration.

The files of `kernel/gma500/` keep upstream's names, notices and style, so a fix to Linux's gma500
is easy to carry over. The same sources serve every
[kernel series](../development/building.md#kernel-series).

### What differs between the chips

One `struct psb_ops` per chip ([`psb_drv.h`](../../kernel/gma500/psb_drv.h)), chosen by the PCI ID,
holds what the shared display and sleep code needs to know about it: `psb_chip_ops` for Poulsbo,
`oaktrail_chip_ops` for Oak Trail, `tnc_chip_ops` for Tunnel Creek and `cdv_chip_ops` for
[Cedarview](../internals/kernel/display.md#cedarview). Where a value differs it is a field (each
pipe's vblank bit, the frame counter's width, the plane's base register and formats, the overlay's
kind); where a sequence differs it is a function (chip setup, mode set, power, sleep). `IS_MRST` and
`IS_TNC` remain in code that belongs to one chip's output or graphics table. `IS_MRST` holds for
Tunnel Creek too.

The same `psb_ops` name two more records, which code outside the display reads: `gpu`, the SGX core
([GPU cores](gpu-cores.md)), and `msvdx`, how the chip wires up its
[video decoder](../internals/video/va-driver.md#decoder-record).

### Two kinds of framebuffer

One device has two GEM object types:

- gma500's own objects (the console in stolen memory and dumb buffers) keep gma500's code: KMS shows
  them as legacy framebuffers through gma500's display GTT pin (`psb_gem_pin`).
- Poulsback buffer objects live in per-file SGX address spaces. A `SCANOUT` BO is a typed
  framebuffer, shown through a per-pipe owner that maps it into that pipe's own 32 MiB display GTT
  window
  ([typed display lifetime](../internals/kernel/display.md#typed-display-lifetime-foundation)), and
  the overlay maps its images into a window of its own.

The typed path adds what a BO that the GPU renders into needs:

- the show waits for the BO's writer fences;
- a replaced image is unmapped only after it retires;
- an image whose last fetch is unknown stays held;
- every store is admitted by the source epoch.

Two KMS limits follow:

- One typed framebuffer cannot be shown on two CRTCs at once (`-EXDEV`; the X driver gives each pipe
  its own framebuffer id).
- A page flip between a typed framebuffer and the console's of the same format runs as a blocking
  switch. A change between a typed framebuffer and any other legacy one is refused (`EOPNOTSUPP`)
  while the pipe's owner has a console, a flip and a `SetCrtc` alike: the console's framebuffer has
  to come back first ([page flips](../internals/kernel/display.md#page-flips)).

## Repository layout

| Path | Contents |
| --- | --- |
| `kernel/` | DRM/KMS components and Linux integration ([kernel components](#kernel-components)) |
| `kernel/linux/` | The Linux inputs of each [kernel series](../development/building.md#kernel-series): source lock, the kernel configuration and the x86_64 Kconfig patch |
| `include/uapi/poulsback/` | Versioned kernel and userspace interfaces |
| `src/compiler/`, `src/raster/` | Shader lowering, instruction codecs, geometry and packet construction |
| `src/gallium/` | Mesa source overlay, Mesa patches (`src/gallium/mesa/patches/`), dependency lock and driver fixtures |
| `src/xorg/` | Xorg and XLibre display driver |
| `src/video/`, `src/va/` | Video command builders and VA frontend |
| `packaging/` | Package recipes, per-distribution targets, application patches and release locks ([building](../development/building.md)) |
| `benchmark/` | Standalone benchmark programs and their tools ([benchmark tools](../../benchmark/README.md)) |
| `tests/` | [Tests and fixtures](../development/tests.md) |
| `tools/` | [Build, source and verification tools](../development/tools.md) |
| `docs/`, `docs/re/` | Component documentation, evidence methods and provenance |
| `assets/`, `LICENSES/`, `.github/` | Logo, licence texts, CI workflows |

The kernel module also compiles some `src/` files. `sgx535_engine121` and
`sgx535_use_code_bank` are shared with the Mesa driver, `msvdx_proto` with the VA driver. The
sources `sgx535_2d_encoder.c`, `sgx535_spm.c`, `sgx545_engine.c`, `sgx545_spm.c`,
`msvdx_s3.c` and
`msvdx_validate.c` are kernel-only in the product, compiled in userspace only by their host tests,
but some headers are shared: Mesa includes `sgx535_zls.h` (and through it `sgx535_spm.h`), and the
VA driver includes `msvdx_cmd.h` and `msvdx_validate.h`.
`project_sources` in [build-kernel.py](../../tools/build-kernel.py) owns the list. Source
basenames must be unique across the module's inputs: the staging directory is flat.

## GPU hardware contracts

The [hardware claim register](../re/register.md) points to the hardware owners for address units,
USE/PDS linkage, translation, cache and engine events. The
[evidence guide](../re/methods.md) describes how source contracts, observations and unresolved
hardware behavior are recorded.

## Interface boundaries

The kernel accepts typed inputs and resolves handles in the caller's DRM file. The
[buffer interface](../internals/kernel/memory.md#buffer-object-prime-and-cpu-access) explains how
CPU access
uses the buffer's mapping attributes. The [lifetime guide](lifetime.md) explains
why possible publication preserves ownership until the relevant release condition. Diagnostic
observations leave device work and its ownership alone. Builds and host checks run without
GPU submission or changes to the boot configuration.

## Result scopes

Identify the source, build, device or profile, and scope of every result.

| Scope | What it checks |
| --- | --- |
| BUILD | The selected sources/dependencies compiled for the recorded ABI. Tests, kernel runtime and device execution each require their own evidence. |
| CPU | Executed encoding, validation, models or userspace fixtures. Physical GPU execution requires device evidence. |
| KERNEL RUNTIME TESTED | Executed code in an identified Linux kernel/runtime, separate from CPU models, compile-only Kbuild and physical GPU work. |
| HARDWARE | A recorded operation on the identified device. State separately which outputs, visibility and lifetime conditions were checked. |
| PRESENTATION | Displayed frames, timing and display release through the identified path. |
| API-CONFORMANCE | The enumerated mandatory behavior of a pinned API and test selection. |

Saved captures qualify only their recorded configuration and checked conditions.
A HARDWARE result can establish image correctness while resources remain in HOLD. Record
retirement separately. Measure performance independently of image correctness and API success.

## Terms

See the [glossary](../reference/glossary.md) for shared terminology and
[resource lifetime](lifetime.md#completion-loss-and-reuse) for the transitions from
publication to retirement or HOLD.
