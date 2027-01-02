# Tools

Use this index to choose an entry point. [Building](building.md) owns dependency versions and
complete build recipes; [Tests](tests.md) owns fixture selection and result interpretation.

Run commands from the repository root. This shows a tool's current options:

```sh
python3 -I -B tools/NAME.py --help
```

## Sources and builds

The kernel fetcher downloads only when explicitly invoked. Builders create artifacts;
they do not install packages, load a module or start a graphics session. Kernel
builds require a fresh output outside their source/dependency trees.

The CPU builder may reuse its managed output, including the default
`build/userspace`; it reruns tests after dependency-checked object reuse. See
[CPU libraries](building.md#cpu-libraries) for that output contract.

| Tool | Inputs and purpose | Output |
| --- | --- | --- |
| [check-inputs.py](../../tools/check-inputs.py) | Repository source locks and optional input directory; `--series` takes another [kernel series](building.md#kernel-series)' source; `release` also fetches the XLibre and application archives of the release lock and the Meson wheel | Pinned archives, verified Linux fixture sources and the locked libva release's headers for the standard checks; with `release`, the verified Meson tree that `packaging/build.py --meson` takes |
| [fetch-kernel.py](../../tools/fetch-kernel.py) | Repository Linux source lock and a new `--output` directory; `--inputs DIR` reads a stored archive, `--extract` also unpacks the pristine sources, `--series` names a [kernel series](building.md#kernel-series) | Verified upstream Linux archive and detached signature |
| [build-userspace.py](../../tools/build-userspace.py) | Required `--build-target host` or `i686`; optional `--component`, `--flavor`, `--cc` and `--libva-include` (other libva headers for `poulsback-va` and `video-decode`); shares matching GNU objects in the selected output | Built fixtures, fresh results of each flavor (strict and UBSAN by default, `asan` on request), command logs and phase timings |
| [check-userspace.py](../../tools/check-userspace.py) | Output directory for the concurrent strict and UBSAN host suites; optional libva include directory for a third, VA-only build | One report and cache per flavor, and one for the VA suite against the given headers; all required |
| [build-kernel.py](../../tools/build-kernel.py) | `--inputs` signed archive directory and a new `--output` directory; optional `--jobs` and `--series` ([kernel series](building.md#kernel-series)); `--selfcheck` builds a probe module that keeps `POULSBACK_SELFCHECK` (never a product build); `--no-module-version` leaves the commit out of the module ([module version](building.md#module-version)) | Bootable i686 kernel, `poulsback.ko`, build report and stack bounds. See [Building](building.md#kernel-dependencies). |
| [build-va.py](../../tools/build-va.py) | `--output` directory, `--raster-lib` (the same tree's Mesa `libpoulsback.a`, which `vaPutSurface`'s 3D draw and VPP link) and optional `--cc`; builds the standalone VA-API 1.x backend (`make build-va RASTER_LIB=…`). The draw is always built in (the host VA suite links test stubs of its four entries) | `poulsback_drv_video.so` exporting only the libva driver init entry points |
| [vc1-vlc-gen.py](../../tools/vc1-vlc-gen.py) | Optional `--check` and `--data`; reads the VC-1 codebook files in `src/video/vc1-vlc/` (`make vc1-vlc`) | Checks every codebook (count, key set, prefix-free, Kraft sum, lengths, symbols) and writes or compares `src/video/msvdx_vlc_vc1_codes.{c,h}` |

For example, after installing the build dependencies, a focused library check is:

```sh
python3 -I -B tools/build-userspace.py --build-target host \
  --component use-encode --output /path/to/new/use-encode-check
```

Use `--help` to select a supported component rather than treating a filename as
a component ID. The [kernel](building.md#kernel-dependencies) and
[Mesa](building.md#mesa) sections show the full dependency
chain.

The [package builder](../../packaging/build.py) invokes the tracked
[Mesa](../../packaging/tools/build-mesa.sh) and [DDX](../../packaging/tools/build-ddx.py) build
helpers against the locked sources and the selected target SDK. See [Building](building.md#mesa) for
those inputs and runtime layouts.

`make check-gallium` builds and runs the [Gallium fixtures](tests.md#gallium-fixtures) under
AddressSanitizer and counts the [price of a plain draw](tests.md#price-of-a-plain-draw).

## Kernel checks

The commands below compile and execute selected Linux function bodies with
CPU models. They neither load a module nor access a physical device. There is
no detached QEMU fixture module or product GPU runner in `tools/`.

| Tool | Inputs and behavior | Procedure |
| --- | --- | --- |
| [check-display-gtt.py](../../tools/check-display-gtt.py) | The display GTT and resume bodies on RAM/PCI models, optional `--series`, `--i386` | [Display fixtures](tests.md#display-fixtures) |
| [check-display-modeset.py](../../tools/check-display-modeset.py) | The display bodies and atomic commit on an MMIO model, log equal to the golden sequence, optional `--series`, `--i386`, `--update-golden` | [Kernel host tests](../../tests/kernel/README.md) |
| [check-gem-policy.py](../../tools/check-gem-policy.py) | Staged `--kernel-build`; actual GEM entrypoint bodies with CPU policy models | [Kernel fixtures](../../tests/kernel/README.md#separate-checks-on-the-display-sources) |

## Repository tools

[style.py](../../tools/style.py) backs `make lint`, `make format`, `make format-check`,
`make check-format`, `make check-shell` and `make check-actions`.
It selects explicit `FILES`, staged sources or, for the two check targets, every source of ours
(`--all`), checks pinned developer-tool versions and never installs anything. Only `format` writes
selected source files; see [formatting](building.md#source-formatting). It performs no driver
build or device operation.

| Tool | Behavior and output |
| --- | --- |
| [pr-title.py](../../tools/pr-title.py) | `check TITLE` judges a pull request title against the paths changed since `--base` (default `origin/main`) and prints its labels. `ci` labels and judges the pull request of a GitHub event, from the [workflow](../../.github/workflows/pr-title.yml). `labels OWNER/NAME` creates or updates a repository's labels: run it once before the workflow is used there, and after changing the areas, GPU cores or types. All read [areas.json](../../.github/areas.json); see [titles](../../CONTRIBUTING.md#pull-request-titles). |
| [check-project.py](../../tools/check-project.py) | `check` validates local links and anchors, reachability from the README, [MAP](../../MAP.md) and tool coverage, the device pages, commit hashes in the documentation, the GPL file list in [NOTICES](../../NOTICES.md) and QC-stale against the debt list, and refuses a patch that [changes a file of ours](tests.md#documentation-checks). It neither rewrites Markdown nor evaluates run results. |
| [check-mk.py](../../tools/check-mk.py) | Builds the resident microkernel image of each core from the USSE (`.use`) and PDS (`.pds`) sources under `kernel/engine/mk/`, verifies canonical decode round-trip, PDS routes, wait budgets, the USE cache-line rule, the branches per instruction pair and the scratch page words the source names against the driver's struct, checks lengths and SHA-256 digests against `kernel/engine/mk/manifest.json`, and verifies `kernel/engine/poulsback_mk_image.h` matches the image (`make check-mk` / `make check`); `--write-manifest` regenerates both ([workflow](../hardware/microkernel.md#developer-workflow)) |
| [check-msvdx-fw.py](../../tools/check-msvdx-fw.py) | Builds and verifies both variants of our MSVDX (MTX) firmware from `kernel/video/fw/` (`make check-msvdx-fw` / `make check`); see [the MSVDX firmware checker](#the-msvdx-firmware-checker) and the [workflow](../hardware/video-firmware.md#developer-workflow) |
| [quality.py](../../tools/quality.py) | `check` runs the [quality gates](tests.md#quality-gates); `reach` checks product links and LTO in the i686 build environment; `gallium` builds and runs the [Gallium fixtures](tests.md#gallium-fixtures), then counts the [price of a plain draw](tests.md#price-of-a-plain-draw) (`make check-gallium`); `series` builds the module on [another kernel series](tests.md#other-kernel-series), with `--arch x86_64` for that architecture (`make check-series`). See [the quality tool](#the-quality-tool). |
| [coverage.py](../../tools/coverage.py) | `check` runs the reach gates and accounts for the host suites and the [Gallium fixtures](tests.md#gallium-fixtures) under gcov, the display fixtures included. Line coverage is reported. The gate's limits are listed under [quality gates](tests.md#quality-gates). |
| [ci/check-image.sh](../../tools/ci/check-image.sh) | Builds the Debian 12 image that `make check` and `make check-series` run in on GitHub, as `poulsback-check` or the tag given, for `i686` or the architecture given after it; needs Docker ([Checks on GitHub](tests.md#checks-on-github)). |
| [ci/free-disk.sh](../../tools/ci/free-disk.sh) | Frees the disk of a GitHub-hosted runner before a packages build; does nothing on any other machine ([Packages on GitHub](building.md#packages-on-github)). |
| [ci/plan.py](../../tools/ci/plan.py) | Plans a [packages run](building.md#packages-on-github) as GitHub output lines: the target and kernel series matrix of the release lock, each architecture's kernel, the commit time as the shared build epoch, the release id, the registry (`--registry`, lowercased) and the targets whose [build images](../../packaging/images/images.py) are missing there (`--offline` skips that query; the kernel's Debian 12 images are always among those checked). `--targets` limits a run to a comma-separated subset of the enabled targets. |
| [ci/release.py](../../tools/ci/release.py) | Closes a packages run: `release-linux-SERIES.json` for the targets that built, `SHA256SUMS` over the release, one copy of each corresponding-source archive and a Markdown table of the targets with their lint and install result. Exits 1 when a planned target did not build, a built one failed its checks, or the archive of a built target's kernel, graphics or application sources is missing or not named in its manifest. |
| [pre-commit](../../tools/pre-commit) | The [pre-commit hook](tests.md#pre-commit-hook): `make check` on the exported index. |
| [prune-check-cache.py](../../tools/prune-check-cache.py) | Run by the pre-commit hook under its lock: removes the host suites' build runs older than an hour, except the newest, and the objects older than an hour that no kept run's report names. |
| [mkdocs_site_links.py](../../tools/mkdocs_site_links.py) | MkDocs hook for the documentation site: keeps links between pages under `docs/` on the site (links to other repository files still go to the repository), renders GitHub alerts as coloured admonitions ([warnings](building.md#source-formatting)), lets diagram boxes grow with their labels and serves the [logo](../../assets/logo/README.md) as the favicon, in the header and on the home page. |
| [render-logo.py](../../tools/render-logo.py) | Generates SVG assets; `--with-png` needs the optional rasterizer. `--check` compares existing assets. See [Logo rendering](../../assets/logo/README.md). |

```sh
python3 -I -B tools/check-project.py check
```

The project checker scans source content, including new files not yet in Git. It prunes root
build/output, local environment and cache directories before walking them, and excludes generated
files listed in `.gitignore`. Nested source directories named `build` remain included.

The same selection works in a release archive without `.git`; links and symlinks in selected content
still receive their normal checks.

The one symlink allowed is the root `CLAUDE.md` pointing at `AGENTS.md` (Claude Code's name for the
agent guide); any other is refused.

### The MSVDX firmware checker

`check-msvdx-fw.py` builds both variants of the firmware and:

- verifies decode/re-encode round-trip, the code and data windows and safety rule S1;
- checks lengths and SHA-256 digests against `kernel/video/fw/manifest.json`;
- verifies `kernel/video/poulsback_msvdx_fw_image.h`.

Safety rule S1:

- no register store into the MMU or another host-owned block;
- constant addresses except four named computed paths: the to-host ring, the S2-guarded host
  register write, and the register context's save and restore;
- exactly one interrupt-status store, of one constant;
- TXMASKI the only core-register write.

Options:

- `--write` regenerates the manifest and header (`--variant failed` generates the negative-test
  header).
- `--map` writes the symbol map.
- `--raw-text FILE [--raw-data FILE --data-base ADDR]` runs rule S1 alone on another image. It exits
  1 when a store into a host-owned block resolves or any store stays at a computed address, 2 when
  only units outside our subset leave it open, 3 on a tool error.

### The quality tool

`check` and `reach` of `quality.py` both build the module gate: the module against the locked Linux
tree after `modules_prepare`, cached in the build directory by its inputs.

- `check --kernel full` builds the whole kernel instead (`make check-kernel`).
- `check --kernel no` builds no module (the files it compiles are then not judged).
- `reach` refuses `--kernel`.
- `--gates` runs a comma-separated subset.
- `--keep DIR` keeps the build outputs in a new directory.
- `--hits` prints findings.
- `series --series SERIES` builds the module as the gate does against one
  [kernel series](building.md#kernel-series), without the gates (`make check-series` runs it for
  each).
- `ratchet` compares the debt list with a base commit.
- `reconcile` (`make reconcile`) repairs the debt list after a merge
  ([merging the list](tests.md#merging-the-list)).

`check`, `reach` and `gallium` share one configured locked-Mesa tree in the build directory's
`gallium/`, keyed by the Mesa and Wayland archives, the patch series, the options and the compiler
and link flags. A reused tree takes the overlay's changed files and loses the ones it no longer has.

## Shared helper modules

Entry points import these files. Some also have a command line of their own.

| Module | Responsibility and caller |
| --- | --- |
| [build_targets.py](../../tools/build_targets.py) | The list of architectures (i686 and x86_64) with what the builds, checks and packages know of each: CPU flags, library directory, ELF/ABI checks and compiler guard (CPU, float unit and copy lowering); `POULSBACK_ARCH` selects the one of a user-space build; [Building](building.md#build-targets-and-compatibility) owns commands and support boundaries |
| [kernel_paths.py](../../tools/kernel_paths.py) | The one list of kernel paths (`kernel/`, `include/uapi/`, the `src/` files the module compiles and the kernel builder, `kernel_source.py`, `build_targets.py` and `kernel_config.py`); `staged` decides the pre-commit hook's module gate and `changed` that of `make check` (`KERNEL=auto`) from the changes against the merge base with main; both print `yes` also when the paths are unknown |
| [kernel_config.py](../../tools/kernel_config.py) | Resolves a kernel series' configuration for an architecture in its Linux tree (Debian base and the project's fragments through `merge_config.sh -m` and `olddefconfig`) and stops on a fragment value that did not take, a missing kept hardening option or a result other than the checked-in one (where the series has one); run by `build-kernel.sh`, imported by the module gate ([Building](building.md#kernel-configuration)) |
| [kernel_source.py](../../tools/kernel_source.py) | Locked upstream archive retrieval and verification, the patch that only x86_64 needs, the kernel builds' `make` prefix and environment and the HTTPS download `check-inputs.py` uses, shared by the project kernel and its packaging recipes |
| [kernel_fixture.py](../../tools/kernel_fixture.py) | What the host fixtures on the display sources share (`check-display-gtt.py`, `check-display-modeset.py`, `check-gem-policy.py`): file pins and records, the bounded child command, `kernel/gma500/` as one kernel series compiles it and the one C item extractor |
| [fs_pins.py](../../tools/fs_pins.py) | The `fs-pins` quality gate's half imported by `quality.py check`: runs the `poulsback-fs-nir` fixture (declared in `src/gallium/mesa/poulsback/tests/meson.build`, built in the gate's Mesa tree) on the `tests/compiler` shaders and on random integer arithmetic ([gate](tests.md#quality-gates)) |
| [draw_price.py](../../tools/draw_price.py) | The last step of `quality.py gallium`, imported by it: runs the `poulsback-draw-price` fixture under callgrind and compares the instructions of a draw with [draw-price.txt](../../src/gallium/mesa/poulsback/tests/draw-price.txt) ([how](tests.md#price-of-a-plain-draw)) |
| [compiler_inputs.py](../../tools/compiler_inputs.py) | Reads compiler-produced dependency files and records stable lexical/resolved file identities for CPU object reuse; it executes no compiler or device operation itself |
| [sgx_isa.py](../../tools/sgx_isa.py) | What differs between the SGX cores' instruction sets, one record per core; imported by the four modules below and `check-mk.py` |
| [usse_assemble.py](../../tools/usse_assemble.py) | USSE mnemonic assembler imported by `check-mk.py` ([syntax](../hardware/microkernel-isa.md#usse-syntax)) |
| [usse_decode.py](../../tools/usse_decode.py) | USSE instruction decoder imported by `usse_assemble.py` and `check-mk.py` |
| [pds_assemble.py](../../tools/pds_assemble.py) | PDS mnemonic assembler imported by `check-mk.py` ([syntax](../hardware/microkernel-isa.md#pds-syntax)) |
| [mtx_assemble.py](../../tools/mtx_assemble.py) | META MiniM assembler for the MSVDX MTX, imported by `check-msvdx-fw.py` ([syntax](../hardware/video-firmware-isa.md#syntax)) |
| [mtx_decode.py](../../tools/mtx_decode.py) | META MiniM instruction decoder for the MSVDX MTX, imported by `mtx_assemble.py` and `check-msvdx-fw.py` ([tools](../hardware/video-firmware-isa.md#tools)) |
| [pds_decode.py](../../tools/pds_decode.py) | PDS instruction decoder and route checker imported by `pds_assemble.py` and `check-mk.py` |

Keep this index current when adding or renaming a tool. The project checker
requires a link to every Python file under `tools/`; detailed flags remain in
each command's `--help`, and methods remain in their owning guide.
