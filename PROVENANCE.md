# Provenance

This page is the starting point for anyone who asks where Poulsback comes from:
contributors, distributors, reviewers and lawyers. Poulsback is project-authored
source under the root MIT licence, except the GPL-2.0-only kernel files listed in
[NOTICES](NOTICES.md#source-and-build-boundaries), together with upstream material
that keeps its own notices: the fork of Linux's gma500 driver, external Linux and Mesa
sources, an X server piece and third-party benchmark programs. The resident SGX microkernel and the
MSVDX video firmware are
the project's own, assembled from sources in this repository by project tools.
What the project knows about the hardware comes mainly from the author's own lab,
machines with GMA 500, GMA 600 and GMA 3600 graphics, observed and re-tested many
times, from public documentation and open source, and from the study of vendor
drivers ([how it was learned](#how-the-hardware-was-learned)). Each
main hardware fact has a claim ID in the [register](docs/re/register.md), an evidence
class and an owner page that explains it, and publication follows the
[publication rules](docs/re/publication.md). This page summarizes; the linked pages
own the details and win on any difference.

## Contents

1. [What the project is made of](#what-the-project-is-made-of)
2. [How the hardware was learned](#how-the-hardware-was-learned)
3. [How a hardware fact is recorded](#how-a-hardware-fact-is-recorded)
4. [Independent implementation and publication](#independent-implementation-and-publication)
5. [Licences](#licences)
6. [Contributions and credit](#contributions-and-credit)
7. [Name and logo](#name-and-logo)
8. [How to check](#how-to-check)

## What the project is made of

| Material | Origin | Owner page |
| --- | --- | --- |
| Kernel components, Gallium driver, compiler, raster and video libraries, Xorg DDX | Project-authored source with SPDX headers; the kernel files NOTICES lists are GPL-2.0-only, the other kernel components MIT | [MAP](MAP.md), [Notices](NOTICES.md#source-and-build-boundaries) |
| Linux kernel and its gma500 display driver | Upstream Linux, fetched as the signed upstream archive and built unchanged except for its gma500 directory, which the module's sources replace, and, for x86_64, the Kconfig entries of Tunnel Creek's companion chip. `kernel/gma500/` is a modified copy of that driver: its pipes, planes and connectors | [Building](docs/development/building.md#kernel-dependencies), [kernel display](docs/internals/kernel/display.md) |
| Kernel configuration | Debian's `linux` 686-pae and amd64 configurations, unchanged, and each kernel series' resolved configurations, derived from them with the project's fragments | [Notices](NOTICES.md#source-and-build-boundaries) |
| Mesa | The locked Mesa release; the project's driver is an overlay that builds inside that tree, with the Mesa patches in `src/gallium/mesa/patches/` (a series; driver-agnostic fixes marked as upstream candidates, a backport with its author and commit) | [Building](docs/development/building.md#mesa) |
| X server pieces | `src/xorg/poulsback_display.c` follows parts of xf86-video-modesetting's `drmmode_display.c` and keeps its Red Hat and NVIDIA notice | [Notices](NOTICES.md#source-and-build-boundaries) |
| SGX reset | `kernel/engine/poulsback_sgx.c` follows the reset and event acknowledge of Linux gma500's `psb_drv.c` and `psb_irq.c` and keeps the Intel and Tungsten Graphics copyright | [Notices](NOTICES.md#source-and-build-boundaries) |
| Oak Trail HDMI | `kernel/display/poulsback_hdmi.c` follows parts of Linux gma500's `oaktrail_hdmi.c` (pipe B's HDMI power sequence and SCU IPC writes) and keeps its Intel notice | [Notices](NOTICES.md#source-and-build-boundaries) |
| Display gate and system sleep | `kernel/display/poulsback_display_gate.c` and `kernel/integration/poulsback_sleep.c` follow Linux gma500's `power.c` and keep its Intel notice | [Notices](NOTICES.md#source-and-build-boundaries) |
| Atomic commit and planes | `kernel/display/poulsback_atomic.c` and its header follow Linux gma500's `psb_intel_display.c` and `gma_display.c` and keep their Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Panel power, scaling and properties | `kernel/display/poulsback_lvds.c` and its header follow Linux gma500's `psb_intel_lvds.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| ACPI backlight | `kernel/display/poulsback_acpi_backlight.c` and its header follow Linux gma500's `backlight.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Lid | `kernel/display/poulsback_lid.c` and its header follow Linux gma500's `psb_lid.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Connector state and properties | `kernel/display/poulsback_connector.c` and its header follow Linux gma500's `gma_display.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Interrupt route across sleep | `kernel/integration/poulsback_irq.c` and its header follow Linux gma500's `psb_irq.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| GEM object pins, export and map | `kernel/gem/poulsback_gem_object.c` and its header follow Linux gma500's `gem.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Engine reset, interrupt route and power | `kernel/integration/poulsback_engine_power.c` and its header follow Linux gma500's `psb_drv.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Chip power steps: Oak Trail's islands, the stop of a lit display | `kernel/integration/poulsback_chip_power.c` and its header follow Linux gma500's `oaktrail_device.c` and keep its Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| Tunnel Creek: its chip setup, its own GTT table, the SDVO output | `kernel/integration/poulsback_tunnel_creek.c` and its header follow Linux gma500's `oaktrail_crtc.c`, `oaktrail_device.c` and `gtt.c` and keep their Intel notice and GPL-2.0-only | [Notices](NOTICES.md#source-and-build-boundaries) |
| VA-API codecs | `src/va/codec_*.c` follow the register packing and command order of AOSP `psb_video`'s decoders, and `src/video/msvdx_cmd.c` its DMA profile table; they keep its Intel and Imagination Technologies notice | [Notices](NOTICES.md#source-and-build-boundaries) |
| SGX microkernel | Project USSE and PDS assembly in `kernel/engine/mk/`, MIT licensed, assembled by project tools into a generated header | [Microkernel](docs/hardware/microkernel.md#sources) |
| MSVDX firmware | Project MiniM assembly in `kernel/video/fw/`, MIT licensed, assembled by the project's assembler into a generated header | [Video firmware](docs/hardware/video-firmware.md#sources) |
| XLibre server and its libinput driver | Unpatched upstream releases, built and shipped by `packaging/` for Debian, Void and Alpine | [Notices](NOTICES.md#xlibre-packages) |
| Benchmark programs | Selected glmark2, Mesa demos, rendercheck and x11perf sources with their original notices, plus project-authored tools | [Notices](NOTICES.md#benchmark-tools) |
| Logo | Project artwork generated from data in `assets/logo/` | [Logo](assets/logo/README.md#assets-and-generation) |
| Case files in `tests/vectors/video-decode/` | Pictures that a program of ours draws, encoded with FFmpeg, x264 and our own VC-1 generator; the checksums are those of FFmpeg's software decoder | [Their page](tests/vectors/video-decode/README.md) |

### Firmware images

Both firmware images are built from sources in this repository; closed
comparison images stay outside the build
([boundaries](docs/re/sources.md#attribution-and-implementation-boundaries)).
Each has a manifest of byte lengths and SHA-256 digests (for the microkernel,
each source's assembly and the two resident pages; for MSVDX, every source and
both image variants), and a checker that rebuilds the image and compares it with
the manifest and the generated header.

| Image | Sources | Manifest | Generated file | Builder and checker |
| --- | --- | --- | --- | --- |
| Resident microkernel | `kernel/engine/mk/*.use`, `*.pds` | [manifest](kernel/engine/mk/manifest.json) | `kernel/engine/poulsback_mk_image.h` | [check-mk.py](tools/check-mk.py) ([workflow](docs/hardware/microkernel.md#developer-workflow)) |
| MSVDX firmware | `kernel/video/fw/*.s` | [manifest](kernel/video/fw/manifest.json) | `kernel/video/poulsback_msvdx_fw_image.h` | [check-msvdx-fw.py](tools/check-msvdx-fw.py) ([workflow](docs/hardware/video-firmware.md#developer-workflow)) |

The module loads only the built-in MSVDX image. During development the project
studied Intel's MSVDX firmware: it analysed the image statically and, through a
developer option since removed, ran it in place of ours for comparison. The image
was never part of the tree or a package
([vendor MSVDX firmware](docs/re/sources.md#vendor-msvdx-firmware)).

### Generated files

| Generated file | Input | Generator |
| --- | --- | --- |
| `kernel/engine/poulsback_mk_image.h` | Microkernel sources | `tools/check-mk.py --write-manifest` |
| `kernel/video/poulsback_msvdx_fw_image.h` | MSVDX firmware sources | `tools/check-msvdx-fw.py --write` |
| `src/video/msvdx_vlc_vc1_codes.{c,h}` | VC-1 codebook data in `src/video/vc1-vlc/`, restated from SMPTE ST 421 | `tools/vc1-vlc-gen.py` (`make vc1-vlc`) |
| SVGs in `assets/logo/` | `layout.json`, `lettering.json` | `tools/render-logo.py` |
| GLAD loaders in the benchmarks | Upstream GLAD generator | See [Notices](NOTICES.md#benchmark-tools) |

Captured Xorg/Mesa shader sources keep their upstream terms; a capture tool's
licence does not relicense its output ([generated sources](NOTICES.md#generated-sources)).
The [tools index](docs/development/tools.md) links every Python file under `tools/`.

## How the hardware was learned

More than half of the claims in the [register](docs/re/register.md) rest on
measurements on the author's own lab machines
([Devices](docs/devices/index.md)): [Sony VAIO P](docs/devices/umpc/sony-vaio-p-gen-2.md)
netbooks, a [Dell Inspiron 1210](docs/devices/netbooks/dell-inspiron-1210.md) and a
[Fujitsu LOOX U/C50N](docs/devices/umpc/fujitsu-loox-u-c50n.md) with GMA 500
(Poulsbo), and a [Fujitsu STYLISTIC Q550](docs/devices/tablets/fujitsu-stylistic-q550.md) tablet with
GMA 600 (Oak Trail). The measurements on GMA 3600 (Cedar Trail) come from two
[Fujitsu STYLISTIC Q552](docs/devices/tablets/fujitsu-stylistic-q552.md) tablets that were made
available for tests, in the [remote lab](docs/devices/index.md#remote-lab).
Most of the hardware behaviour the driver relies on was
checked on these devices — PCI and MMIO activity, register changes, rendered
images, decoded frames and timing — and tested again, often many times and on
more than one board. Where a fact rests on public source or on another driver's behaviour alone, its
class in the register says so. Open questions stay marked as
hypotheses in the register.

Public documentation and open source fill in much of the rest; the main ones, each
with its licence, are listed in the [open reference sources](docs/re/sources.md#open-reference-sources):

| Source | How it is used | Class |
| --- | --- | --- |
| Our own device traces and experiments | PCI and MMIO activity, register changes and measured results on the project's machines | T |
| Linux gma500, pinned Mesa, X.Org, libva, the OpenGL registry | Read as independently inspectable source and specification | S |
| PSB 4.41 kernel source | Read to follow normal-success resource lifetime | S |
| AOSP `psb_video` source and Intel's GPL kernel drivers for later Atom platforms | MSVDX command fields and reset sequences, and the VA-API codecs' register packing and command order, kept distinct from our validation | S |
| Intel's GPL kernel driver for Cedar Trail | SGX545 register names, errata and reset order; display, power and MSVDX sequences | S |
| Datasheets, standards and manuals ([public documents](docs/reference/public-documents.md)), among them the Meta HTP GP instruction set manual | Chipset facts, codec tables and the MiniM encodings for the MSVDX firmware | S |

The behaviour of other drivers for the same chips was studied as well, in their
source, by static analysis and on the same devices, to learn what the hardware
accepts (in the [register](docs/re/register.md), class S for public source and
class B for the rest). Such an observation
only explains that driver's path; the corresponding Poulsback path is then
checked on our devices ([checking a claim](docs/re/methods.md#checking-a-hardware-claim)).
[Source profiles](docs/re/sources.md) describe the inputs in detail.

The vendor driver studied most is Intel's EMGD: the Linux 1.8 release was read as
source, reverse engineered and traced on our Poulsbo boards; the 1.13 and 1.18 kernel
sources were read; the Windows releases were analysed statically.
[EMGD versions and their use](docs/re/sources.md#emgd-versions-and-their-use) lists the
versions the reference cites and their use. The main other vendor material is listed with its
licence and use in [other vendor material](docs/re/sources.md#other-vendor-material):

| Material | Licence | How it was used | Class |
| --- | --- | --- | --- |
| Intel EMGD for Linux 1.8, 1.13 and 1.18 | Kernel source MIT (some files dual MIT/GPL); userspace binaries proprietary | Source reading; reverse engineering and runtime traces of 1.8 on our Poulsbo boards | S, B |
| Intel Windows GMA 500 and GMA 600 drivers (EMGD, retail, Fujitsu's Q550 package) | Proprietary | Static analysis and comparison; we did not run the drivers (for the firmware inside them see the Intel MSVDX firmware row) | B |
| Intel's closed GMA 3600 drivers for Windows 7 and Linux | Proprietary | Static analysis and comparison; we did not run the drivers | B |
| The Ubuntu 10.04 PSB stack | Kernel source GPL-2.0-only; userspace and firmware proprietary | Source reading; runtime traces on our Poulsbo boards | S, B |
| Android system images of the Cisco Cius and one other tablet | Proprietary | Static analysis of the Lincroft graphics driver; we did not run them | B |
| Intel MSVDX firmware (from the Windows drivers; earlier the PSB firmware package) | Proprietary | Static analysis, to learn the behaviour the decoder and the host need; run under Poulsback on our machines for comparison through a developer option, since removed ([vendor MSVDX firmware](docs/re/sources.md#vendor-msvdx-firmware)) | B |
| BIOS, VBIOS, ACPI and register dumps, from our machines and from users | Vendor firmware; recorded device state | Static inspection of panel, backlight and board configuration | T, B |

What the project does not do, as the
[attribution and implementation boundaries](docs/re/sources.md#attribution-and-implementation-boundaries)
state:

- To our knowledge no vendor driver code, source or binary, is copied into
  Poulsback. The project's own files express the recorded behaviour in their
  own code and structure. Register values, field layouts, message formats and
  hardware sequences that the hardware or a firmware interface dictates are
  necessarily the same as in other drivers. Some files follow parts of open
  MIT-licensed code and keep its notice: `src/xorg/poulsback_display.c`
  (xf86-video-modesetting), `kernel/display/poulsback_hdmi.c`,
  `kernel/display/poulsback_display_gate.c` and
  `kernel/integration/poulsback_sleep.c` (Linux gma500), and the VA-API
  driver's `src/va/codec_*.c` and `src/video/msvdx_cmd.c` (AOSP `psb_video`), as [NOTICES](NOTICES.md#source-and-build-boundaries) lists.
  `kernel/engine/poulsback_sgx.c` (`psb_drv.c`, `psb_irq.c`),
  `kernel/display/poulsback_atomic.c` (`psb_intel_display.c`, `gma_display.c`),
  `kernel/display/poulsback_lvds.c` (`psb_intel_lvds.c`),
  `kernel/display/poulsback_acpi_backlight.c` (`backlight.c`),
  `kernel/display/poulsback_lid.c` (`psb_lid.c`),
  `kernel/display/poulsback_connector.c` (`gma_display.c`),
  `kernel/integration/poulsback_irq.c` (`psb_irq.c`),
  `kernel/gem/poulsback_gem_object.c` (`gem.c`),
  `kernel/integration/poulsback_engine_power.c` (`psb_drv.c`),
  `kernel/integration/poulsback_chip_power.c` (`oaktrail_device.c`) and
  `kernel/integration/poulsback_tunnel_creek.c` (`oaktrail_crtc.c`,
  `oaktrail_device.c`, `gtt.c`), each with
  its header, follow the Linux gma500 files named beside them, keep their
  notices and stay GPL-2.0-only. The changed copy of
  gma500 in `kernel/gma500/` and the changes to Mesa and other upstream programs
  stay under the licences of their upstream files.
- Closed comparison material stays outside the build and the public tree, and
  no Poulsback package contains any of it. Normal builds and tests never run vendor binaries
  ([boundaries](AGENTS.md#boundaries)), and ordinary CPU builds need no vendor
  binary. Vendor drivers ran on their own systems, for traces, and vendor MSVDX
  firmware ran under Poulsback for the comparison described above.
- Device captures, firmware or ROM bytes and analysis databases are kept
  separately from the public reference
  ([provenance and scope](docs/re/sources.md#provenance-and-scope)).

## How a hardware fact is recorded

Each main hardware fact has a stable claim ID, such as `HW-ADDR-001`, in the
[hardware register](docs/re/register.md), which has
[a second page](docs/re/register-sgx545.md) for the SGX545 and Cedarview. The register row
carries the ID, an anchor, its evidence classes and a link to the owner page that explains
the conditions, units and limits.

| Class | Meaning ([methods](docs/re/methods.md#evidence-classes)) |
| --- | --- |
| T | A device trace we collected or an experiment we ran, scoped to its hardware, software and workload |
| S | A public specification, open source, or a host fixture checking our open implementation |
| B | Behaviour observed in a matched vendor driver, its firmware or captured bus activity |
| H | An unresolved mechanism, with an observation that can distinguish it from an alternative |

Inspection of public source is S; behaviour observed in another driver is B. An
unresolved cause the driver's work depends on gets a hypothesis
entry with a testable prediction
([maintaining the register](docs/re/register.md#maintaining-this-reference)).

Provenance text lives in two places:

- the register, which links each ID to its page;
- the owner pages, whose "How we know this" sections cite claim IDs, for
  example in the [microkernel](docs/hardware/microkernel.md#how-we-know-this)
  and [video firmware](docs/hardware/video-firmware.md#how-we-know-this) pages.

Source comments cite the claim IDs they rely on.

An address needs the component, its version and size, the address domain and the mapping
to bytes ([address domains](docs/re/methods.md#address-domains)).
Firmware carriers and extracted children keep separate identities
([firmware identity](docs/re/methods.md#firmware-identity)). Unresolved
contracts are listed in the [register](docs/re/register.md#unresolved-hardware-contracts).
When code or a contract changes, its owner page changes in the same commit
([documentation rules](AGENTS.md#documentation)).

## Independent implementation and publication

Most of Poulsback was written by its [project author](AUTHORS.md#project-contributors),
who also studied the hardware and other drivers and works with AI coding
assistants. Other parts were written by or together with contributors, among them
the joint driver for the SGX535 and the SGX545. The project therefore does not claim a clean room in the sense
of two separated teams. As a rule it works in two steps instead: the project records the observable behaviour,
its scope and the evidence behind it as a contract in the
[register](docs/re/register.md) or on its owner page, and a hypothesis names what
would test it; the implementation is written to that contract, in the project's
own structure and code. The order was not always strict: some facts were settled
while the code was being written and recorded afterwards. The publication rules
([publication](docs/re/publication.md)) exclude:

- vendor code;
- vendor instruction listings and memory dumps (unit tests hold some short
  observed command and PDS words as expected values);
- private vendor implementation layouts.

Names of registers, fields and instructions are labels for hardware facts. Many
are those of open kernel headers, and where a name was already in use elsewhere,
we often keep it.

Review compares the documentation with its evidence, and text checks look for
known prohibited forms. When a question about the origin of a particular form comes up,
we resolve it, or we do not present the form as independently established.
A published result must stand without private research files, name its source
class and stay within its observation ([publication](docs/re/methods.md#publication)).
Original device captures and analysis databases are held separately
([provenance and scope](docs/re/sources.md#provenance-and-scope)).

## Licences

[NOTICES](NOTICES.md) owns every licence statement below.

| Material | Terms |
| --- | --- |
| Project-owned material, including documentation, JSON/JSONL data, test shaders, build and configuration files | Root [MIT licence](LICENSE), unless a file says otherwise |
| Kernel implementation files and three CPU test files listed in NOTICES | `GPL-2.0-only`, as each file declares |
| UAPI headers under `include/uapi/poulsback/` | `MIT OR GPL-2.0-only`, recipient's choice |
| Linux, Mesa and other external sources | Their own per-file licences and notices |
| `src/xorg/poulsback_display.c` | MIT, keeping the retained xf86-video-modesetting notice |
| `kernel/display/poulsback_hdmi.c` | MIT, keeping the retained Linux gma500 `oaktrail_hdmi.c` notice |
| `kernel/display/poulsback_display_gate.c`, `kernel/integration/poulsback_sleep.c` | MIT, keeping the retained Linux gma500 `power.c` notice |
| `src/va/codec_*.c`, `src/video/msvdx_cmd.c` | MIT, keeping the retained AOSP `psb_video` notice |
| Debian kernel configuration | GPL-2.0, the terms of Debian's `debian/` files |
| Benchmark third-party sources | Their original terms (GPL-3.0-or-later for glmark2, X11-style, MIT and GPL-2.0-or-later contributions, GLAD and Khronos terms) |

File-level terms use SPDX headers. Project-authored code carries the header shown
in the [licensing rules](AGENTS.md#licensing); kernel files keep the identifier on
the first commentable line. The rules forbid relabelling third-party or
uncertain code as MIT. `LICENSES/` holds the full texts: [MIT](LICENSES/MIT.txt),
[GPL-2.0-only](LICENSES/GPL-2.0-only.txt), [GPL-2.0-or-later](LICENSES/GPL-2.0-or-later.txt), [GPL-3.0-or-later](LICENSES/GPL-3.0-or-later.txt),
[Apache-2.0](LICENSES/Apache-2.0.txt) and the
[Linux syscall note](LICENSES/Linux-syscall-note.txt). An SPDX identifier does
not replace a licence text that its terms require.

Combined binaries:

- The gma500-derived files and combined kernel modules keep the applicable
  GPL conditions; separable MIT files keep their grants.
  `MODULE_LICENSE("GPL")` is kernel metadata, not a source licence.
- The raster and video static libraries are MIT only. An executable's conditions
  depend on the objects actually linked into it, and external dependency notices
  still apply.
- Binary distributions carry the applicable licence and copyright information;
  source archives should keep file notices and licence texts
  ([redistribution](NOTICES.md#authorship-and-redistribution)).

Third-party firmware and binaries outside this tree keep their original terms.
The project does not distribute vendor firmware, vendor binaries, extracted
programs or BIOS and ROM payloads ([vendor material](NOTICES.md#vendor-material)).

## Contributions and credit

Contributors keep the rights they hold in their contributions. A contribution
preserves existing copyright and permission notices, adds new notices alongside
them and identifies the origin, version and licence of any adapted material.
Under [Contributing](CONTRIBUTING.md#authorship-licences-and-sources), the
submitter is responsible for the change and its verification.

- **Authorship:** maintainers preserve authorship and agreed coauthor credit;
  Git authorship and `Co-authored-by` trailers add detail where history is
  available ([Authors](AUTHORS.md#contribution-credit)).
- **Credit:** [AUTHORS](AUTHORS.md) records project credit with consent, and it
  supplements file-level notices without assigning ownership of every file.
  The project copyright notice names "ishad0w and the poulsback contributors".
- **Acknowledgements:** upstream authors and researchers are credited in
  [NOTICES](NOTICES.md#research-acknowledgements) and the affected files.
- **AI assistance:** the project author works with AI coding assistants,
  OpenAI Codex and Anthropic Claude, under the author's direction and review
  ([AI disclosure](README.md#ai-disclosure)). They helped write code, tests and
  documentation and analyse traces; the direction of the project and every merge
  are the author's. Contributors describe material AI assistance in their pull
  requests.

Missing credit or suspected notice removal can be reported to the maintainer
as described in [NOTICES](NOTICES.md#authorship-and-redistribution).

## Name and logo

The poulsback name, wordmark and cube logo identify the upstream project. The
logo assets are covered by the root MIT licence, and the
[name and logo policy](TRADEMARK.md) adds no condition to it: it addresses
representation of origin and endorsement. Truthful references, unchanged
redistribution and clearly identified distribution builds may use the name when
the origin is clear and the applicable licences are met;
independent forks are asked to use their own identity and not imply upstream
endorsement.

## How to check

Run these from the repository root. [Tests](docs/development/tests.md#run-checks)
lists their dependencies; `make fetch-check-inputs` prepares the locked inputs.

| What it checks | Command |
| --- | --- |
| Documentation links, anchors, README reachability, MAP and tool coverage | `python3 -I -B tools/check-project.py check` |
| The checker's own rules | `python3 -I -B -m unittest discover -s tests/project -p 'test_project.py'` |
| Markdown style | `npx --yes markdownlint-cli2@0.23.3 '**/*.md'` |
| Microkernel image against its sources, manifest and header | `python3 -I -B tools/check-mk.py` |
| MSVDX firmware images against their sources, manifest and header | `python3 -I -B tools/check-msvdx-fw.py` |
| VC-1 codebooks against the checked-in tables | `python3 -I -B tools/vc1-vlc-gen.py --check` |
| Logo SVGs against their geometry data | `python3 -I -B tools/render-logo.py --check` |
| Upstream Linux archive and its signature | `python3 -I -B tools/fetch-kernel.py --output build/linux-fetch` |
| All CPU checks, including both firmware checks | `make check` |

The firmware checks are part of `make check` as `make check-mk` and
`make check-msvdx-fw`. The project checker does not judge hardware claims or
external links; those need review against the [register](docs/re/register.md)
and the [methods](docs/re/methods.md#checking-a-hardware-claim). SPDX identifiers
follow the [licensing convention](AGENTS.md#licensing).
