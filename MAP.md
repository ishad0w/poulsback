# Documentation owners

The [agent guide](AGENTS.md) defines the working rules. [Memory](MEMORY.md)
records durable decisions. Find the row for the source or subject you are changing: the page it names
owns that contract, and you update it in the same commit.

## Using the driver

| Source or subject | Owner |
| --- | --- |
| Installation and packages | [Installation](docs/using/install.md), [desktop sessions](docs/using/desktops.md) |
| Video playback and user-facing limits | [Playback](docs/using/playback.md), [support limits](docs/using/limits.md) |
| Session environment variables (`poulsback-env`, packaging/files/env) | [Session environment](docs/using/environment.md) |
| Symptom-led troubleshooting and trace capture | [Troubleshooting](docs/using/troubleshooting.md), [diagnostics](docs/development/diagnostics.md) |
| Per-device profiles, quirks, metrics and contributor template | [Devices](docs/devices/index.md), [device metrics](docs/development/device-metrics.md), [adding a device](docs/development/adding-a-device.md) |

## Architecture

| Source or subject | Owner |
| --- | --- |
| Stack and component paths | [Documentation home](docs/index.md), [architecture](docs/architecture/index.md) |
| Ownership across admission, completion and release | [Resource lifetime](docs/architecture/lifetime.md) |
| What differs between SGX535 and SGX545 | [GPU cores](docs/architecture/gpu-cores.md) |

## Kernel module

| Source or subject | Owner |
| --- | --- |
| Engine scheduling, jobs and `kernel/engine/`, system sleep (`kernel/integration/poulsback_sleep.c`) | [GPU engine](docs/internals/kernel/engine.md), [execution, sleep, loss and UAPI](docs/internals/kernel/execution.md) |
| `kernel/gem/`, `kernel/memory/` and `kernel/source/` | [Buffer ownership, translation and source epochs](docs/internals/kernel/memory.md) |
| `kernel/gma500/`, `kernel/display/`, integration and scanout lifetime | [Kernel display](docs/internals/kernel/display.md), [overlay plane](docs/internals/kernel/overlay.md) |
| `kernel/linux/`, `kernel/compat/` and the kernel series | [Kernel series](docs/development/building.md#kernel-series) |
| `kernel/debug/`, engine debugfs and error sites | [Kernel diagnostics](docs/internals/kernel/diagnostics.md) |
| `kernel/engine/mk/` and `poulsback_mk*` | [SGX microkernel](docs/hardware/microkernel.md), [its assembly](docs/hardware/microkernel-isa.md) |
| `kernel/video/fw/` and `poulsback_msvdx_fw_image.h` | [MSVDX firmware](docs/hardware/video-firmware.md), [its assembly](docs/hardware/video-firmware-isa.md) |

## User space

| Source or subject | Owner |
| --- | --- |
| `src/gallium/mesa/poulsback/` and related Mesa frontend integration | [Mesa and Gallium](docs/internals/mesa/index.md), [resources](docs/internals/mesa/resources.md), [engine frames](docs/internals/mesa/frames.md), [draw state](docs/internals/mesa/draw-state.md), [Wayland](docs/internals/mesa/wayland.md) |
| X rendering and textured Xv on the raster backend | [X rendering and video](docs/internals/mesa/x-rendering.md) |
| `src/compiler/` | [Shader compiler](docs/internals/compiler/index.md), [vertex programs](docs/internals/compiler/vertex.md), [fragment backend](docs/internals/compiler/fragment.md) |
| `src/xorg/` and its DDX admission and rendering routes | [Xorg and XLibre](docs/internals/xorg.md) |
| `src/raster/` 2D | [Native 2D and its command grammar](docs/hardware/2d.md) |
| `src/raster/` 3D | [Native 3D and its frame words](docs/hardware/3d.md) |
| `src/video/`, `kernel/video/` and `src/va/` | [Decode and presentation](docs/internals/video/va-driver.md), [MSVDX protocol](docs/internals/video/protocol.md) |

## Hardware

| Source or subject | Owner |
| --- | --- |
| Shader address units, stage linkage and sample delivery | [Shader hardware](docs/hardware/shaders.md) |
| GPU and display address spaces | [Memory hardware](docs/hardware/memory.md) |
| Memory bandwidth sharing, video decode under load (MSVDX bit 26) | [Shared memory bus](docs/hardware/memory-bus.md) |
| Scanout, planes, timing and power | [Display hardware](docs/hardware/display.md) |
| CPU power controls: external PROCHOT# and P-state voltages, `kernel/cpu/`, `packaging/files/cpu-power-control/` | [CPU power controls](docs/hardware/cpu-power.md) |
| Platform scope and chipset profiles | [Platforms](docs/hardware/platforms.md), [devices](docs/devices/index.md) |

## Hardware evidence

| Source or subject | Owner |
| --- | --- |
| Hardware claim IDs, scope and evidence classes | [Hardware claim register](docs/re/register.md), [SGX545 and Cedarview](docs/re/register-sgx545.md) |
| Study, review and publication of evidence | [Methods](docs/re/methods.md), [independent implementation and publication](docs/re/publication.md), [source profiles](docs/re/sources.md) |
| SGX535 fragment and vertex evidence | [Fragment state and textures](docs/re/findings/fragment-state-and-textures.md), [vertex fetch and output](docs/re/findings/vertex-fetch-and-output.md) |
| Depth, interpolation and instruction evidence | [Depth and storage](docs/re/findings/depth-contract.md), [interpolation and packing](docs/re/findings/interpolation-pack-contract.md), [USSE contracts](docs/re/findings/usse-instruction-contracts.md) |
| Partial render, clocks and state evidence | [Pool pressure and partial rendering](docs/re/findings/partial-render.md), [clocks and render state](docs/re/findings/runtime-render-state.md) |
| MSVDX register evidence | [Command registers](docs/re/findings/msvdx-command-registers.md), [validator register table](docs/re/findings/msvdx-validator-registers.md) |

## Reference

| Source or subject | Owner |
| --- | --- |
| UAPI, configuration and terms | [UAPI](docs/reference/uapi.md), [configuration](docs/reference/configuration.md), [glossary](docs/reference/glossary.md), [public documents](docs/reference/public-documents.md) |

## Development

| Source or subject | Owner |
| --- | --- |
| Make, build targets, development VM and dependencies; `packaging/` and the packages workflow | [Building](docs/development/building.md) |
| `tools/` entry points and helpers | [Tools](docs/development/tools.md) |
| `tests/`, fixtures, limits and procedures; the check workflow in `.github/` | [Tests](docs/development/tests.md), [kernel fixture procedures](tests/kernel/README.md) |
| `benchmark/` and measurement scope | [Benchmark tools](benchmark/README.md), [performance measurement](docs/development/performance.md) |

## Project

| Source or subject | Owner |
| --- | --- |
| Logo assets and their renderer | [Logo rendering](assets/logo/README.md) |
| Origin of code, firmware and hardware knowledge | [Provenance](PROVENANCE.md) |
| Licence and credit | [Licence](LICENSE), [notices](NOTICES.md), [authors](AUTHORS.md) |
| Report, contribute and use the project identity | [Support](SUPPORT.md), [security](SECURITY.md), [contributing](CONTRIBUTING.md), [name and logo policy](TRADEMARK.md), [code of conduct](CODE_OF_CONDUCT.md) |
