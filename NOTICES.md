# Licensing and source notices

The [root MIT licence](LICENSE) covers project-owned material unless a file or
this notice specifies different terms. Retained upstream copyright and permission
notices apply to their respective contributions. External material
and combined binaries retain their applicable terms.

Unless a file says otherwise, the project's documentation, data (JSON,
JSONL, text and binary test data), test shaders and build and configuration files are also MIT under
the root licence.
[LICENSE](LICENSE) is the MIT text for the SPDX identifier `MIT` in file headers.

The `LICENSES/` directory contains the [project MIT licence](LICENSES/MIT.txt),
[GPL version 2](LICENSES/GPL-2.0-only.txt), [GPL version 2 or later](LICENSES/GPL-2.0-or-later.txt),
[GPL version 3](LICENSES/GPL-3.0-or-later.txt),
[Apache 2.0](LICENSES/Apache-2.0.txt) and the
[Linux syscall exception](LICENSES/Linux-syscall-note.txt). The benchmark table below
identifies where component-specific notices accompany the sources.

## Authorship and redistribution

Reuse, forks and redistribution are welcome under the applicable licences.
Keeping notices with the work preserves credit for everyone who contributed.

If you use findings from the [hardware register](docs/re/register.md) or the hardware and
reference pages in another driver or project, please name Poulsback as their source. This
is a request, not a licence condition: facts about the hardware are free to use, and the
licences cover only the code and text that express them.

Poulsback's project copyright notice names `ishad0w and the poulsback contributors`.
[AUTHORS](AUTHORS.md) records project credit; individual files and retained upstream
notices identify additional copyright holders and applicable terms.

When redistributing copies or substantial portions of MIT-licensed Poulsback
material, retain the applicable copyright notice and MIT permission notice.
Include the full [MIT text](LICENSE) with the redistributed material. This also
applies when that material is incorporated into a differently named or larger
product; a new name does not remove the licence's notice requirement.

You may add accurate copyright notices for your own changes alongside the original
notices. Preserve the existing notices and follow each component's licence,
including the GPL conditions described below.

For binary distributions, accompany the software with the applicable licence and
copyright information, for example in the package's licence documentation or
third-party notices. Source archives should retain file notices and the
corresponding licence texts. SPDX identifiers help identify a licence; they do
not replace a full licence text required by its terms.

