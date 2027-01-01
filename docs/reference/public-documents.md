# Public documents

These are the published documents the project cites. Each one is named by title, document ID and
revision, so a reader can find the same edition. The repository does not include copies. The
publishers own the documents and decide how they are distributed. Where a publisher still offers a
document, the link goes to the publisher. Where it no longer does, the entry says so.

Open source the project reads, such as Linux gma500, Mesa and AOSP `psb_video`, is listed in the
[evidence sources](../re/sources.md#open-reference-sources).

## Chipset and processor

| Document | Where to get it | Used for |
| --- | --- | --- |
| Intel System Controller Hub (SCH) US15W/US15L/UL11L Datasheet, 319537-003US | Intel no longer hosts it | Poulsbo memory controller, bank bits and graphics aperture ([memory bus](../hardware/memory-bus.md), [kernel memory](../internals/kernel/memory.md)) |
| Intel Atom Processor Z6xx Series Datasheet, 325310-001 | [intel.com](https://www.intel.com/content/dam/www/public/us/en/documents/datasheets/atom-z6xx-datasheet.pdf) | Oak Trail memory channel ([memory bus](../hardware/memory-bus.md)) and Z6xx thermal and voltage control ([CPU power](../hardware/cpu-power.md)) |
| Intel Atom Processor Z5xx Series Datasheet, 319535 | Intel | Z5xx thermal and voltage control ([CPU power](../hardware/cpu-power.md)) |
| Intel Atom Processor D2000 and N2000 Series Datasheet, volume 2, 326137-003 | Intel | Claims about Cedar Trail ([SGX545 and Cedarview](../re/register-sgx545.md)) |
| Intel 64 and IA-32 Architectures Software Developer's Manual, volume 4 | Intel | Model-specific registers of the CPU power controls ([CPU power](../hardware/cpu-power.md)) |
| Intel Embedded Media and Graphics Driver v1.18 User Guide for Windows 7, 472133-012 | Intel no longer hosts it | Vendor list of decode modes ([video decode](../internals/video/va-driver.md)) |

## Video standards

| Document | Where to get it | Used for |
| --- | --- | --- |
| ITU-T H.262, identical to ISO/IEC 13818-2 (MPEG-2 video) | [ITU](https://www.itu.int/rec/T-REC-H.262) (sold) | MPEG-2 scan orders and code tables ([video decode](../internals/video/va-driver.md)) |
| ITU-T H.264 (AVC) | [ITU](https://www.itu.int/rec/T-REC-H.264) (free) | H.264 CAVLC code tables and decode ([video decode](../internals/video/va-driver.md)) |
| ISO/IEC 14496-2 (MPEG-4 Part 2 visual) | [ISO](https://www.iso.org/standard/39259.html) (sold) | MPEG-4 Part 2 code tables |
| SMPTE ST 421:2013 (VC-1) | [SMPTE document library](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf) (free) | VC-1 codebooks restated in `src/video/vc1-vlc/` |
| ITU-R BT.601 and BT.709 | [BT.601](https://www.itu.int/rec/R-REC-BT.601), [BT.709](https://www.itu.int/rec/R-REC-BT.709) (free) | YCbCr to RGB coefficients of the 2D renderer's video path ([X rendering and video](../internals/mesa/x-rendering.md)) |

## Graphics APIs

The [Khronos registry](https://registry.khronos.org/OpenGL/) publishes these free of charge.

| Document | Used for |
| --- | --- |
| [OpenGL 2.1](https://registry.khronos.org/OpenGL/specs/gl/glspec21.pdf) | API requirements of the GL 2.1 target |
| [GLSL 1.20](https://registry.khronos.org/OpenGL/specs/gl/GLSLangSpec.1.20.pdf), [1.30](https://registry.khronos.org/OpenGL/specs/gl/GLSLangSpec.1.30.pdf) | The GLSL level of the GL 2.1 target and of the features below and above it |
| [OpenGL ES 1.1](https://registry.khronos.org/OpenGL/specs/es/1.1/es_full_spec_1.1.pdf), [OpenGL ES 2.0](https://registry.khronos.org/OpenGL/specs/es/2.0/es_full_spec_2.0.pdf), [GLSL ES 1.00](https://registry.khronos.org/OpenGL/specs/es/2.0/GLSL_ES_Specification_1.00.pdf) | ES targets |
| [EGL 1.4](https://registry.khronos.org/EGL/specs/eglspec.1.4.pdf) | Buffer contents after a swap ([engine frames](../internals/mesa/frames.md)) |
| [GLX 1.4](https://registry.khronos.org/OpenGL/specs/gl/glx1.4.pdf) | Ancillary buffers across a GLX swap ([engine frames](../internals/mesa/frames.md)) |

## Instruction sets and toolchains

| Document | Where to get it | Used for |
| --- | --- | --- |
| Imagination Technologies, Meta HTP GP Technical Reference Manual: Instruction Set, revision 2.1.235 (2013) | Marked "Public" on its cover; Imagination no longer hosts it | MiniM encodings of the [MTX assembler](../hardware/video-firmware-isa.md) |
| GNU binutils, its `metag` target and opcode tables | [GNU](https://ftp.gnu.org/gnu/binutils/) (GPL) | Cross-check of the 32-bit META core encodings; it does not cover MiniM |
| IEEE 754 floating point | [IEEE](https://standards.ieee.org/ieee/754/6210/) (sold) | Binary32 to binary16 conversion in the shader compiler |
