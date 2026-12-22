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
and encodes commands for the blitter.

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

MSVDX uses a separate directory with the submitting file's GENERAL mappings and private decoder
regions. Display reads go through the display GTT. A `SCANOUT` allocation supplies storage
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
| `kernel/display/` | [KMS framebuffers, the display GTT and scanout lifetime](../internals/kernel/display.md); [overlay plane](../internals/kernel/overlay.md) |
| `kernel/source/`, `kernel/integration/` | [Source epoch, writer admission, ownership and loss](../internals/kernel/memory.md#physical-source-transaction-boundary) |
| `kernel/debug/` | [Error sites, tracepoints and debugfs records](../internals/kernel/diagnostics.md) |
| `kernel/engine/mk/` | [Resident SGX microkernel](../hardware/microkernel.md) |
| `kernel/video/` | [MSVDX decode and surface custody](../internals/video/va-driver.md#hardware-decode-path) and [MTX firmware](../hardware/video-firmware.md) |

### How the module relates to gma500

`poulsback.ko` is Linux's gma500 driver, patched and renamed, with the project's
kernel components added to it. The [kernel builder](../../tools/build-kernel.py):

1. takes `drivers/gpu/drm/gma500` from the locked Linux 6.1.193 source;
2. applies [`gma500.patch`](../../kernel/linux/6.1.193/gma500.patch) with no fuzz or offset;
3. adds every source under `kernel/` (the Linux inputs in `kernel/linux/` excepted), plus the three
   UAPI headers, the release header and the `src/` files listed under [Repository
   layout](#repository-layout);
4. builds the result inside the project's own kernel as
   `drivers/gpu/drm/gma500/poulsback.ko` ([kernel
   packages](../development/building.md#upstream-linux-kernel-packages)).

The project components are separate objects linked beside the patched gma500 files; integration code
that needs file-local gma500 state is an `.inc` file included by the gma500 file that owns that
state.

The quality gates build the same staged directory as an external module (`make M=`) only to check it
([module gate](../development/tests.md#module-gate)).

The module starts from Linux's gma500 driver because gma500 already drives the display side of
these chips. That is a practical starting point, not a tie: the GPU engine, the GPU's memory
management and video decode are the project's own code in separate files. GPU and video jobs go
through Poulsback's own interface; mode setting is standard DRM.

The project's own code is written from hardware facts that the project recorded; to our knowledge no
vendor driver code is copied
([sources and exceptions](../re/sources.md#attribution-and-implementation-boundaries)). Others can
check and reuse these facts. The aim is the most complete driver this hardware allows. We are open
to collaboration.

The patch touches these files:

| gma500 file | Lines (+ added, − removed) | Project headers it includes |
| --- | --- | --- |
| `Kconfig` | +6 −4 | gma500 code only |
| `Makefile` | +4 −12 | gma500 code only |
| `backlight.c` | +224 −10 | gma500 code only |
| `framebuffer.c` | +101 −20 | `poulsback_bo.h`, `poulsback_display.h`, `poulsback_framebuffer.h`, `poulsback_overlay.h` |
| `framebuffer.h` | +2 −0 | gma500 code only |
| `gem.c` | +221 −85 | `sgx535_source_epoch.h`, `poulsback_bo.h`, `poulsback_display.h`, `poulsback_gem_hold.inc` |
| `gem.h` | +9 −1 | gma500 code only |
| `gma_display.c` | +392 −202 | `poulsback_bo.h`, `poulsback_framebuffer.h`, `poulsback_display_psb_source.h` |
| `gma_display.h` | +44 −5 | gma500 code only |
| `gtt.c` | +40 −46 | gma500 code only |
| `gtt.h` | +0 −1 | gma500 code only |
| `intel_gmbus.c` | +29 −1 | gma500 code only |
| `intel_i2c.c` | +16 −0 | gma500 code only |
| `mmu.c` | +12 −511 | `sgx535_source_epoch.h`, `poulsback_foreign_mmu.inc` |
| `mmu.h` | +0 −19 | gma500 code only |
| `oaktrail_crtc.c` | +96 −91 | `poulsback_hdmi.h` |
| `oaktrail_device.c` | +456 −137 | `poulsback_errsite.h`, `poulsback_hdmi.h`, `poulsback_teardown.h` |
| `oaktrail_lvds.c` | +40 −16 | gma500 code only |
| `opregion.c` | +93 −24 | gma500 code only |
| `opregion.h` | +20 −0 | gma500 code only |
| `power.c` | +1176 −117 | `poulsback_errsite.h`, `poulsback_engine.h`, `poulsback_video.h`, `poulsback_hdmi.h`, `sgx535_source_epoch.h`, `poulsback_display_psb_source.h` |
| `power.h` | +17 −2 | gma500 code only |
| `psb_device.c` | +113 −12 | `poulsback_display_psb_source.h`, `poulsback_errsite.h`, `poulsback_teardown.h` |
| `psb_drv.c` | +531 −105 | `sgx535_source_epoch.h`, `sgx535_debug.h`, `poulsback_hdmi.h`, `poulsback_metrics.h`, `poulsback_cpu_power_control.h`, `poulsback_colour.h`, `poulsback_bo.h`, `poulsback_bo_uapi.h`, `poulsback_engine.h`, `poulsback_file.h`, `poulsback_overlay.h`, `poulsback_vm_layout.h`, `poulsback_exec_uapi.h`, `poulsback_video.h`, `poulsback_video_uapi.h`, `poulsback_display_psb_source.h` |
| `psb_drv.h` | +118 −13 | `poulsback_display_psb_source.h` |
| `psb_intel_display.c` | +1272 −87 | `poulsback_bo.h`, `poulsback_errsite.h`, `poulsback_framebuffer.h`, `poulsback_display_psb_source.h`, `poulsback_hdmi.h`, `poulsback_overlay.h` |
| `psb_intel_drv.h` | +44 −6 | gma500 code only |
| `psb_intel_lvds.c` | +308 −117 | `poulsback_errsite.h` |
| `psb_intel_reg.h` | +22 −22 | gma500 code only |
| `psb_intel_sdvo.c` | +152 −99 | gma500 code only |
| `psb_irq.c` | +290 −92 | `poulsback_display_psb_source.h`, `poulsback_display_vblank.h`, `poulsback_errsite.h`, `poulsback_video.h`, `sgx535_engine_irq.h` |
| `psb_irq.h` | +11 −2 | gma500 code only |
| `psb_lid.c` | +52 −54 | gma500 code only |
| `psb_reg.h` | +1 −0 | gma500 code only |

To change the patch:

1. Extract `drivers/gpu/drm/gma500` from the locked Linux archive into a scratch Git repository and
   commit it.
2. Apply `gma500.patch` with `patch -p1`.
3. Make the change.
4. Write the result back as `git diff` of the whole directory against that first commit (paths
   `a/FILE` and `b/FILE`), keeping the patch's two SPDX comment lines at the top.

`make check` then applies it with no fuzz or offset in the module gate.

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
- A page flip between a legacy and a typed framebuffer is refused (`EOPNOTSUPP`; it goes through
  `SetCrtc`).

## Repository layout

| Path | Contents |
| --- | --- |
| `kernel/` | DRM/KMS components and Linux integration ([kernel components](#kernel-components)) |
| `kernel/linux/6.1.193/` | The Linux inputs: source lock and signing key, `gma500.patch`, the kernel configuration |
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
sources `sgx535_2d_encoder.c`, `sgx535_spm.c`, `msvdx_firmware.c`, `msvdx_s3.c` and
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
