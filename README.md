<!-- markdownlint-disable-file MD041 -- The logo is the page heading. -->
<p align="center">
  <a href="assets/logo/README.md">
    <img src="assets/logo/poulsback-terminal-dark-crisp.svg" alt="poulsback" width="656">
  </a>
</p>

`poulsback` is an experimental open Linux driver for Intel GMA 500 (Poulsbo),
GMA 600 (Oak Trail and Tunnel Creek) and GMA 3600/3650 (Cedar Trail).

It contains a DRM/KMS kernel module, a Mesa Gallium driver for SGX535 and SGX545,
an Xorg DDX and libraries that prepare MSVDX video decode commands. The resident
SGX microkernel and the MSVDX video firmware are our own and are assembled from
sources in this repository.

## The stack

The base layers come first: poulsback drives the GPU's 2D core, where it has
one, and its 3D core (SGX535 or SGX545) directly, through its own kernel module and libraries. Mesa, X11 and
the graphics APIs are built on those layers.

| Layer | What it provides | Documentation |
| --- | --- | --- |
| 2D hardware | Fills, copies, turns by 180 degrees and blends for X11 acceleration | [Native 2D](docs/hardware/2d.md) |
| 3D hardware | SGX535 and SGX545 geometry, rasterization and partial renders, driven by our own resident microkernel | [Native 3D](docs/hardware/3d.md), [microkernel](docs/hardware/microkernel.md) |
| Kernel / display | DRM/KMS, panel scanout, VGA (GMA 500) and HDMI (GMA 600) outputs, overlay plane | [Kernel display](docs/internals/kernel/display.md), [display hardware](docs/hardware/display.md) |
| Mesa / Gallium | Gallium driver with its own USE shader compiler | [Graphics](docs/internals/mesa/index.md), [compiler](docs/internals/compiler/index.md) |
| X11 | Xorg and XLibre DDX with EXA, DRI3, Present and Xv | [Xorg DDX](docs/internals/xorg.md) |
| OpenGL ES 2.0 | OpenGL ES 2.0 contexts, plus OpenGL ES-CM 1.1 through Mesa's fixed-function translation | [Graphics](docs/internals/mesa/index.md) |
| OpenGL 2.1 | OpenGL 2.1 compatibility contexts | [Graphics](docs/internals/mesa/index.md) |
| EGL, GLX, GBM | EGL for X11 and Wayland, direct-rendering GLX, a GBM backend for DRM buffers | [Desktops](docs/using/desktops.md) |
| Video / VA-API | MPEG-2, H.264, MPEG-4 Part 2 and VC-1 decode on our own MSVDX firmware; overlay or 3D presentation | [Video](docs/internals/video/va-driver.md), [playback](docs/using/playback.md) |
| Wayland / Xwayland | Sway and Weston on the Mesa and KMS stack; direct GLX for Xwayland clients | [Desktops](docs/using/desktops.md) |

## Install

> **Packages: [repo.poulsback.in](https://repo.poulsback.in/)**, signed, for Debian 12 and 13
> i386, Void i686, Alpine x86 and Gentoo i686.

1. Add the repository and its signing key with the commands the
   [repository page](https://repo.poulsback.in/) gives for your distribution.
2. Choose the packages for your distribution and display server in the
   [installation guide](docs/using/install.md#select-the-packages).
3. Keep a working recovery kernel in the boot menu, reboot and
   [check the stack](docs/using/install.md#boot-and-check-the-stack).

## Kernel

Poulsback ships its own kernel: Linux 6.1.y, with the driver built as
`poulsback.ko` in place of the stock `gma500_gfx` (the two never exist in one kernel).
Distribution kernels are not supported. What works on Cedar Trail (GMA 3600/3650) is in
[its limits](docs/using/limits.md#cedar-trail).

Kernel security fixes, upstream's included, reach you only through new Poulsback kernel
packages. Upstream maintains Linux 6.1 until December 2027. The
[installation guide](docs/using/install.md#the-poulsback-kernel) says what this means for
your boot menu.

## Build and test

Install the [build dependencies](docs/development/building.md) in a standalone source checkout on
32-bit x86 (i386) Linux, such as a Debian 12 i386 container. The
[test guide](docs/development/tests.md#run-checks) describes the checks that run without a GPU.

Fetch the pinned inputs:

```sh
make fetch-check-inputs
```

Run the tests:

```sh
make test
```

Run every check, tests included:

```sh
make check
```

To build the packages yourself, follow the
[package recipes](docs/development/building.md#upstream-linux-kernel-packages).

## Documentation

- **Understand the design:** the [architecture](docs/architecture/index.md) follows a
  frame, a 2D copy and a video picture through the stack.
- **Understand the hardware:** the [hardware register](docs/re/register.md) links
  every hardware claim to the page that explains it and to its evidence.
- **Follow an interface:** [kernel execution](docs/internals/kernel/execution.md),
  [kernel memory](docs/internals/kernel/memory.md), [graphics](docs/internals/mesa/index.md),
  [compiler](docs/internals/compiler/index.md), [Xorg DDX](docs/internals/xorg.md) and
  [video](docs/internals/video/va-driver.md).
- **Build and verify:** [building](docs/development/building.md), [tests](docs/development/tests.md),
  [tools](docs/development/tools.md) and [diagnostics](docs/development/diagnostics.md).
- **Know where it comes from:** [provenance](PROVENANCE.md) traces the code, firmware,
  hardware knowledge and licences to their sources and shows how to check them.
- **Work on the repository:** [agent guide](AGENTS.md),
  [documentation map](MAP.md) and [working context](MEMORY.md).

## Contributing and support

Help make these old GPUs useful again. Questions, bug reports, documentation,
tests, hardware observations and patches are welcome at any experience level.
You can start with what you know, ask for help or open a draft pull request.

[Support](SUPPORT.md) points to the community channels and maintainer's contact.
[Contributing](CONTRIBUTING.md) explains how to send a change.

Report suspected vulnerabilities privately as described in [Security](SECURITY.md).

Project participation follows the [code of conduct](CODE_OF_CONDUCT.md).

The [name and logo policy](TRADEMARK.md) describes references, distribution builds and
independent forks.

## Hardware behind the project

The machines the project is developed and tested on are listed in
[Devices](docs/devices/index.md) with their processor, graphics, quirks and measured baselines.

## AI disclosure

Poulsback was developed with AI coding assistants, OpenAI Codex and Anthropic
Claude, under the author's direction and review. The hardware knowledge comes
from measurements on the author's own devices, from public documentation and
open source, and from the study of vendor drivers; see
[Provenance](PROVENANCE.md#how-the-hardware-was-learned).

## License and credits

[License (MIT)](LICENSE) · [Authors](AUTHORS.md) · [Third-party notices](NOTICES.md)

Poulsback is an independent project, not affiliated with or endorsed by Intel, Imagination
Technologies or the hardware makers and distributions it names
([trademarks](TRADEMARK.md#third-party-trademarks)).
