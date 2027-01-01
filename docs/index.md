# Poulsback

Poulsback is an experimental open Linux driver for Intel GMA 500 (Poulsbo), GMA 600 (Oak Trail and
Tunnel Creek) and GMA 3600/3650 (Cedar Trail).

It contains a DRM/KMS kernel module, a Mesa Gallium driver for SGX535 and SGX545, an Xorg DDX and
libraries that prepare MSVDX video decode commands.

The [resident SGX microkernel](hardware/microkernel.md) and
[built-in MSVDX firmware](hardware/video-firmware.md) are assembled from sources in this repository.

## Where to start

| Section | Read it to |
| --- | --- |
| [Using Poulsback](using/install.md) | Install the packages, run a desktop, play video and know the limits |
| [Devices](devices/index.md) | Look up per-device hardware specs, boot setup, quirks and measured baselines |
| [Architecture](architecture/index.md) | Follow a frame, a 2D copy and a video picture through the stack |
| [Hardware](hardware/3d.md) | Learn how the SGX535, the 2D core, the microkernel, the MSVDX firmware and the display work |
| [Driver internals](internals/kernel/execution.md) | See how the kernel, Gallium, the compiler, the Xorg DDX and the video driver use the hardware |
| [Reverse engineering and provenance](re/methods.md) | See how the hardware knowledge was obtained and where each claim comes from |
| [Development](development/building.md) | Build, test, measure and change the driver |
| [Reference](reference/uapi.md) | Look up the userspace ABI, configuration and terms |