We also appreciate a visible acknowledgement and a link to
[Poulsback](https://github.com/ishad0w/poulsback) when you build on the project.
That public credit is a request, not an additional MIT licence condition.
This section explains existing licence obligations and adds no new licence terms.
The [name and logo policy](TRADEMARK.md) separately addresses project identity.
For missing credit or suspected notice removal, contact Alex at
[alex@kmn.io](mailto:alex@kmn.io) with the affected files or distribution.

## Source and build boundaries

| Material | Licence and attribution |
| --- | --- |
| Project-authored source marked `MIT` | Root MIT licence and the file's copyright notice. |
| Kernel implementation and fixture files listed below | The files declare `GPL-2.0-only`. Retain each file’s copyright and licence notices. |
| External Linux/KMS and Mesa sources | Their own per-file licences and notices. |
| Debian's kernel configurations for [686-pae](kernel/linux/6.1/config/debian-6.1.0-54-686-pae.config) and [amd64](kernel/linux/6.1/config/debian-6.1.0-54-amd64.config) and the resolved configurations derived from them (each series' `config/i686-pae.config`, and 6.1's `config/x86_64.config`) | Debian's `linux` 6.1.190-1 configurations, unchanged; GPL-2.0, the terms of the `debian/` files of Debian's `linux` source package. |
| [kernel.org release key](kernel/linux/6.1/kernel.org-release.asc) | The public OpenPGP key that checks the Linux archive; kernel.org's, not under the project licence. |
| [`src/xorg/poulsback_display.c`](src/xorg/poulsback_display.c) | MIT; parts follow xf86-video-modesetting's `drmmode_display.c`, whose Red Hat and NVIDIA copyright and permission notice the file keeps. |
| [`kernel/display/poulsback_hdmi.c`](kernel/display/poulsback_hdmi.c) | MIT; parts follow Linux gma500's `oaktrail_hdmi.c`, whose Intel copyright and permission notice the file keeps. |
| [`kernel/display/poulsback_display_gate.c`](kernel/display/poulsback_display_gate.c), [`kernel/integration/poulsback_sleep.c`](kernel/integration/poulsback_sleep.c) | MIT; parts follow Linux gma500's `power.c`, whose Intel copyright and permission notice the files keep. |
| [`kernel/engine/poulsback_sgx.c`](kernel/engine/poulsback_sgx.c) | GPL-2.0-only; the reset and the event acknowledge follow Linux gma500's `psb_drv.c` and `psb_irq.c`, whose Intel and Tungsten Graphics copyright the file keeps. |
| [`src/va/codec_vc1.c`](src/va/codec_vc1.c), [`src/va/codec_h264.c`](src/va/codec_h264.c), [`src/va/codec_mpeg4.c`](src/va/codec_mpeg4.c), [`src/va/codec_mpeg2.c`](src/va/codec_mpeg2.c) | MIT; the register packing and command order, and in `codec_vc1.c` the intensity-compensation state, follow AOSP `psb_video`'s decoders of the same codecs (`src/mrst/psb_*.c`), whose Intel and Imagination Technologies copyright and permission notice the files keep. |
| [`src/video/msvdx_cmd.c`](src/video/msvdx_cmd.c) | MIT; the DMA profile table follows AOSP `psb_video`'s `src/psb_cmdbuf.c`, whose Intel and Imagination Technologies copyright and permission notice the file keeps. |

The following files declare `GPL-2.0-only`, the licence of the Linux kernel the kernel
sources are built into (patches excepted, which the next paragraph and the patch table cover);
the three test files are CPU fixtures of those sources. The declarations identify the licence for each
file, and
`tools/check-project.py` keeps this list equal to them.

- `kernel/Kbuild`
- `kernel/Kconfig`
- `kernel/compat/poulsback_compat.h`
- `kernel/compat/poulsback_sched_compat.h`
- `kernel/cpu/poulsback_cpu_power_control.c`
- `kernel/cpu/poulsback_cpu_power_control.h`
- `kernel/debug/poulsback_metrics.c`
- `kernel/debug/poulsback_metrics.h`
- `kernel/debug/poulsback_transition.h`
- `kernel/display/poulsback_acpi_backlight.c`
- `kernel/display/poulsback_acpi_backlight.h`
- `kernel/display/poulsback_atomic.c`
- `kernel/display/poulsback_atomic.h`
- `kernel/display/poulsback_connector.c`
- `kernel/display/poulsback_connector.h`
- `kernel/display/poulsback_lid.c`
- `kernel/display/poulsback_lid.h`
- `kernel/display/poulsback_lvds.c`
- `kernel/display/poulsback_lvds.h`
- `kernel/engine/poulsback_context.c`
- `kernel/engine/poulsback_engine.c`
- `kernel/engine/poulsback_engine.h`
- `kernel/engine/poulsback_file.c`
- `kernel/engine/poulsback_file.h`
- `kernel/engine/poulsback_gpu.c`
- `kernel/engine/poulsback_gpu.h`
- `kernel/engine/poulsback_job.h`
- `kernel/engine/poulsback_mk.c`
- `kernel/engine/poulsback_mk.h`
- `kernel/engine/poulsback_mk_layout.h`
- `kernel/engine/poulsback_mk_ring.h`
- `kernel/engine/poulsback_scene.c`
- `kernel/engine/poulsback_scene.h`
- `kernel/engine/poulsback_sched_resv.h`
- `kernel/engine/poulsback_sgx.c`
- `kernel/engine/poulsback_sgx.h`
- `kernel/engine/poulsback_sgx_regs.h`
- `kernel/engine/poulsback_submit.c`
- `kernel/gem/poulsback_bo.c`
- `kernel/gem/poulsback_bo.h`
- `kernel/gem/poulsback_gem_object.c`
- `kernel/gem/poulsback_gem_object.h`
- `kernel/gma500/backlight.c`
- `kernel/gma500/cdv_device.c`
- `kernel/gma500/cdv_device.h`
- `kernel/gma500/cdv_intel_display.c`
- `kernel/gma500/fbdev.c`
- `kernel/gma500/fbdev_6_1.c`
- `kernel/gma500/framebuffer.c`
- `kernel/gma500/framebuffer.h`
- `kernel/gma500/gem.c`
- `kernel/gma500/gem.h`
- `kernel/gma500/gma_device.c`
- `kernel/gma500/gma_device.h`
- `kernel/gma500/gma_display.c`
- `kernel/gma500/gma_display.h`
- `kernel/gma500/gtt.c`
- `kernel/gma500/gtt.h`
- `kernel/gma500/intel_bios.c`
- `kernel/gma500/intel_bios.h`
- `kernel/gma500/intel_i2c.c`
- `kernel/gma500/mid_bios.c`
- `kernel/gma500/mid_bios.h`
- `kernel/gma500/oaktrail.h`
- `kernel/gma500/oaktrail_crtc.c`
- `kernel/gma500/oaktrail_device.c`
- `kernel/gma500/oaktrail_lvds.c`
- `kernel/gma500/psb_device.c`
- `kernel/gma500/psb_device.h`
- `kernel/gma500/psb_drv.c`
- `kernel/gma500/psb_drv.h`
- `kernel/gma500/psb_intel_display.c`
- `kernel/gma500/psb_intel_drv.h`
- `kernel/gma500/psb_intel_lvds.c`
- `kernel/gma500/psb_intel_modes.c`
- `kernel/gma500/psb_intel_reg.h`
- `kernel/gma500/psb_irq.c`
- `kernel/gma500/psb_irq.h`
- `kernel/gma500/psb_reg.h`
- `kernel/integration/poulsback_chip_power.c`
- `kernel/integration/poulsback_chip_power.h`
- `kernel/integration/poulsback_engine_power.c`
- `kernel/integration/poulsback_engine_power.h`
- `kernel/integration/poulsback_irq.c`
- `kernel/integration/poulsback_irq.h`
- `kernel/integration/poulsback_tunnel_creek.c`
- `kernel/integration/poulsback_tunnel_creek.h`
- `kernel/memory/poulsback_colour.c`
- `kernel/memory/poulsback_colour.h`
- `kernel/memory/poulsback_vm.c`
- `kernel/memory/poulsback_vm.h`
- `kernel/memory/poulsback_wcpool.c`
- `kernel/memory/poulsback_wcpool.h`
- `kernel/video/poulsback_msvdx_fw.c`
- `kernel/video/poulsback_msvdx_hw.c`
- `kernel/video/poulsback_msvdx_hw.h`
- `kernel/video/poulsback_msvdx_hw_io.h`
- `kernel/video/poulsback_msvdx_platform.h`
- `kernel/video/poulsback_msvdx_regs.h`
- `kernel/video/poulsback_video.c`
- `kernel/video/poulsback_video.h`
- `tests/kernel/pool-mocks/colour_pool.h`
- `tests/kernel/test_poulsback_colour.c`
- `tests/kernel/test_poulsback_wcpool.c`

Combined kernel modules retain the applicable GPL conditions. The files of `kernel/gma500/` are
copies of Linux's gma500 driver, changed in 2026 by ishad0w and the poulsback contributors, and keep
their own notices: most are `GPL-2.0-only`, while `power.c`, `power.h`, `opregion.c`, `opregion.h`,
`intel_gmbus.c`, `cdv_intel_crt.c`, `cdv_intel_hdmi.c`, `oaktrail_lvds_i2c.c`, `psb_intel_sdvo.c` and
`psb_intel_sdvo_regs.h` carry MIT-style permission notices (Intel's, and also Dave Airlie's for
`intel_gmbus.c` and `psb_intel_sdvo.c`, and ATRON electronic's for `oaktrail_lvds_i2c.c`).
The Linux patch of each kernel series (`x86_64-eg20t.patch` in [`kernel/linux/`](kernel/linux/))
changes Kconfig files of Linux alone and stays under their licence, GPL-2.0-only.
Separable MIT files keep their grants. `MODULE_LICENSE("GPL")` is kernel metadata, not a source
licence. The [GPLv2 text](LICENSES/GPL-2.0-only.txt) and [Linux syscall exception](LICENSES/Linux-syscall-note.txt)
are included.

The raster and video sources under `src/` are MIT, and so are the userspace static
libraries built from them. The `src/` files the kernel module also compiles
(`project_sources` in [build-kernel.py](tools/build-kernel.py)) keep their MIT grant
inside the GPL module. An executable's conditions depend on the objects actually
linked into it; distributed archives also retain
their members' licences and notices, and external dependency notices still apply.

## UAPI licences

The [BO](include/uapi/poulsback/poulsback_bo_uapi.h),
[exec](include/uapi/poulsback/poulsback_exec_uapi.h) and
[video](include/uapi/poulsback/poulsback_video_uapi.h) UAPI headers are project-owned
and licensed under `MIT OR GPL-2.0-only`. Recipients may choose either licence.
External included headers and kernel implementations retain their own terms.
These UAPI declarations use the licence choice above. A syscall exception applies
where the file’s own declaration specifies it.

## Project compiler and raster code

[Pixel-event construction](src/raster/sgx535/sgx535_pixel_event.c), its
[frame emitter](src/raster/sgx535/sgx535_frame_emit.c) consumer and their project fixtures
use the project MIT grant. This covers these implementations; third-party binaries
and external source files retain their own terms.

## Third-party patches

The patches in `src/gallium/mesa/patches/` and `packaging/patches/` are changes to
third-party projects. Each patch is distributed under its upstream project's
licence, with that project's copyright notices unchanged; the project's MIT grant
does not apply to them. The patched programs are built from the upstream release archives, and their
package copyright files (`packaging/files/copyright-*`) keep the upstream notices.

| Patch | Upstream and licence |
| --- | --- |
| `src/gallium/mesa/patches/` | Changes to the [Mesa](https://www.mesa3d.org/) source, applied in the order of its `series` file: `poulsback-driver.patch` registers the `poulsback` Gallium driver in the build and loader; the libglvnd vendor patches adapt the EGL, GLX, GBM and DRI frontend code; the patches marked `Forwarded: no` are driver-agnostic Mesa fixes; `arb-program-reload.patch` is a backport of a Mesa commit by Jon Koops, named in its header; `backbuffer-size-limit.patch`, `dril-accum-configs.patch`, `wayland-window-mark.patch` and `whole-screen-swap.patch` change the frontends for this driver, `display-list-pool.patch` the number of display-list buffers kept for new lists, `linked-samplers.patch` the number of textures that a program may link with, and `lit-zero-power.patch` the shader arithmetic. MIT, with each patched file's own Mesa licence and notice. The built libraries also contain Mesa files under SGI-B-2.0, BSD-3-Clause, BSD-2-Clause and X11-style (HPND, ICU) terms; [`packaging/files/copyright-poulsback`](packaging/files/copyright-poulsback) keeps their notices. The one file the patches add, `src/mesa/glapi/glvnd_patch.h`, is marked `MIT`. |
| `packaging/patches/mpv/` | Changes to [mpv](https://github.com/mpv-player/mpv): GPL-2.0-or-later, as the `poulsback-mpv` package declares. |
| `packaging/patches/xfwm4/` | Changes to [xfwm4](https://gitlab.xfce.org/xfce/xfwm4): GPL-2.0-or-later, as the `poulsback-xfwm4` package declares. |
| `packaging/patches/labwc/` | Change to [labwc](https://github.com/labwc/labwc): GPL-2.0-only, as the `poulsback-labwc` package declares. |

The `poulsback-mpv`, `poulsback-xfwm4` and `poulsback-labwc` binaries carry a written offer (GNU GPL
version 2, section 3(b)) in their copyright file (`packaging/files/copyright-*`, installed as
`/usr/share/licenses/poulsback-<application>/copyright` outside Debian): for at least three years
from the date a package version was published, its complete corresponding source (the upstream
release archive, these patches, and the build scripts and configuration) for no more than the cost of
physical distribution, on request to Alex <alex@kmn.io>.

The kernel image and headers packages carry the same kind of written offer in their copyright file
([`packaging/files/copyright-kernel`](packaging/files/copyright-kernel), installed as
`/usr/share/licenses/<package>/copyright` outside Debian): for at least three years from the date a
package version was published, any third party gets, for no more than the cost of physically
performing source distribution, a complete machine-readable copy of its corresponding source (the
upstream Linux release archive, the Poulsback driver sources and Linux patch, the kernel configuration
and the build scripts), on request to Alex <alex@kmn.io> naming the package and its version.

The GPL version 2 text is included as [GPL-2.0-only](LICENSES/GPL-2.0-only.txt) and
[GPL-2.0-or-later](LICENSES/GPL-2.0-or-later.txt).

## XLibre packages

`packaging/` builds the XLibre X server and its libinput input driver from unpatched upstream
release archives, which [the release lock](packaging/release.lock.json) pins by hash. The binary
packages ship for Debian, Void and Alpine; Gentoo uses the upstream overlay. The sources are not in
this tree.

| Packages | Upstream and licence |
| --- | --- |
| `xserver-xlibre-core` (Debian), `xserver-xlibre-dev` (Debian 13), `xlibre-xserver` (Void, Alpine) | [XLibre X server 25.2.3](https://github.com/X11Libre/xserver), by the X.Org and XLibre authors. Several MIT/X11 style licences. |
| `xserver-xlibre-input-libinput` (Debian), `xlibre-xf86-input-libinput` (Void, Alpine) | [xf86-input-libinput 25.0.1](https://github.com/X11Libre/xf86-input-libinput) of the XLibre project. MIT/X11 style licence. |

Each package's copyright file is
[`packaging/files/copyright-xlibre`](packaging/files/copyright-xlibre) followed by the complete
upstream `COPYING` text.

## Generated sources

Captured Xorg/Mesa shader sources and copied fragments retain their upstream
terms and producer notices. A capture tool's licence does not relicense its
output. A shader corpus and any distributed capture must retain
its own source notices.

## Benchmark tools

The scripts in `benchmark/tools/`, its native build configuration
(`benchmark/meson.build`), `benchmark/README.md` and the case lists
`benchmark/{2D,3D,OpenGL}/cases.json` are project material under the root MIT
licence. Third-party benchmark sources retain their original terms.

| Sources | Origin and licence |
| --- | --- |
| `benchmark/OpenGL/glmark2/` | [glmark2 2023.01](https://github.com/glmark2/glmark2/tree/2023.01), by Ben Smith, Alexandros Frantzis, Jesse Barker and contributors. GPL-3.0-or-later for the main program; helpers retain their own notices. See its `COPYING`, `COPYING.SGI` (the "ideas" scene) and per-file headers. The `bunny` model is from the [Stanford 3D Scanning Repository](https://graphics.stanford.edu/data/3Dscanrep/) (Stanford Computer Graphics Laboratory), whose terms allow free redistribution but no commercial use without permission. |
| `benchmark/3D/geometry/`, `benchmark/OpenGL/mesa/`, `benchmark/OpenGL/common/` | Selected [Mesa demos 9.0.0](https://archive.mesa3d.org/demos/) sources and helpers, including Brian Paul's contributions. Original per-file notices apply; GLAD and Khronos headers retain their included terms. |
| `benchmark/OpenGL/common/glad/`, `benchmark/OpenGL/glmark2/src/glad/` | Generated GLAD loaders and Khronos helper headers. The upstream licence references are retained in each directory's `LICENSE`; [Apache 2.0](benchmark/OpenGL/LICENSES/Apache-2.0.txt) supplies the full text for the Apache-marked EGL platform header and Khronos specification material. |
| `benchmark/3D/gears/` | Unchanged `glxgears.c` and `glxheads.c` from Mesa demos 8.5.0, with their original copyright and permission notices. |
| `benchmark/3D/poulscube/` | Project-authored under the root MIT licence. Its brackets, wordmark and cube colours are the project's own logo geometry (`assets/logo`). |
| `benchmark/3D/metrics/` | Metrics sources from [poulsback-utils](https://github.com/ishad0w/poulsback-utils). MIT; its original licence is retained as `COPYING`. `glxgears.c` is `src/xdemos/glxgears.c` from [Mesa demos 9.0.0](https://archive.mesa3d.org/demos/), with Brian Paul's original copyright and permission notice. It is modified to call the metrics hooks in `metrics_adapter.h` (application-timed swaps, timed stop and exit status); the program is the separately named `glxgears-metrics`. |
| `benchmark/2D/rendercheck/` | [rendercheck 1.6](https://gitlab.freedesktop.org/xorg/test/rendercheck), combining MIT and GPL-2.0-or-later contributions. Original attribution is in `COPYING`; `COPYING.GPL-2` supplies the GPLv2 text. |
| `benchmark/2D/x11perf/` | [x11perf 1.7.0](https://gitlab.freedesktop.org/xorg/test/x11perf). Original X11-style copyright and permission notices are in `COPYING` and the source files. |

Only the source files, headers and data needed by these tools are included.
The common Mesa helpers are shared by the GL and 3D examples; glmark2 contains
its X11 GL/GLES2 source and runtime data. Upstream rendering source files and
copyright notices are unchanged; the project supplies the native build setup.

The [GLAD 0.1.34](https://github.com/Dav1dde/glad/blob/v0.1.34/README.md#whats-the-license-of-glad-generated-code-101-253)
and [GLAD 2](https://github.com/Dav1dde/glad/tree/glad2#license) upstream
documentation grants the generated loader code under Public Domain, WTFPL or
CC0. This does not replace the separate licences of included Khronos headers.
The retained GLAD licence references identify David Herberth's generator MIT
grant and the Khronos specification/header terms; they do not relicense the
benchmark programs. The GLAD 2 reference is the
[licence revision preceding generation](https://github.com/Dav1dde/glad/blob/dcd1e7fd432e5f107dfe81a8046af48e497dcb02/LICENSE)
of these 2021 loaders.

Native builds link the installed GL, EGL, GLES, X11 and GLUT libraries, which
remain separate system packages. Driver binaries and firmware are not included.
Standalone bundles include the applicable section of this notice, the benchmark
sources and their original notices, and a copy of the root MIT text.

## Documentation site

The site build downloads these and serves copies with the pages. The repository contains only their
licence texts, in [`assets/licences/`](assets/licences/), which the site serves under `licences/`:

| Material | Licence |
| --- | --- |
| [Inter](https://github.com/rsms/inter) | SIL Open Font License 1.1 |
| [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) | SIL Open Font License 1.1 |
| [Material for MkDocs](https://github.com/squidfunk/mkdocs-material), the theme with its scripts and styles | MIT; includes Lunr, clipboard.js, escape-html and material-design-color (MIT), RxJS (Apache 2.0) and focus-visible (W3C Software and Document License) |
| Icons of the theme | Material Design Icons (Apache 2.0), Octicons (MIT), Font Awesome Free (CC BY 4.0) |
| [Mermaid](https://github.com/mermaid-js/mermaid) | MIT; its bundle includes D3 (ISC, BSD-3-Clause), Cytoscape.js, KaTeX, Lodash and others (MIT), Chevrotain (Apache 2.0) and DOMPurify (Apache 2.0 or MPL 2.0) |

## Research acknowledgements

Thanks to Gama for the tips and encouragement, and for his work on
[reMESA](https://github.com/reMESA-devgroup/reMESA).

## Vendor material

This source tree and the Poulsback packages contain no vendor firmware, vendor
binaries, programs extracted from them, or BIOS and ROM payloads, and the driver
loads none. Closed material used for comparison stays outside the tree and the
packages; the tree carries project-authored explanations, the identities (names,
versions, sizes and some hashes) of the artifacts they describe, and short register,
command, message and PDS program words observed on our devices, each piece under a hundred
bytes, some of them expected values in unit tests. For the SGX545 it also carries instruction
and word formats, register values and the order of steps that were read in Intel's closed drivers
for Cedar Trail by static analysis, without running them, among them the 40 start-up writes in
[`sgx545_engine.c`](src/raster/sgx545/sgx545_engine.c). The [claims](docs/re/register-sgx545.md) that rest
on those drivers carry the mark **B**. The main vendor drivers and other
vendor material studied, Intel's EMGD releases among them, are listed with their licence and use in
[EMGD versions and their use](docs/re/sources.md#emgd-versions-and-their-use) and
[other vendor material](docs/re/sources.md#other-vendor-material). During development,
Intel's MSVDX firmware was analysed statically and ran under Poulsback on the project's
machines for comparison, through a developer option that has since been removed
([vendor MSVDX firmware](docs/re/sources.md#vendor-msvdx-firmware)).
Live OS images are separate works. They contain distribution packages, including
non-free firmware, and may contain other third-party programs and data under their
own terms; each image carries a `SOURCES.txt` with its contents, licences and source offer.

Video formats such as H.264, MPEG-4 Part 2, VC-1 and MPEG-2 may be covered by
patents in some countries. The licences of this project grant no rights under
patents of third parties.

Third-party trademarks are acknowledged in
[the trademark policy](TRADEMARK.md#third-party-trademarks).

Ordinary CPU builds need no vendor binary. See the
[Linux licensing rules](https://www.kernel.org/doc/html/latest/process/license-rules.html)
and [SPDX identifier guidance](https://spdx.github.io/spdx-spec/v2.3.1/using-SPDX-short-identifiers-in-source-files/)
for annotation syntax; neither grants rights in an unknown source.
