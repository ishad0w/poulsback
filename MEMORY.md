# Working memory

This file records what the driver is and is not, and the decisions that shape
it. It is kept current with the code and written to be read by anyone joining the
project. Rules for changing the code are in [AGENTS](AGENTS.md), and
[MAP](MAP.md) names the page that owns each component.

It describes the current state; history is Git, and experiment records stay outside the
repository.

## Working boundary

What the driver does today, and where each limit is explained.

### One GPU path

- The [GPU engine](docs/internals/kernel/engine.md#p3-engine) is the only GPU path:
  GEM BOs in per-file SGX address spaces, `CONTEXT_CREATE`, `SUBMIT` for TA/3D
  and `SUBMIT_2D` for the 2D core.
- X's plain Overs and turned copies run on the 2D core
  ([Overs](docs/hardware/2d.md#measured-overs),
  [turned copies](docs/hardware/2d.md#measured-turned-copies)).
- [Support limits](docs/using/limits.md) route current capabilities to their owners.
  [Result scopes](docs/architecture/index.md#result-scopes) define what a test qualifies.

### Shaders and draws

- Accepted vertex shaders run on the USSE. A shader the backend refuses has its
  draws skipped, named and counted. No CPU vertex fallback exists; that route is
  owed only beyond a cited hardware limit.
- The fragment backend wires per-draw depth/stencil/offset, blend, colour masks,
  logic operations, alpha/discard and depth feedback into GPU draws. The source
  also connects bounded 2D sampling, scissor objects and target preservation;
  full texture/FBO and API qualification remain open.
- [Regular frame slots](docs/internals/mesa/frames.md#vertex-stream-sizing) adapt their
  vertex streams to recent demand. A stream with live addresses never moves.
- [Private samplers](docs/internals/mesa/resources.md#write-combined-texture-memory)
  can share write-combined storage as the job nears its BO limit. Each view
  retains its own slot and frame hold.
- [Graphics](docs/internals/mesa/index.md) owns exact integration limits;
  [Compiler](docs/internals/compiler/index.md) owns shader limits. Source
  integration and device qualification have separate evidence scopes.

### Presentation

- Presentation uses our Xorg DDX: fullscreen SCANOUT buffers flip, while
  windowed and covered-fullscreen frames use 2D copies.
- Wayland and Xwayland use the shared Gallium screen
  ([Wayland integration](docs/internals/mesa/wayland.md)).
- BO/fence and display ownership are defined in
  [Memory](docs/internals/kernel/memory.md) and
  [Display](docs/internals/kernel/display.md).

### Losing the engine

- After a job timeout, a BIF fault or an out of memory it cannot split, the driver resets the
  SGX core and goes on ([SGX recovery](docs/architecture/lifetime.md#sgx-recovery)). Address
  spaces of jobs that may have reached the GPU stay held until reboot.
- Any other unknown GPU outcome, or a failed recovery, loses the engine for the boot. Lost
  fences signal an error while GPU-reachable BOs, scene storage and address spaces stay held.
  No retry, reset or release follows.
- Module unload, suspend and the idle power-down run the engine teardown
  ([execution](docs/internals/kernel/execution.md)); system sleep is admitted on
  Poulsbo, never on Tunnel Creek or Cedar Trail, and on every Oak Trail board that passes the check
  at load, of which only the Q550/C is qualified ([accepted
  machines](docs/internals/kernel/execution.md#accepted-machines-and-states)). Unload/reload memory
  bounds remain unqualified. A lost engine stays pinned and cannot use the unload or idle power-down
  route.

### Which hardware a result covers

- [Devices](docs/devices/index.md) identifies the machines used for the documented hardware
  observations and owns their model-specific profiles, boot quirks and latest measured baselines
  ([device metrics](docs/development/device-metrics.md)). Update the affected device page in the
  same commit when a change or verified run alters its support status, quirks or measured numbers.
- Results apply to the configuration measured. A Poulsbo result does not
  establish Oak Trail behaviour.

## Decisions

| Decision | Owner |
| --- | --- |
| One DRM/KMS and Gallium stack. Normal presentation flips or copies BOs; readback is diagnostic. Full API conformance requires its complete selection. | [Architecture](docs/architecture/index.md) |
| X Render goes through EXA Composite on the raster backend shared with Mesa; the supported DDX does not use glamor, and a glamor test must meet the [startup requirements](docs/internals/mesa/index.md#real-glamor-startup-requirements). | [X rendering](docs/internals/mesa/x-rendering.md) |
| OpenGL 3.0 and Vulkan are outside this driver; OpenGL 3.0 may come [later](docs/architecture/gpu-cores.md#what-sgx545-still-lacks). | [Support limits](docs/using/limits.md#hardware-and-api-scope) |
| SGX535 and SGX545 share one engine, compiler and raster library; a profile holds the differences, and code asks it, not which core it runs on. Both have a render node; what works on SGX545 is in [Cedar Trail's limits](docs/using/limits.md#cedar-trail). | [GPU cores](docs/architecture/gpu-cores.md) |
| Packages never change the default boot entry or a user's configuration. Where a choice is the user's, a notice says what to choose: a stock kernel running, or system sleep refused. Environment variables other applications need go through `poulsback-env` sets, each with a documented off switch in `/etc/poulsback`, which packages never write. | [Install](docs/using/install.md#boot-and-check-the-stack), [session environment](docs/using/environment.md) |
| The module replaces Linux's gma500 and patches no Linux file but, for x86_64, a few Kconfig entries: `kernel/gma500/` is the project's fork of its display side, with upstream's file names and style so that fixes carry over. | [The module and gma500](docs/architecture/index.md#how-the-module-relates-to-gma500) |
| One set of kernel sources serves every supported Linux series and uses the newest one's interfaces; two compat headers give them to the older series. Only 6.1 is packaged and has the full device tests. | [Kernel series](docs/development/building.md#kernel-series) |
| Standard builds, `make check` and `make test` use repository files and declared, pinned inputs. These commands grant no device action. | [Building](docs/development/building.md) |
| Every test that `make check` and `make test` run needs only a host, without the target hardware. Implementation, host checks, device execution, presentation and API results have separate scopes. | [Tests](docs/development/tests.md) |
| Hardware questions are resolved through matched source contracts. The register owns shared hardware facts; component guides own interfaces. Source versions, hashes and address units belong with the contract; experiment chronology stays out of product documentation. | [RE sources](docs/re/sources.md), [hardware register](docs/re/register.md) |
