# Tests

Use this guide for test commands, fixtures and capture procedures. Every check this
repository ships runs on a host without the target hardware; device procedures say what board
they need.

## What you can run

Every check below runs from a checkout on a Linux host; none needs a board unless it says so.

| What | Needs | Command |
| --- | --- | --- |
| [Documentation checks](#documentation-checks) | Python 3 | `python3 -I -B tools/check-project.py check` |
| Host suites, display fixtures, [Gallium fixtures](#gallium-fixtures) and [quality gates](#quality-gates) | the [build dependencies](building.md#cpu-libraries), `make fetch-check-inputs` and a native i386 build environment (the Gallium fixtures and the gates refuse a 64-bit compiler) | `make test`, `make check` |
| The host suites alone | the build dependencies and `make fetch-check-inputs`, on i386 or x86_64 | `make check-userspace` |
| Function coverage | the same as `make check`, with gcov | `make coverage` |
| The module for x86_64 | a native x86_64 build environment with the [kernel build dependencies](building.md#kernel-dependencies) and `make fetch-series` | [`make check-series ARCH=x86_64`](#other-kernel-series) |
| The Mesa package fixtures (`poulsback-glvnd-patch`, `poulsback-loader-refusal`) | the package build ([Building](building.md#mesa)) | run by every Mesa package build (on Alpine, which has no libglvnd, only the second) |
| [Kernel runtime](#kernel-runtime), [native 2D](#native-2d), [graphics APIs](#graphics-apis) and [video](#video) on hardware | a supported board with the built packages | the procedures below |

For individual command names and inputs, use the [tool index](tools.md).
The [standalone checks](#run-checks) use the files in this repository and the
declared build dependencies.

Names such as `2d-native.*`, `2d-x11.*`, `gles2`, `gl21` and `mpeg2.*` on this page label
requirements for hardware runs. The repository holds no case files or runner for them.

## Fixture locations

| Directory | Contents |
| --- | --- |
| `tests/unit/` | C and C++ component fixtures, independent references and Mesa bridges |
| `tests/project/` | Python regressions |
| `tests/kernel/` | [Kernel-contract fixtures, OS models and snapshot validators](../../tests/kernel/README.md) |
| `tests/device/` | Programs for a machine with the driver ([one picture on a machine](#one-picture-on-a-machine)) |
| `tests/compiler/` | GLSL input programs for compiler and frontend checks |
| `tests/vectors/` | [2D command](../../tests/vectors/2d-encoder/README.md), [MSVDX](../../tests/vectors/msvdx-video/README.md) and [decoded picture](../../tests/vectors/video-decode/README.md) vectors |

Mesa-internal fixtures are in the Gallium overlay's [tests/](../../src/gallium/mesa/poulsback/tests)
([Gallium fixtures](#gallium-fixtures)).

With the [CPU build dependencies](building.md#cpu-libraries) installed, run the project, tool and
userspace checks from the checkout root:

```sh
make check-project check-project-tests check-tool-tests check-userspace
```

For device execution, use the [kernel runtime](#kernel-runtime) procedure and
record the matching device and build. A host result supports the CPU scope.

## Selecting checks

Select tests from the changed contract and its callers, not from patch size.
A one-line address or lifetime change can affect every submission; a prose edit
does not require a new device run.

| Changed boundary | Minimum relevant checks |
| --- | --- |
| Documentation or navigation | [Documentation checks](#documentation-checks) preserve site navigation, source links and scopes. |
| An isolated codec or packet builder | Its strict/UBSAN suite, independent word/extent oracle and affected caller tests; include refused inputs and unchanged outputs on failure. |
| Mesa shader, draw or context behavior | Affected real Mesa/NIR fixtures and the downstream packet/transport tests, using the locked source/build pair. |
| UAPI, ownership, mappings, cache or completion | Affected kernel host suites, the module build, the image/PRIME/display callers that share the contract and a device run for the frame path. |
| Builders, input locks or test orchestration | Relevant Python regressions plus a representative actual build/run; compare input selection and collected test IDs, not just exit status. |

Before qualifying an integrated kernel/Mesa candidate, run the full CPU check and the applicable
i386 kernel, runtime and actual Mesa integration checks on that same candidate.

This checkpoint supplements focused checks; it does not replace the separate hardware cases or make
unrelated video/2D regressions optional when shared code changed.

Reuse a cached CPU result only when the complete relevant source/dependency closure, compiler,
options, fixture and oracle match. Record it as cached, with the original result identity; a
matching commit alone is insufficient.

A selected input list is not a complete compiler dependency manifest: a report of a checker's
selected inputs alone does not establish the complete Mesa/generated/system-header and toolchain
closure needed for cached evidence.

Parallel checks need separate output directories and a shared memory/job budget.
Serialize device experiments and retain a defined recovery procedure for the
selected machine.

### Documentation checks

Run these checks from the repository root.

The project checker validates source-tree links and anchors, README reachability, MAP and tool
coverage, device pages, stale names and the `GPL-2.0-only` list of `NOTICES.md` against the SPDX
lines. It also refuses commit hashes under `docs/`, a developer's home path, private keys and
credentials in any text file, and symlinks other than `CLAUDE.md`.

A patch changes only what another project wrote; a file of ours is changed itself. The checker
refuses a patch that names a file of this repository, a path in the driver's directory of the Mesa
tree, or one in the kernel's gma500 directory, which the module's sources replace:

```sh
python3 -I -B tools/check-project.py check
```

`test_project.py` exercises the checker's rules:

```sh
python3 -I -B -m unittest discover -s tests/project -p 'test_project.py'
```

This finds whitespace errors and conflict markers:

```sh
git diff --check
```

Markdown lint covers source style:

```sh
npx --yes markdownlint-cli2@0.23.3 '**/*.md'
```

Hardware claims and external links require separate review.

The site builds in a local virtual environment. Create it:

```sh
python3 -m venv build/docs-venv
```

Install the [pinned site dependencies](../../requirements-docs.txt):

```sh
build/docs-venv/bin/python -m pip install --only-binary :all: --require-hashes -r requirements-docs.txt
```

[requirements-docs.in](../../requirements-docs.in) names the packages the site asks for.
`requirements-docs.txt` is made from it and holds these packages and all they need, each with its
version and checksums; pip refuses a file with another checksum, and `--only-binary` keeps it from
running a package's build script. Where a package has no wheel for the computer, on 32-bit x86 for
example, leave `--only-binary :all:` out: that package's build script then runs. The site needs
Python 3.12 or newer. To change a version, edit `requirements-docs.in` and make the list anew with
[uv](https://docs.astral.sh/uv/):

```sh
uv pip compile --universal --python-version 3.12 --generate-hashes requirements-docs.in -o requirements-docs.txt
```

An existing list keeps its other versions; `--upgrade` renews them all.

The strict MkDocs build checks site configuration, navigation and page references:

```sh
build/docs-venv/bin/mkdocs build --strict
```

To preview changed diagrams and follow their links, run:

```sh
build/docs-venv/bin/mkdocs serve
```

Installing the pinned dependencies requires the packages to be available to pip. The first site
build also downloads the fonts and Mermaid, keeps them in `build/docs-privacy` and serves them from
the site itself, so a reader's browser asks no other host. Their licence texts are in
`assets/licences/`, which the site serves under `licences/`: when a dependency changes, check them
and the [notices](../../NOTICES.md#documentation-site).

The site and source-tree checks are both useful because they follow different references.

## Run checks

On Linux, install the [build dependencies](building.md#cpu-libraries) and prepare the locked Linux
archive and check-tool wheels. The Make targets restore the fixture sources and install the pinned
tools in a local virtual environment.

Run the checks from a standalone driver checkout:

```sh
make fetch-check-inputs
```

```sh
make test
```

```sh
make check
```

Optional: run only the C suites' UBSAN flavor:

```sh
make check-ubsan
```

This flavor also runs the C suites under AddressSanitizer, without its leak checks: a read past
the end of an allocation that returns plausible bytes fails no check of a suite's own. `fs-backend`,
the longest suite, takes more than twice its time under it and has UBSAN alone there. After a change
to the fragment compiler, run it with both:

```sh
make check-fs-backend-asan
```

The Makefile passes no `GIT_*` variable to its commands, and the
[pre-commit hook](#pre-commit-hook) unsets them before `make check`: git exports its repository
to the commands it runs (a hook, `rebase --exec`, `bisect run`), and a test's own temporary
repository or a gate's `git -C` would otherwise act on that one.

The CPU suite has a
600-second wall timeout with a 10-second kill grace; `make CPU_TIME_SCALE=N` multiplies it and the
per-command caps on a slow host. These are host safety
checks; they provide no GPU qualification.

- `make test` runs the Python regressions, locked Linux display fixtures, strict and UBSAN C suites,
  the [Gallium fixtures](#gallium-fixtures), and the microkernel and MSVDX firmware image checks.
- `make check` runs the same tests and adds documentation, formatting and
  [quality gates](#quality-gates).

The gates compile and inspect the Mesa archive and Xorg
DDX, and include the kernel module when the [module gate](#module-gate) selects it.

This runs the C suites alone:

```sh
python3 -I -B tools/build-userspace.py --build-target host
```

No vendor driver or firmware is executed. Explicit build targets and their
scopes are described in [Building](building.md#build-targets-and-compatibility).
Select target flags rather than `-march=native`.

This builds the [Gallium fixtures](#gallium-fixtures) in the locked Mesa tree and runs them; like
`make test` and `make check`, it needs a native i386 compiler:

```sh
make check-gallium
```

The [kernel host tests](../../tests/kernel/README.md) list the kernel suites in `make check` and the
separate checks on the display sources, which `make check` runs through the project tests.

Two targets run unittest discovery. Both are included in `make check`, together with the C suites:

- `make check-project-tests` over `tests/project/`;
- `make check-tool-tests` over `tests/unit/`: the CPU-builder and compiler-input regressions, and the
  resident microkernel's program on a model of memory and registers.

The CPU builder shares matching object configurations, but relinks and executes tests on every call;
see [object reuse](building.md#cpu-libraries). Its reports separate dependency preparation,
compilation, linking, tests and oracle time. This is build reuse, not reuse of a test verdict.

Use independent expected values, boundary inputs, failure injection and resource accounting. Retain
command, actual exit status, source/build identities and raw outputs with an explicit
[result scope](../architecture/index.md#result-scopes).

Device runs additionally retain [diagnostics](diagnostics.md), publication/completion/retirement
records and full output comparisons; screenshots supplement those records.

Expand normative API cases before execution. Report unsupported mandatory cases,
primary failures and cleanup failures separately. The procedures below define
each fixture's specific inputs and observations.

A fixture is a controlled test setup. An oracle supplies independently derived
expected results. A case adapter connects a frozen case family to an executable
test and checks its outputs and evidence.

### Script roots

The project tests run each script of a package as it ships, byte for byte and at its real path.
[script_root.py](../../tests/project/script_root.py) makes a directory with the few programs the
script needs, their libraries and the test's stand-ins in `/bin`; the test writes the files that the
script reads there, such as `/proc/cpuinfo` or `/boot`, and runs it with that directory as its root,
as root or as root of an unprivileged user namespace. No script takes a path or a root from a test,
so none has an override that an installed system would have to distrust.

The root has no mounts and no devices: `/dev/null` is an ordinary file, and `/proc` and `/sys` hold
what the test wrote. The [CPU libraries](building.md#cpu-libraries) section names what the host must
allow.

### Locate a failure

Keep a separate outcome for each boundary. A later successful step does not
erase an earlier failure, and a step that never ran is not a GPU failure.

| Boundary | Check first |
| --- | --- |
| Input selection | Original producer report, every selected span and dependency identity. Refusal here precedes compilation or submission. |
| Build or CPU execution | Actual child return status and its complete stdout/stderr, with the selected target and options. A wrapper exit alone is insufficient. |
| Device admission | Actual boot, loaded module/build identity, source snapshot and command outcome. A staged upload is not an executed test. |
| Publication and execution | Last attempted and completed action, frozen resource bindings, raw IRQ/fault observations and matching issued/seen/ACK/clear history. Preserve partial effects. |
| Visibility and image | Complete cached-read transcript, layouts, guards and the fixed full-image oracle. Report exact differing samples; do not fit a new oracle to the capture. |
| Release and presentation | Independent GPU retirement and display-last-use records. Correct pixels or a completion event alone do not authorize reuse. |
| Recovery | Last captured action, actual child outcome and the next boot identity. A partial stream stays partial; restored SSH alone does not explain the restart. |

The [diagnostics guide](diagnostics.md) owns capture fields and streams. On
UNKNOWN/HOLD, stop submissions and retain owners according to the selected
procedure. Keep image correctness, cleanup and recovery results separate.

### Display fixtures

The display GTT fixture compiles the complete GTT functions of `kernel/gma500/` and the actual
stolen-prefix and system-sleep callers against bounded RAM, PCI and I/O models:

```sh
python3 -I -B tools/check-display-gtt.py --i386 --output /path/to/new/display-gtt-check
```

Run this in an i386 build environment. Strict and UBSAN cases check:

- every active PTE for 128/256/512 MiB apertures;
- unchanged unused capacity;
- scratch/stolen separation;
- overflow and undersized mappings;
- PCI/map failures;
- Tunnel Creek's driver-owned table for a zero root (HW-TNC-005): the fill before the root,
  refusals before any write, a root that does not stick, no stolen memory, the firmware's words
  restored before the free, and other IDs unchanged.

The system-sleep cases cover:

- SCH, including MSI and legacy INTx isolation;
- the refusal of an Oak Trail board without checked power ports or with another memory layout
  before any hardware access;
- the [Q550](../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power) cycle with its port
  refusal and HOLD cases.

They also pair vblank off/on for either active CRTC despite stale legacy flags.

Its IRQ model checks restoration of owned ASLE enables without clearing pending status, leaves
absent owners and failed resume untouched, and keeps an MSVDX event raised while the handler
services the previous one latched for a second interrupt. Every source that a write enables in
`INT_ENABLE_R` must be open in `INT_MASK_R` already.

The SGX and MSVDX route changes write the interrupt registers only under the island lock, taken
before the mask lock, and the SGX power-off waits out a handler with neither held.

Source-bound display-access cases exercise awake and closed connector, ACPI and registered
I²C entry points, PM-owned transfer access, failure unwinding and live inaccessible-state HOLD,
including live BAR faults, cached IRQ sealing and the cursor fast path.

The source-bound vblank fixture covers:

- a timer disable during the IRQ seal;
- the count going on one line before the vblank starts, from the pipe's own HTOTAL and VBLANK, and on
  Tunnel Creek's pipe B alone past the pixel in that line at which its counter waits;
- a nonzero cached counter;
- replay only after live mapping validation;
- retained IRQ ownership on inaccessible HOLD.

The Oak Trail fixture runs the sleep bodies of `poulsback_chip_power.c` and
`oaktrail_device.c` against PCI, PUnit port, MMIO and panel models:

- admission by the ports read at load (the Q550/C must report its own);
- the port and island checks before and after S3;
- read-only capture;
- every register of pipe A, its panel and its palette back after the island lost them all, in the
  order PLL, mode, pipe, plane, surface;
- the bounded island and panel waits;
- all-ones status as unknown and no second graphics cut;
- Tunnel Creek's fuse clock (HW-TNC-003), LVDS port word over firmware words, sync polarities and
  panel depths, the unlock and power-down writes around each panel power target (HW-TNC-006), its
  arbitration (HW-TNC-007), and its setup: which device 3 it takes (HW-TNC-004), and with one the
  GMBUS after the BIOS readers, or a warning when it fails (HW-TNC-008).

Tunnel Creek's own display code runs in a fixture of its own
([`test_tunnel_creek.c`](../../tests/kernel/test_tunnel_creek.c)) against the registers of its two
display functions: the FIFO setup by the pipes that run, the LVDS port word from the panel's
polarities and depth, the outputs a load makes and the line for each it cannot make, and pipe B's mode
set and DPMS, with a PLL that locks late or never and an SDVO link that the firmware left unset.

The same fixture extracts the production typed geometry check and exercises 1024×600, 1360×768,
1366×768 and 1600×768 modes, including different valid padded pitches and the 128-byte-aligned row
in place of the console's pitch. It rejects changed visible dimensions, other or invalid strides
and mode bounds.

It compiles the pitch statements of gma500's console buffer, the DDX front and Mesa's linear stride
and joins them on those panels:

- a console that stolen memory forces down to 16 bpp stays a clean geometry refusal;
- at a width whose row is 64- but not 128-byte aligned (848, 1360, 1680) the DDX front and Mesa
  share the 128-byte row, which the geometry accepts in place of the console's pitch.

The console's stolen backing goes through the real resource call after both CRTCs' cursor pages, as
at load:

- 32 bpp needs the console beside them;
- one that fits stolen memory but not beside them gets no buffer up to Linux 6.18, and a 16 bpp one
  from 7.3 on;
- 16 bpp fails the same way below its own size beside them.

The display window goes through the real resource call at aperture bases `0xC0000000`,
`0xD0000000` and `0xF0000000` with 128 and 256 MiB apertures and five stolen prefixes, including
the refusal of a window that no longer fits.

The real LVDS power, prepare and commit bodies run on a register model for both PWM polarities:
DPMS and modesets bring back the duty in force.

The same command also runs:

- hibernation's transitions over the same sleep bodies, and the kernel that loads the image;
- driver unload and PCI shutdown: what stays while an engine, a decoder, a GEM object or an overlay
  holds the device;
- ASLE publication, teardown and backlight requests;
- the stop of pipes that a power cut left lit;
- Poulsbo's LVDS init with and without a panel mode, Oak Trail's over its DDC buses
  and Tunnel Creek's over the GPIO bus alone;
- the SDVO encoder's init with each of its steps failing in turn, its VGA detection and its HDMI detection in and out of a poll;
- a commit on each output of an SDVO device, with nothing detected, and after a detection on any other;
- the SDVO port's bus: a command and its answer on one hold, and a DDC transfer with its bus switch on one hold;
- the takeover of the firmware framebuffer, only after the SGX identity gate.

All of these display cases are CPU contract checks, not qualification of those physical panels.

The fixture uses the production bodies; it does not load a module. Its report retains source
hashes, actual child results and input stability. These checks establish CPU bounds and ordering,
not hardware quiescence or retirement.

These checks do not establish PTE/cache effects, last display fetch or GPU
retirement; the component registers no physical provider.

The display modeset fixture records the display path's register sequence, the gate
that the display's atomic internals keep:

```sh
python3 -I -B tools/check-display-modeset.py --output /path/to/new/display-modeset-check
```

It compiles the atomic check, commit and tail, CRTC `mode_set`, DPMS, `mode_set_base`,
cursor and LVDS encoder bodies against a display MMIO model. It drives them through 6.1's legacy
entries as atomic states and the atomic core's checks (restated in the fixture with their source
lines) and prints every register read and write, delay, vblank switch and pin, in order.

The golden is the legacy helpers'
sequence without the writes to objects no atomic state holds: per panel, three lines
in each of the eight mode sets (the two unused SDVO encoders' DPMS off and pipe A's
`DSPARB`) and two in the disable; the refused pipe A request writes nothing.

The scenarios run on both panels' recorded modes:

- a cold and warm native modeset;
- 1024×600, 800×600 and 640×480 through the panel fitter (plus scaled DPMS off/on keeping
  `PFIT_CONTROL` and `PIPEBSRC`);
- a base change and a format change;
- DPMS under the console and under a typed front;
- cursor save/restore and unchanged-position show on both pipes;
- a disable;
- the refused panel on pipe A;
- an oversized mode refusal (`> panel_fixed_mode`);
- a dithered panel.

Then, on the same modes, the typed path runs over a GTT and register model. The fixture compiles its
files in `kernel/display`, and those it needs from `kernel/memory`, `kernel/source`, `kernel/debug`
and the UAPI, whole; only their `#include` lines are left out, because the fixture's models stand in
for the headers. The scenarios are:

- a typed show (the owner, its window, page | 9 GTT words);
- a flip;
- a typed scaled show/flip/return;
- the console back with its original `DSPBASE`;
- both retirements (scratch words);
- the finish;
- a wider legacy framebuffer for `DSPSTRIDE`.

These also run in the fixture:

- legacy connector `get_modes`/`mode_valid`/`mode_fixup`/`atomic_check` checks;
- Oak Trail Pipe A `oaktrail_crtc_mode_set`/`oaktrail_lvds_mode_set` (`PFIT_CONTROL` LVDS
  preservation and non-LVDS clearing, the SDVO PLL's clock and pixel multiplier);
- Oak Trail's own CRTC table and register map from the Q550's cold-boot words (efifb 1024×768 stride
  4096, panel fitter on) through a native and an 800×600 commit: `DSPASTRIDE` follows the new
  framebuffer;
- a mode whose clock is too low for any PLL setting, which leaves the pipe and panel off until the next
  mode set (`atomic_refused_pll`);
- a mode set that the console's framebuffer does not cover, refused with nothing written by its size
  alone: for a typed show, for one under the console's owner and for the console's return
  (`atomic_uncovered_remode`);
- a cursor over its pipe's stop and start, on both pipes: hidden, moved, given a new image, left
  alone or shown, in the stopping commit or while the pipe is off (atomic and legacy request), with a
  TEST_ONLY commit or a sleep in between. The cursor is off before the pipe stops, nothing is written
  while it is off, and the pipe comes on without a cursor and then gets the plane's
  (`cursor_over_stop`). The sleep is simulated (its mark set, the registers cleared): the resume
  code does not run there;
- a cursor over a disable and the next mode set, and two pipes that go off and on together and apart
  (`cursor_disable_and_two_pipes`);
- Oak Trail's LVDS PLL clock per core clock with the panel mode it lists (HW-GMA600-010).

A primary plane is the lowest one, and only Oak Trail's pipe A has a rotation: 0 or 180 degrees
(`plane_property_checks`).

The panel connector's check (`lvds_connector_checks`) makes a mode set only for a changed scaling
value on an enabled CRTC in a scaled mode.

`scaling_property_checks` holds Poulsbo's `scaling mode` enum to exactly `Full` and `Full aspect`
(Center and None fail it) and Oak Trail's to `Full`, `Full aspect` and `Center` (None fails it).

Full aspect runs on both panels (`aspect_checks`):

- 640×480 and 800×600 get centred horizontal timings (on the Dell `HTOTAL 0x058a0429`,
  `HBLANK 0x05200495`, `HSYNC 0x04eb04cb`), the `LVDS` border bit (`0xc0008300`) and Full's
  `PFIT_CONTROL 0x80000660`;
- 1024×600 and 1280×720 (wider than the panel's aspect) get centred vertical timings (for 1280×720
  on the Dell `VTOTAL 0x033602cf`, `VBLANK 0x030e02f7`, `VSYNC 0x03060300`), with the same border
  bit and `PFIT_CONTROL` word;
- the native mode keeps Full's words, and Full again clears the border.

A picture one pixel narrower or one line shorter than the panel keeps Full; two pixels narrower or
two lines shorter centres within the total.

Strict and UBSAN logs must be byte-identical to
[`display-modeset.golden`](../../tests/kernel/display-modeset.golden); `--update-golden` rewrites
it, and a changed golden is a reviewed hardware change with its prediction. Of Tunnel Creek
(`4108`) the clocks of its pipe B, by the driver's own divisor search, the word and the wake of its
SDVO port, and the formats of its primary plane are tested here. Its other branches never run in the
recorded sequences, and their helpers fail if reached, so the golden stays the other IDs' sequence.

A second run of the same program covers [Cedarview](../internals/kernel/display.md#cedarview): the
panel native and scaled, every scaling mode on a 1280x800 panel (`cedarview_scaling`), its DPMS, VGA
beside it, HDMI on the second port, a clock that the PLL cannot make, and a PLL lock or pipe start
that fails once or twice. The model has the display sideband, and the test computes the clock back
from the PLL words. Its log,
[`display-modeset-cedarview.golden`](../../tests/kernel/display-modeset-cedarview.golden), is a
prediction from Linux's gma500, not a recording of a board.

Both fixtures compile the sources as a [kernel series](building.md#kernel-series) does, the
packaged one or `--series`; `make check` runs them for every series. The golden is one for all
series: the display registers get the same sequence on each.

The golden's `#` headings name every recorded scenario; the
[kernel fixture page](../../tests/kernel/README.md#separate-checks-on-the-display-sources)
describes the rest, among them the SDVO encoder, GEM export, mmap and fault, and the FIFO underrun
bit.

In the commit scenarios pipe A's SDVO encoder is a stand-in that records its DPMS calls. The
encoder's own mode set, restore and connector check run separately, over a model that records the
SDVO device's commands.

## Quality gates

The gates keep dead code, duplication and stale text from coming back. Their hits must match
[`quality-debts.txt`](../../quality-debts.txt) exactly:

- a hit missing there fails;
- a count above the list fails;
- an entry that no longer hits fails until it is deleted.

A count may only fall; lower it in the commit that lowers it.

The one waiver is a `clones` entry labelled `SAME-TEXT`, for the same text with a different meaning,
with a one-line reason saying why. It may be added or raised, an existing entry is never relabelled
to it, and `SAME-TEXT` stays on `open:` (it never closes).

`size` only reports: `check`
prints its hits, never fails on them, and
the list holds no `size` entry.

Every entry names the closure label that ends it, a kebab-case name of the work that removes it.
`open:` lists the labels an entry may name, and the list's header gives each a one-line meaning. A
label not on `open:` is refused.

The grammar also accepts a `closed:` line of finished labels, on which an entry fails; the list
keeps none, since git keeps that history.

A label is an identifier, not a reference to an external plan: the entry's reason must describe the
required change, and its component guide defines the applicable interface or integration boundary.

`--hits` prints the current hits in the list's format.

| Where | Command | Gates |
| --- | --- | --- |
| `make check` (every commit) | `tools/quality.py check`; QC-stale in `tools/check-project.py` | `sources`, `test-only`, `tools`, `static`, `warning`, `clones`, `core-names`, `size`, `size-literals`, `vendor-strings`, `fs-pins`, `stale` |
| `make check-reach` (integration checkpoints) | `tools/quality.py reach` | `dead`, `test-reach`, `never-runs` |
| `make coverage` (coverage checkpoints) | `tools/coverage.py check` | the reach gates and `coverage` |

| Gate | Fails on |
| --- | --- |
| `sources` | a file under `kernel/` or `src/` that no build list names and no built or tested file includes |
| `test-only` | a product file only test builds compile or include |
| `tools` | a file under `tools/` or `tests/` nothing uses ([details](#tools-gate)) |
| `static` | a global no other translation unit of any build references, that no Gallium fixture names and the VA driver does not [use](#what-the-va-driver-uses) |
| `warning` | `-Wmissing-prototypes`, `-Wmissing-declarations`, `-Wunused*` or `-Wshadow` in product files, in the module, the Mesa archive, the DDX and the strict host TUs (counted per file and flag) |
| `clones` | windows of 50 tokens equal after identifiers and literals are normalized, counted per file as maximal regions; constant tables are skipped ([details](#clones-gate)) |
| `core-names` | `sgx535` or `sgx545` in the code or an include of a product file that serves both [cores](../architecture/gpu-cores.md), counted per file; free are the files of one core, the tables that hold the cores side by side (`CORE_TABLES` in `tools/quality.py`), comments, strings and `sgx535_2d_` |
| `size` | never fails: `check` reports a product file over 1,500 lines or a function over 200 |
| `size-literals` | any unqualified hardware constant ([details](#size-literals-gate)) |
| `vendor-strings` | a C string literal in `kernel/`, `src/` or `include/` that names the vendor driver, one hit per literal; comments, tests and docs are outside it, and the list holds no `vendor-strings` entry |
| `fs-pins` | a shader in `tests/compiler/` whose run of the `poulsback-fs-nir` fixture fails: a difference from NIR, GLSL the fixture cannot take, a refusal it does not state, a misspelt statement, or a count outside the one a fragment shader states (`instructions-at-most N`, `instructions-at-least N`, `waits-at-most N`, `alpha-dead-saves-at-least N` or `compare-marks MARKED PLAIN`, [test_fs_nir.cpp](../../tests/unit/test_fs_nir.cpp)) or a vertex shader does (`vertex-instructions-at-most N`, `vertex-fetches-at-least N`); `reserved-constants N` compiles a fragment shader as for a draw that wants N more constant words; a pair of random integer arithmetic that differs from NIR or is refused ([details](#fs-pins-gate)) |
| `stale` | a `poulsback_`, `sgx_`, `sgx535_` or `sgx545_` name, in capitals too, in a comment, document or JSON file, or a `name()` in a C comment, that no code, string or file defines; a backticked driver path that does not exist (the RE book `docs/re/` is exempt from the path rule) |
| `dead` | a product function the real link drops: libgallium (the SDK's link line with this archive: members it never extracts count) and the DDX with `--gc-sections`, or a module function unreachable through relocations from the loader's sections (`.gnu.linkonce.this_module`, `__param`, tracepoints; metadata such as `__mcount_loc` lists code without calling it). A function the VA driver [uses](#what-the-va-driver-uses) counts as used: that driver is not linked here |
| `test-reach` | such a function a test names, or one a test-named such function reaches through the relocation graph (its hit names that caller, whose ENDS it takes) |
| `never-runs` | a function those links keep but an LTO link of the component from its roots drops: the product's constant arguments make it unreachable (functions are told apart by name and file, so statics of one name in two files are two) |
| `coverage` | a live product function (kept or [used](#what-the-va-driver-uses) by the VA driver, and not `never-runs`) that no host suite and no Gallium fixture executes (gcov; the display fixtures count too) |

### What the VA driver uses

The gates' links do not hold the VA driver, so `dead`, `static` and `coverage` look its uses up. It
uses a function or global that one of its C sources (the lists of `tools/build-va.py`) names in code
and that is defined in a file it links: one of these sources, a file they include, or, for a global,
a member of the Mesa archive. A name that only the defining source itself holds is no use, nor is a
word that happens to be the name of a function in any other file.

### Tools gate

`tools` fails on a file under `tools/` or `tests/` nothing uses:

- a tool that no make recipe, `AGENTS.md` command or configured runner executes and no used tool
  loads;
- a test whose runner (a build list, unittest discovery, a configured runner) is there but whose
  only subject (with what it includes) is unused tools or dead code;
- a module of the tests that no used test imports;
- data that no used code names.

A named directory that runs nothing (data, or headers an `-I` names) names its files; meson
`foreach` names count.

### Clones gate

A const data initialiser is skipped (hardware word and register tables): a file-scope or `static`
declaration with `const` before its `=` whose braces hold only:

- numeric, character and string literals;
- named constants and enumerators (identifiers not followed by `(`);
- designators (`.field =`, `[index] =`);
- commas, nested braces and grouping parentheses;
- the operators `|`, `&`, `<<`, `>>`, `+`, `-`, `~`, `*`.

An enum body that lists only enumerators is skipped the same way: it is a table of named constants.
It may hold names, `= value`, commas, the same operators and grouping parentheses, and no call,
macro invocation, `sizeof`, `?:`, comparison, `/`, `%`, `^`, `!` or pointer cast.

A window that overlaps one is not counted and the tokens either side are never joined.

Any of these makes the whole initialiser code:

- a call or macro invocation, `sizeof`, `?:`, comparison, `/`, `%`, `^`, `!`, a pointer cast, a
  compound literal, a statement keyword or a statement expression;
- a non-`const` table, a non-`static` block-scope array and statements that fill a table.

`const` counts when it stands outside every parenthesis of the declaration (a parameter or `sizeof`
operand of an earlier declarator does not make a later table const).

Known limit: the gate does not run the preprocessor, so a non-`static` block-scope const array after
an `#if`/`#else` whose arms both close a brace reads as file scope and is skipped like a table.
Likewise a `const` that qualifies only an earlier declarator of the same declaration
(`static int *const p = 0, t[] = {...};`) counts for the later table.

### Size-literals gate

Production `src/` width/height literal equalities retain their original rule.

In `kernel/`, `src/xorg/` and `src/gallium/`, panel/display dimensions, pitch/stride and named physical aperture/GTT/stolen fields also cover
`!=`, direct assignments and constant macros; fixed literal mapping arguments are checked too.
Members, indices, casts and either comparison order count. The checked panel mode width and pitch
(1280, 5120) are refused in any expression of those files, not only next to a dimension name. A
`DRM_MODE` row of a mode table is not: it names its mode.

The operator line must cite a real fact ID defined in [Hardware](../re/register.md); code review
confirms that the fact actually justifies the value.

Device-derived values, calculated pitch, hardware register masks/offsets and private SGX VA
constants are distinct from fixed device physical addresses. Zero unset/invalid values are not
device assumptions, nor in `src/gallium/` are values below 64, the smallest scanout pitch alignment
(a buffer's one row, a vertex stride).

The gate uses the existing production file scope: explicit `test_*` fixtures are excluded, and
meaningful constant assertions in them remain outside product scope. Assertions or
demonstration-shaped functions in product files remain subject to it. Comments, strings, arithmetic
expressions and dynamic dimension comparisons are not literal equality hits.

A fact citation identifies the hardware contract; review must still establish that it supports the
comparison.

The debt list holds no `size-literals` entry and `tools/quality.py` refuses one: no size-literal
debt is permitted, whatever a commit changes in the gate tools.

### Fs-pins gate

`fs-pins` fails when a shader of `tests/compiler/` differs from NIR, does not compile, link or lower
as GLSL, is refused, or has a count outside the bound its comment states. A shader that states
`refused-as REASON` has to be refused so, and a fragment shader that states `reserved-constants N`
has to leave N constant words for the draw. A statement that is misspelt, incomplete, repeated or of
the other stage fails as well. So does a run that compares too little: no value at all, or more than
half of the pixels or vertices with a NaN in NIR.

The gate builds the fixture (`poulsback-fs-nir`, declared in
`src/gallium/mesa/poulsback/tests/meson.build`) in its Mesa tree and
[fs_pins.py](../../tools/fs_pins.py) runs each fragment shader with a generated vertex shader,
and each vertex shader with the fragment shader of the same name. The list holds no `fs-pins`
entry.

The fixture has checks of its own, which need no shader of the list: of loops' bounds, spills, splits
and lowerings. The gate runs them once (`poulsback-fs-nir --checks`) and names them `self-checks`.

The fixture links the stage it runs for the NIR options of the driver's screen, so the passes that
the state tracker runs before the driver take part. The fragment program that NIR's values come from
is linked once more with its floors kept whole. An option that takes one apart, for a pass to regroup,
would otherwise change both sides alike.

The gate also runs 48 pairs of random integer arithmetic through both stages (`integer_pair` in
`fs_pins.py`, the same ones each time): sums, products, divisions and choices of truncated floats,
read as an index, compared and converted back. The fragment shader adds half of the vertex shader's
result, which keeps that alive through the link. A failure names the pair, `integers-SEED.frag` or
`.vert`, which the gate leaves in its output folder.

A vertex shader's run (`--vertex`) links the program a draw of `vec4` attributes takes, once for every
ten outputs NIR stores and once with the point size, and compares those outputs with NIR's. It draws
four random vertices at a time, once with all four valid and once with one to three invalid ones: a
fetch leaves an invalid instance's register as it was, and a branch such a register could turn is an
error of the model. Its textures are RGBA8 ones that the unit reads alone, and the LOD of a read is
not compared. To run it on any pair:

```sh
poulsback-fs-nir --vertex shader.vert shader.frag
```

It prints the counts of IR and linked instructions, fetches, temporaries and SA registers, or the
refusal.

Its limits:

- of a vertex shader's textures only RGBA8 ones that the unit reads alone are run;
- packed attributes, clamped colours and clip planes are not covered, nor whether a program that runs
  per instance had to;
- a vertex in which NIR computes a NaN is not compared; more than half of them is a failure;
- integer uniforms are 0 to 5, so a program that indexes a smaller array with one is undefined there
  and may differ.

### Gate builds

The builds run in the i386 build environment (on GitHub, the [check image](#checks-on-github)): the
module with Kbuild ([module gate](#module-gate)), the Mesa archive with Mesa's flags and the DDX,
all with `-ffunction-sections -fdata-sections -fno-inline` (without inlining, the section graph is
the source call graph) and the gate's warnings. The build fails, too, when a function that
`packaging/tools/mesa-order.ld` lists has no section and no source file names it
([building](building.md)).

`reach` adds `-O2 -flto -fno-inline -fno-ipa-icf` links of the archive (exporting only what
libgallium's other inputs reference) and of the DDX.

LTO folds constants it can see through calls, not arbitrary runtime state in structures. A function
can therefore survive LTO yet remain unexecuted; `coverage` detects that gap.

The DDX build also fails (`ddx: unloadable`) when the X server could not load the DDX linked once
more without `--gc-sections` (every archive member it pulls keeps all its references, as in a
runtime build). The causes are:

- a needed library other than libc, libm and libdrm;
- a strong undefined symbol that none of them exports and no Xorg SDK header names (weak references
  cannot fail a load and are not judged).

Two limits:

- The gate reads no Xorg server binary, so the server's side is every identifier in the SDK headers
  and a strong undefined symbol that shares a name with any of them passes.
- The check judges the gate's own archive and link. The runtime DDX has a separate build.

A tool of the check that fails (the second link, `nm`, `readelf`) is
reported as `ddx: load check: ... failed` with its stderr.

### Coverage

`make coverage` builds every host suite with gcov at `-O0`; only host execution counts.
Line coverage is printed (the [coverage reader](../../tools/coverage.py)'s `--report` writes
it per file), never ratcheted, so deleting tested dead code never fails.

It also runs the display fixtures under gcov, as the packaged kernel series compiles them:
`tools/check-display-modeset.py`, its logs equal to the golden files, and
`tools/check-display-gtt.py`. The functions they compile count by name for their source file; their
lines are not reported.

The [Gallium fixtures](#gallium-fixtures) and the shaders of the [fs-pins gate](#fs-pins-gate) run
under gcov too, built with `-fno-inline` in a Mesa tree of their own below `BUILD_DIR/gallium/`: gcov
does not list a function that was inlined away. Their executed functions count, their lines are not
reported. A child process that leaves by `_exit()` writes its counts first, there and in the host
suites.

The Xorg PreInit fixture links under coverage through stand-ins for the VT entry
and exit callbacks, which fail the fixture if PreInit ever calls them. The composite request
suite does the same with stand-ins for the region functions, which its cases never reach.

The list's `coverage` entries are what neither runs: most of the X driver's hooks (the screen's
start and end, the VT switch, DRI3 buffer sharing, EXA core drawing, the staged composites, the
sprite cursor) and the video drawing it calls in `src/raster/`, which run on a machine only; and the
functions of `kernel/gma500/` that no fixture runs yet (above all SDVO's), under `display-fixtures`.
A fixture that runs one deletes its entry.

A live function that no host suite or fixture can reach, or whose test would only repeat its text, may instead
be a named exclusion: `EXCLUDED` in `tools/coverage.py` lists them under their reasons.
The gate counts an exclusion that is no longer live, or that a suite
executes, as a hit, and refuses a coverage debt that names one, so the table cannot rot.
`tests/project/test_quality.py` names every exclusion again: a new one shows in two places.

`tests/project/test_quality.py` plants these, and each must fail its gate:

- a dead function;
- an unused global;
- a function only an LTO link proves dead;
- a clone;
- a stale comment;
- unbuilt files;
- an unused tool;
- an unexecuted function.

Oversized code is reported without failing, and only a `SAME-TEXT` clones entry may rise.

### Merging the list

`.gitattributes` merges `quality-debts.txt` line by line (`merge=union`), so two branches that edit
it never conflict there; a line one side deleted can come back. Then reconcile the list
(`tools/quality.py reconcile`):

```sh
make reconcile
```

This deletes the entries that no longer hit, lowers counts that fell and merges duplicates (coverage
entries only the last, as `make coverage` judges them). It never adds an entry or raises a count, so
the gates still judge the result, and a second run changes nothing.

Review the resulting list changes with the source changes that remove those hits.

### Module gate

`make check` with a kernel path changed, the hook in that case, `make check-reach` and
`make coverage` build the module, not the kernel.

The locked Linux archive, verified as for the kernel build, is configured from the locked base and
fragments with the project release name ([kernel configuration](building.md#kernel-configuration),
with its fragment checks) and prepared once with `make modules_prepare`.

That tree depends only on:

- the archive;
- the config inputs and their resolver;
- the release name;
- the toolchain (`gcc`, `make`, `cc1`, `as` and `ld` bytes).

The tree has Linux's own gma500 Kconfig, not the module's (which selects `DRM_SCHED`), so the
comparison with the resolved configuration belongs to the kernel build.

The tree is kept in the build directory (`linux-prepared-<series>-<architecture>-<digest>`)
under the digest of those inputs, the newest only of each series and architecture.

Each run:

1. stages the module sources as an external-module build does (`stage_module` of
   [build-kernel.py](../../tools/build-kernel.py));
2. adds the gate's flags;
3. builds them with `make M=`;
4. checks the stack bound;
5. refuses every compiler warning, in our files and in the kernel's, except `-Wshadow`, which the
   kernel's own headers have and the `warning` gate judges in our files, and the frame size, which
   the stack bound covers;
6. refuses a module that calls libgcc, such as `__udivdi3` for a 64-bit division: the kernel does
   not have it.

Without a vmlinux link, modpost warns that `Module.symvers` is missing; the gates judge the compiled
objects and the build log's diagnostics, which the full build produces the same way. Any other symbol
the kernel does not export therefore passes here: only the full build finds it.

This builds the full kernel (bzImage and every module) through `tools/build-kernel.py` with the same
flags:

```sh
make check-kernel
```

### Other kernel series

`make check` builds the packaged [series](building.md#kernel-series) only. After a change to `kernel/` or
to a UAPI header, check them all:

```sh
make fetch-series
make check-series
```

`SERIES="6.6 7.3"` names some of them. On each series it:

1. builds the module as the module gate does, with its stack bound and its refusal of warnings and
   of calls into libgcc; on i686 a second time with `-Os`, which a kernel with
   `CONFIG_CC_OPTIMIZE_FOR_SIZE` has and where GCC calls libgcc for more 64-bit divisions;
2. runs both [display fixtures](#display-fixtures) as that series compiles the sources.

`ARCH=x86_64` builds the x86_64 module instead, in a native x86_64 environment: from the same sources,
with [Debian's amd64 configuration](building.md#kernel-configuration) and the limits of the larger
kernel stack. The display fixtures then run as 64-bit programs. None of this is a run
on a 64-bit board:

```sh
make check-series ARCH=x86_64 SERIES=6.1
```

Each series keeps a prepared Linux tree of about 2 GB in the build directory.

The [kernel series workflow](../../.github/workflows/kernel-series.yml) runs the same for a pull
request that touches what the module or its checks are built from, one job for each series and
architecture. The packaged series on i686 is among them, as the check workflow does not build it with
`-Os`.

### Pre-commit hook

[`tools/pre-commit`](../../tools/pre-commit) runs `make check` on the staged tree, never the working
tree, which may contain unstaged edits: it exports the index to `build/precommit/tree` under a lock,
runs there and removes it.

Under the lock it first prunes the host suites' cache in that directory
([`tools/prune-check-cache.py`](../../tools/prune-check-cache.py)): build runs older than an hour,
except the newest, and objects older than an hour that no kept run's report names.

The hook also refuses a debt count that rises against `HEAD` or a new entry for an existing or new
label (`quality.py ratchet`). The exceptions:

- a `SAME-TEXT` clones entry may rise;
- a commit that changes the gates themselves may add the hits they newly find in files it leaves
  unchanged;
- an entry may move with its function: it must continue exactly one entry the commit removes, of the
  same gate and ENDS, whose name it equals or contains;
- a `clones` or `core-names` entry may move only with its file, whose tokens as the clones gate
  compares them are unchanged, and without a higher count;
- one new file may replace the `clones` entries of two or more removed files if its count does not
  pass their sum;
- once, when `kernel/gma500/` replaced the kernel patches: its functions that no host test runs entered
  the list as `display-fixtures`. Most are Linux's own, some carry changes of this project. From then
  on these entries only go away.

The hook refuses every commit on `main`; use a topic branch.

The quality gates' kernel step depends on the change. When it touches a kernel path, or the paths
cannot be determined, the gates run with the module gate (`quality.py check --kernel yes`,
[below](#module-gate)); otherwise they build no module and do not judge the files it compiles
(`--kernel no`). The hook decides from the staged paths.

The kernel paths are `KERNEL_PATHS` in [`tools/kernel_paths.py`](../../tools/kernel_paths.py):

- `kernel/`;
- the UAPI headers;
- the `src/` files the module compiles;
- `tools/build-kernel.py` with its module stager, `tools/kernel_source.py`, `tools/build_targets.py`
  and `tools/kernel_config.py`.

Plain `make check` (`KERNEL=auto`) decides from the changes against the merge base with `main` (or
`origin/main`), staged, unstaged and untracked files included; `KERNEL=yes` and `KERNEL=no`
override.

Only `make check-kernel` (`--kernel full`) and the kernel packaging build build the full kernel.

The hook uses the same declared dependencies as `make check`. Its staged-line check also uses
`git-clang-format` from Debian's `clang-format` package.

Install the hook once per checkout:

```sh
ln -sf ../../tools/pre-commit .git/hooks/pre-commit
```

### Checks on GitHub

The [check workflow](../../.github/workflows/check.yml) runs `make check KERNEL=yes` on a pull
request, in the i386 image that [`tools/ci/check-image.sh`](../../tools/ci/check-image.sh) builds:
Debian 12 with the packages `make check` needs, pinned to one day of the Debian archive. The module
gate always runs.

The image is cached under the hash of `tools/ci/check-image.sh` and the inputs of
`make fetch-check-inputs` under that of the lock files, so a run spends its time on the checks. The
full kernel is not built there.

The workflow runs the pull request's own code with a read-only token and without secrets, so a
fork's pull request runs it too, once a maintainer approves a first-time contributor's run. It
checks every push to a pull request.

A repository with few Actions minutes sets the variable `CHECK_ON_DEMAND` to `true`: a pull request
is then checked when it becomes ready for review, and on each push while it has the `check` label.
The label counts from the next push: to check the commit that is there, make the pull request a draft
and then ready for review again.

SonarCloud reads every pull request beside these checks, the tests in it included. It works from the
sources alone, without a build, so some of what it reports is wrong: such a finding is marked there
with its reason. No merge waits for it.

Every workflow runs on GitHub's runners unless the repository sets the variable `RUNS_ON` to a JSON
list of runner labels, such as `["self-hosted", "Linux", "X64"]`: its jobs then run on the
repository's own runners.

Only a private repository should set it, since a pull request's code runs there.

## Kernel runtime

The [kernel build](building.md#kernel-dependencies) builds the i686 module and checks its stack
bound. Host suites and the separate checks on the display sources are listed in the
[kernel host tests](../../tests/kernel/README.md). Those checks execute selected C bodies against
CPU models.

There is no detached CPU fixture module: kernel behavior on the device requires separate hardware
runs; this repository does not include a device-dispatch command.

## Native 2D

The [native raster contract](../hardware/2d.md) owns packet and geometry behavior;
expand the `2d-native` and `2d-x11` cases for acceptance.

### CPU checks

The CPU runner's `native-2d-encoder`, `native-raster` and `native-raster-layouts` components run
strict and UBSAN variants. Their tests are
[general raster](../../tests/unit/test_sgx535_2d_raster.c) and
[distinct layouts](../../tests/unit/test_sgx535_2d_raster_layouts.c).

Independent pixel expectations, packet decoding, guard bytes and transactional rejection check the
encoder without accessing a device. See [building](building.md) for the runner and output
conventions.

The distinct-layout corpus has 15,360 CPU cases covering all GX operations, formats, clipping,
overlap directions, pitches/offsets, no-ops, guards and source preservation.

```sh
python3 -I -B tools/build-userspace.py --build-target host \
  --component native-2d-encoder --component native-raster --component native-raster-layouts
```

### Hardware qualification

For each owned-buffer operation, retain the submitted packet, inputs, destination and guards;
compare the complete output and establish completion and safe release.

A fixed-operation result qualifies only its recorded build and profile, not the complete native
blitter or a general queue.

Expand each family into concrete inputs before dispatch:

| Purpose | Contract requirements or cases |
| --- | --- |
| Declared operation and format coverage | `2d-native.contract`, `2d-native.fill-rop`, `2d-native.copy-rop` |
| Geometry, clipping, storage and overlap | `2d-native.geometry`, `2d-native.dimension-eight`, `2d-native.clipping`, `2d-native.layout`, `2d-native.overlap` |
| Upload, GPU chaining and readback | `2d-native.upload-download`, `2d-native.gpu-chain` |
| Queue, clients, teardown and rejected input | `2d-native.queue-fences`, `2d-native.clients`, `2d-native.lifetime`, `2d-native.rejects` |
| Visible movement and sustained operation | `2d-native.numbered-motion`, `2d-native.long-stress` |
| Hardware path identification | `2d-native.path-attribution` |

The source contract owns the format, ROP, size, pitch and offset cells. A refusal or split path for
width/height 8 fails `2d-native.dimension-eight`.

Malformed requests and other pre-publication rejections must publish no device work and preserve
output. Faults injected after publication use the case's failure oracle; uncertain completion keeps
resources in HOLD.

Retain primary and cleanup errors separately. HOLD does not authorize retry, unload or release.

For correctness motion, save every frame's GPU bytes and frame-specific oracle comparison, then the
framebuffer bytes and PNG with ordered visible frame IDs. Compare presentation separately and record
restoration of the previous display.

Stress retains the complete result index and resource accounting, with the contract's sampling rule
for images.

A screenshot can reveal an artifact, but cannot identify the producer or replace raw pixel and
retirement checks.

### Accelerated desktop

The `2d-x11` contract covers the DDX's EXA fills and copies, DRI3 and Present. Admitted EXA
Composite operations use the 3D core, plain Overs and turned copies the 2D core. Other operations
can use a CPU route.
[EXA Render](../internals/mesa/x-rendering.md#exa-render) and [the DDX guide](../internals/xorg.md)
explain the supported routes.

Attribute each case to its observed path. `2d-x11.backend-identity` establishes attribution,
followed by the composition, glyph, transform, desktop-damage, presentation and desktop-stress
families in the contract.

Exercise scrolling, resize and overlapping windows while saving damage inputs, reference images,
ordered frames and actual backend identities.

Report CPU routes explicitly; each has a row in [CPU routes](../internals/mesa/index.md#cpu-routes).
They may preserve useful desktop behavior, but do not close hardware cells.

Record kernel faults, temperatures, memory and power-source events alongside timings; correctness
and performance remain separate results under [diagnostic rules](diagnostics.md).

For the release window-move measurement, use the shipping XFCE session with
compositing enabled and the stock `vblank_mode`
([performance measurement](performance.md#a-desktop-window-move)), on each board and in each
login. Report the actual move rate and whole-system CPU time per move. These measurements
need a supported board.

## Graphics APIs

The [compiler](../internals/compiler/index.md) owns instruction/NIR semantics;
[graphics](../internals/mesa/index.md) owns Mesa interfaces. Current API cases cover `gles2` and
`gl21`; [Wayland verification](#wayland-verification) covers session integration separately.

OpenGL ES 1.1 can use Mesa's fixed-function tracker and has no dedicated case set. See
[API admission](../internals/mesa/index.md#screen-admission) for the exposed context scope.

- [API test selection](#external-api-test-selection) and [hardware stages](#hardware-and-api-stages)

### Gallium fixtures

The Gallium driver's host fixtures live in the overlay's
[tests/](../../src/gallium/mesa/poulsback/tests), declared by its
[meson.build](../../src/gallium/mesa/poulsback/tests/meson.build).

`make check-gallium` (part of `make test`, `tools/quality.py gallium`) does the following:

1. stages the locked Mesa with this checkout's overlay;
2. configures it with the product's options and Mesa's `build-tests` option, which compiles the
   driver [file by file](building.md#the-driver-as-one-piece), and without the product's
   [profile](building.md#the-profile);
3. builds every fixture but `poulsback-draw-price` and `poulsback-fs-nir`, with a driver of their
   own, under AddressSanitizer (`-Dpoulsback-asan-fixtures=true`); the rest of Mesa is without it;
4. runs the meson test suites `poulsback` and `captable` (the
   [capability table](#capability-table));
5. counts the [price of a plain draw](#price-of-a-plain-draw), whose fixture links the driver without
   AddressSanitizer.

The configured tree is kept in `BUILD_DIR/gallium/`, keyed by the locked inputs, the Mesa patch
series and the build options, so a later run rebuilds only what changed; `make check`'s quality gates link from the same
tree.

AddressSanitizer fails a fixture in which the driver reads or writes past the end of a buffer or in
memory already freed, and one that leaks: a fixture destroys what it creates.
[leaks.supp](../../src/gallium/mesa/poulsback/tests/leaks.supp) lists the leaks of Mesa's own. An
access in Mesa's code is seen only where it goes through the C library, such as a `memcpy`.

The search for leaks needs `ptrace`, which QEMU's emulation of single programs does not have: a
fixture then hangs at its end. In such an environment, a 32-bit container on a computer with an ARM
processor for example, leave the search out:

```sh
ASAN_OPTIONS=detect_leaks=0 make check-gallium
```

Each source's header comment and the comments of its cases own the list of what it checks:

| Fixture source | Checks |
| --- | --- |
| [test_loader.c](../../src/gallium/mesa/poulsback/tests/test_loader.c) | The loader's refusals and the published screen: its caps (the robust pair EGL reads, the memory size and the memory query from the kernel's answer or without one), the flags its context hook passes on and the error it reports, cap-gated hooks, shader limits and format claims; it prints the [ledger dump](../../src/gallium/mesa/poulsback/tests/test_ledger_dump.c) |
| [test_ledger_dump.c](../../src/gallium/mesa/poulsback/tests/test_ledger_dump.c) | The ledger dump of a published screen (every `pipe_caps` and vertex/fragment `pipe_shader_caps` field, every format claim, one `ledger` line each in a fixed format), linked by `test_loader.c` and `test_caps_dump.c`; a field a Mesa update adds between two listed ones fails it |
| [test_caps_dump.c](../../src/gallium/mesa/poulsback/tests/test_caps_dump.c) | `poulsback-caps-dump`, a device client: the same dump for the screen on the device's own DRM node; built with the set, run only on the device |
| [test_private_mip.c](../../src/gallium/mesa/poulsback/tests/test_private_mip.c) | Resources, views and target words on fake GEM namespaces (and the stride image a level without them is drawn through) ([cases](#larger-fixtures)) |
| [test_shader_indices.c](../../src/gallium/mesa/poulsback/tests/test_shader_indices.c) | Indexed uniform reads lowered to selects (affine indices that wrap at 32 bits, a loop's strides, a branch condition's reads alone, tables in the uniform space or UBO 0) against Mesa's NIR evaluator, and texture size queries; CPU only |
| [test_mipmap_tail.c](../../src/gallium/mesa/poulsback/tests/test_mipmap_tail.c) | The 32×32 twiddled mipmap-tail coalescing ([GPU mipmap generation](../internals/mesa/resources.md#gpu-mipmap-generation)): utility-job count, every square power-of-two size from 32 to 512, exact tail texel placement on a USSE simulation and the edge and refusal cases, with a refused target still refused after the driver's own draws; no GPU |
| [test_glvnd_patch.c](../../src/gallium/mesa/poulsback/tests/test_glvnd_patch.c) | libglvnd entrypoint patching on a modelled lookup: a patched stub reaches the calling thread's dispatch entry, also through an alias; names Mesa does not export stay untouched; built only with GLVND on i386 and run by the Mesa package build |
| [test_texture.c](../../src/gallium/mesa/poulsback/tests/test_texture.c) | Textures in EMGD's layouts: templates, the squares that are twiddled once the chip draws into them, byte images, level boxes, staging copies and CPU-generated levels against a box filter and the texel-by-texel reference; `bench` prints host ns per texel and is no test |
| [test_depth16.c](../../src/gallium/mesa/poulsback/tests/test_depth16.c) | A Z16 resource's CPU map over the D24S8 planes: both conversions over every value, clears, box writes and reads |
| [test_extensions.c](../../src/gallium/mesa/poulsback/tests/test_extensions.c) | The screen's driconf overrides: hidden GL names ahead of `mesa_extension_override`, `+GLX_ARB_create_context_robustness` and the hidden GLX names ahead of `glx_extension_override`, a user's value after each (a user's GL name wins; GLX applies every disable last, so the hidden GLX names stay hidden); a real GL context over the modelled kernel lists exactly the names of [gl-extensions.json](../../src/gallium/mesa/poulsback/gl-extensions.json), and under the driver's override all but the hidden ones, and names the driver as `GL_VENDOR`; GL_NVX_gpu_memory_info and GL_ATI_meminfo read the kernel's limit and what is free of it, before and after a new texture; a shader's read with the gradients of its own coordinate becomes a plain one, not with a scaled gradient and not under a projector; a process under a file name of ioquake3's client is not offered GL_ARB_texture_float, one under another name is, and a user's `.drirc` brings it back |
| [test_fence.c](../../src/gallium/mesa/poulsback/tests/test_fence.c) | Mesa's fence callbacks over a deterministic syscall boundary: sync-files, and a job's fence with and without the kernel's job numbers, its waits and exports, and its syncobj's one destroy |
| [test_lost.c](../../src/gallium/mesa/poulsback/tests/test_lost.c) | Device loss as Mesa sees it: only `EIO` marks it, and each context reports an unknown reset exactly once |
| [test_query.c](../../src/gallium/mesa/poulsback/tests/test_query.c) | Occlusion query results after a failure, the empty answers of the off-spec context hooks, and every cap-gated context hook against the published caps |
| [test_engine_wait.c](../../src/gallium/mesa/poulsback/tests/test_engine_wait.c) | The engine on modelled syncobjs and sync-files: slot and copy waits, a job lost with `EIO`, [a job's result](../internals/mesa/frames.md#a-jobs-result) by the context's numbers and by its own fence, the syncobj that an unfinished job keeps, an export at the descriptor limit, scratch areas and BO sizes, adaptive vertex stream growth and shrinkage, the two rings, Z-free and region choices, the draw-mask scratch and what a refused job's resubmission asks for it, or returns after a failed job, the order jobs go out in, and the shader code written before each job, with every failure of that request |
| [test_code_ledger.c](../../src/gallium/mesa/poulsback/tests/test_code_ledger.c) | The CODE reclaim between the engines of one file, on a model of its 3 MiB CODE range: sixteen engines with utility rings take turns at heavy frames and each finds room from the others between frames; an engine its owner holds keeps its caches; with all held, a new context fails at creation; a new engine without room also has its caller reclaim, once, and one past the file's limit of contexts does not; a destroyed engine leaves the registry; an engine's shader code goes through the request, or straight to a mapped BO on a kernel without `BO_CODE_WRITE` |
| [test_image_buffers.c](../../src/gallium/mesa/poulsback/tests/test_image_buffers.c) | The winsys buffer callbacks, cleanup errors, all 32 sampler slot sizes interleaved, full-slot contents, overflow into another BO, reuse after completion and last-view release on modelled BO ioctls |
| [test_metrics.c](../../src/gallium/mesa/poulsback/tests/test_metrics.c) | Run metrics over a fake buffer domain: swap timing without a clock, errno and refusal counts, the route, compile and format counters, and the emitted line |
| [test_frame.c](../../src/gallium/mesa/poulsback/tests/test_frame.c) | Frame writer words against recorded ones on 21 synthetic clip-space frames (CPU draws of a uniform colour, GPU draws of a flat or smooth one; with and without depth, 1x1 to 2048x2048): register tables, stream header and trailer, and each draw's state entry by entry; flipped vertex, pixel event and code words of the first frame each found |
| [test_frame_reference.h](../../src/gallium/mesa/poulsback/tests/test_frame_reference.h) | The words test_frame.c expects, one scene for each draw, recorded from this driver's own output |
| [test_frame_fakes.h](../../src/gallium/mesa/poulsback/tests/test_frame_fakes.h) | The frame writer fixtures' shared model: fake BOs placed as the kernel places them (a VA range per class, the CODE bank window), the idle wait, a draw's shape and vertex program, and a draw prepared before it is drawn; each frame's noted code changes go through the kernel's own check, and no write to a CODE BO goes unnoted; included by `test_frame.c`, `test_frame_gpu.c` and `test_vertex_upload.c` |
| [test_code_write_model.h](../../src/gallium/mesa/poulsback/tests/test_code_write_model.h) | `BO_CODE_WRITE` for the fixtures whose kernel is a model: its argument rules and the kernel's own [check](../../kernel/memory/poulsback_code_check.c) |
| [test_captable.c](../../src/gallium/mesa/poulsback/tests/test_captable.c) | The [capability table](#capability-table): every advertised claim's legal uses, generated from the published screen; with [test_captable_kernel.c](../../src/gallium/mesa/poulsback/tests/test_captable_kernel.c), the UAPI it grants |
| [test_disk_cache.c](../../src/gallium/mesa/poulsback/tests/test_disk_cache.c) | The [program cache](../internals/mesa/index.md#program-cache) through real GL contexts over the modelled kernel, one process per run: the key's inputs, no cache without a build id, programs alike without the cache, cold and warm, damaged files and their replacement, a directory that cannot be written, a setuid process, sources another stage, API or context of the share group refuses, program binaries, and an application's own cache in its place, several processes and threads at once |
| [test_client_arrays.c](../../src/gallium/mesa/poulsback/tests/test_client_arrays.c) | Indexed draws from client vertex arrays through a real GL context over the modelled kernel: Mesa scans no indices for a draw the driver takes, hands on a wrong application range as valid, and still scans for feedback; without a program, generic attribute 0 comes from the client's memory or its buffer |
| [test_draw_price.c](../../src/gallium/mesa/poulsback/tests/test_draw_price.c) | Plain draws through a real GL context over the modelled kernel, each kind the hardware draws it should be and none skipped; under callgrind, what a draw costs ([price of a plain draw](#price-of-a-plain-draw)) |
| [test_half_floats.c](../../src/gallium/mesa/poulsback/tests/test_half_floats.c) | Half-float vertex arrays through real GL contexts over the modelled kernel, with the extension override of the driver: the driver is handed the halves themselves, and each corner has the application's value, for all 65,536 halves and for one to four components at even and odd offsets and strides, from buffers and client memory, with and without indices; no draw is skipped, nor one that reads all of fifteen or sixteen half-float or normalized short attributes twice. OpenGL ES 2 neither lists `GL_OES_vertex_half_float` nor takes its type, and does both when a user's override asks for the name, or when there is no override at all, the driver's neither: Mesa's own default |
| [test_bitmaps.c](../../src/gallium/mesa/poulsback/tests/test_bitmaps.c) | `glBitmap` through a real GL context over the modelled kernel: held bitmaps are drawn with the texture, fog colour and uniform of their time whatever changes before the next draw, share a draw when nothing they read changes and come before a larger one, and a texture or map without memory is `GL_OUT_OF_MEMORY` |
| [test_texture_units.c](../../src/gallium/mesa/poulsback/tests/test_texture_units.c) | Fixed-function draws after a change of state, through real GL contexts over the modelled kernel: a context that lives through a list of changes hands the driver the shaders, samplers and views, or returns the feedback, that a new context with the same state does. The list is random (textures of every base format and target, complete or not, sampler objects, texture environments, coordinate generation and matrices, lighting, fog, points, draw buffers, render mode, vertex arrays, shaders, the texture and lighting attribute stacks, a share group) and ends with a sweep over single changes. Not reached: `glPopAttrib` of other groups; ARB vertex programs, geometry, tessellation and ATI fragment shaders; `GL_EYE_RADIAL_NV`; constant and quadratic attenuation; shininess set between `glBegin` and `glEnd` or in a display list; the parameter of `glColorMaterial`; the environment modes and sources of `GL_NV_texture_env_combine4` and `GL_ATI_texture_env_combine3`; red and RG textures; generation of Q; switching other arrays than the colours; units and lights above the second; `GL_SELECT`; OpenGL ES 1. A result that is wrong in both contexts alike passes |
| [test_program_reload.c](../../src/gallium/mesa/poulsback/tests/test_program_reload.c) | One ARB vertex program object loaded once, twice and three times through a real GL context over the modelled kernel, then deleted, left to the context's end or asked for a raster position, which must be the last program's; a GLSL program that asks for transform feedback, which the driver does not have: its shader is freed, nothing of it is drawn and the next read answers `GL_OUT_OF_MEMORY`; GL and GLES 2 report eight textures for a fragment program and link and draw one with sixteen, not with seventeen; each case in a process of its own ([arb-program-reload.patch, linked-samplers.patch](building.md#mesa)) |
| [test_es2.c](../../src/gallium/mesa/poulsback/tests/test_es2.c) | What an OpenGL ES 2 program is promised, through a real GL context over the modelled kernel: a default precision for `sampler2DShadow` where `GL_EXT_shadow_samplers` is enabled, and the true range of integers from `glGetShaderPrecisionFormat` |
| [test_lit.c](../../src/gallium/mesa/poulsback/tests/test_lit.c) | LIT's power, through a real GL context over the modelled kernel: the NIR that Mesa hands to the driver for ARB programs of both stages and for two-sided lighting, folded with the draw's values, gives 1 for 0 to the power of 0 whatever Mesa folds or joins the power with, and a constant exponent costs no instruction ([lit-zero-power.patch](building.md#mesa)) |
| [test_slab.c](../../src/gallium/mesa/poulsback/tests/test_slab.c) | Fake-BO placement, zeroing, reuse, retention and its trim, busy storage, renames, failure handling and a seeded byte model ending with every BO freed |
| [test_surface_sampler.c](../../src/gallium/mesa/poulsback/tests/test_surface_sampler.c) | Surface and sampler-view descriptors and references through Mesa's own structures; no pixels or GPU operations |
| [test_vertex_elements.c](../../src/gallium/mesa/poulsback/tests/test_vertex_elements.c) | The raw-input planner with fake buffer and uploader ownership: the storage it marks busy, unmap before acquire, byte extents and rollback |
| [test_vertex_upload.c](../../src/gallium/mesa/poulsback/tests/test_vertex_upload.c) | The uploader joined with the canonical resource, the slab, reservation accounting and frame discard on fake BOs, a direct index list's bytes, whose later write takes other storage, buffers invalidated idle, busy, mapped and without memory, a buffer copy beside another thread's transfer, and one count per metered upload; five cases by argument |
| [test_row_uploads.c](../../src/gallium/mesa/poulsback/tests/test_row_uploads.c) | A draw's rows leave the buffer of Mesa's stream uploader where it is, through a real GL context over the modelled kernel: open calls drawn by a constant attribute, by other state, a clear or the frame's end, a call drawn at once, and rows larger than the rows' own uploader keeps, granted a buffer or refused one |
| [test_texture_uploads.c](../../src/gallium/mesa/poulsback/tests/test_texture_uploads.c) | Uploads that Mesa converts, through a real GL context over the modelled kernel, from memory and from a pixel buffer: a 1D or 2D mip chain with a side not a power of two keeps its POT shadow or container, with the bytes of a chain written in its own layout, also after a part of a level is loaded again, and its draw is not skipped; floats into a volume's box, the texels around it kept; L8 and I8 read as BGRA; no blit, slice or job for any of them |
| [test_texture_memory.c](../../src/gallium/mesa/poulsback/tests/test_texture_memory.c) | The [kind of memory](../internals/mesa/resources.md#write-combined-texture-memory) of a texture's storage and copies, through a real GL context over the modelled kernel: a POT shadow, an apron copy and a mip chain after creation, a draw and three changes, of a part or of all, in the draw's frame, while its job runs and after it; what one picture moves, small textures and those of one picture, the 85% boundary of a job's BO list and a full one, mixed mip chains that share BOs, one that leaves its BO for a job's writes and stays out, one deleted before it would share, the prediction of recurring samplers with colliding handles and its copy budget, changes before the move, reads, levels made by the GPU or the CPU, a write of every texel, copies made from own storage, a transfer open at the move, and textures drawn into, by the chip or through a stride image. [Squares](../internals/mesa/resources.md#drawn-squares) that are twiddled at the first draw into them: the texels before and after, words kept for the rows, which blits leave the rows, and which copies wait for a job. A second context reads and renames a level, a volume and rows between the choice of a job's target and the submission, and uploads into a level as soon as a frame has chosen the storage that it loads: what the job writes and what was uploaded are in the texture afterwards. A volume with an open slice refuses such an upload. An upload or a making of levels that already waited when the slice opened is carried out, and the slice still arrives in the texture. A frame that is dropped leaves its target free. The CPU's reads of write-combined storage are counted (a map for writes alone hands out marked bytes, so that a read shows in the texels), each draw samples the texels of its time, given-up storage is freed, and a copy or move refused its memory leaves the draw to the texture's own bytes |
| [test_face_pair.c](../../src/gallium/mesa/poulsback/tests/test_face_pair.c) | Triangle draws with different polygon modes on a real context over the capability table's kernel: with an offset, stencil, either front face, bottom-up, points and lines of any size, on each primitive, each half of the pair has the cull and ISP words of a draw of its face alone, and a loop's new bound that only one face's budget would hold has its variant at once; where no band or slice makes a pair smaller, the fragment loops of both faces and the vertex loops of a whole polygon end at the most that one operation may take |
| [test_draw_gpu.h](../../src/gallium/mesa/poulsback/tests/test_draw_gpu.h) | Draw wrapper declarations and a check that distinguishes a twiddled target's colour load from application draws in the line stipple and viewport range tests |
| [test_gl_context.h](../../src/gallium/mesa/poulsback/tests/test_gl_context.h) | A current GL context of the locked Mesa, a texture framebuffer and a linked GLSL program, for the fixtures that drive the driver through GL; included by `test_bitmaps.c`, `test_buffer_writes.c`, `test_disk_cache.c`, `test_draw_price.c`, `test_es2.c`, `test_extensions.c`, `test_flat_colours.c`, `test_framebuffer_formats.c`, `test_front_and_back.c`, `test_gpu_core.c`, `test_half_floats.c`, `test_kept_draws.c`, `test_line_stipple.c`, `test_lit.c`, `test_program_reload.c`, `test_row_uploads.c`, `test_smooth_points.c`, `test_swap_depth.c`, `test_texture_memory.c`, `test_texture_uploads.c`, `test_uniform_variants.c` and `test_viewport_range.c` |
| [test_front_and_back.c](../../src/gallium/mesa/poulsback/tests/test_front_and_back.c) | `glDrawBuffer(GL_FRONT_AND_BACK)` and `GL_NONE` on a window, through a real GL context over the modelled kernel: which colour and depth each of the two draws has, what the copy of the depth holds, when it is made again, and what is skipped |
| [test_swap_depth.c](../../src/gallium/mesa/poulsback/tests/test_swap_depth.c) | The window depth that [GLX swaps over the whole screen](../internals/mesa/frames.md#glx-swaps-over-the-whole-screen) leave out of memory, through a real GL context over the modelled kernel. A model replays every program with the loads and stores of the driver's jobs and as GL defines it, and compares which draws pass and what is read: when a window is learnt, clears of rectangles and the draws inside, across and beside them, 40,000 random frames against the rule written once more on pixels, what starts the count anew, what ends it for good, stencil apart from depth, two contexts, two windows, flushes inside a frame, a job that the kernel refuses, the two jobs of a split, draws to both buffers and to none, a framebuffer object left bound, the tests and reads that are wrong by design until the next redraw, a program that never needs old depth with frames like the Quake III engine's, the file names such a program is known by, and the driconf options |
| [test_swap_mark.c](../../src/gallium/mesa/poulsback/tests/test_swap_mark.c) | When Mesa's X11 loader tells the driver that a swap's window covers the whole screen ([whole-screen-swap.patch](building.md#mesa)): the loader itself over a modelled X server, with flips, copies, skipped frames, moves, sizes, a server without an answer, and flushes that are no swap |
| [test_viewport_range.c](../../src/gallium/mesa/poulsback/tests/test_viewport_range.c) | Viewports that reach past the pixels at which the hardware holds a vertex, through a real GL context over the modelled kernel: the viewport words and the vertex constants of the draw put every point where GL does and the clip band ends at the range. Wide points and lines under a viewport smaller than the target: the clip at the viewport, the mask with their reach, its box, which holds all that the hardware can draw, the draws that keep GL's viewport, and a refused vertex layout that later draws do not try again |
| [test_kept_draws.c](../../src/gallium/mesa/poulsback/tests/test_kept_draws.c) | Draws that take the resolved state of an earlier one, through a real GL context over the modelled kernel: two states that differ in one thing, drawn in turn with and without kept draws, and what the frame writer gets; the end of a frame, more states than are kept, and draws with a new uniform each |
| [test_line_stipple.c](../../src/gallium/mesa/poulsback/tests/test_line_stipple.c) | `GL_LINE_STIPPLE` through a real GL context over the modelled kernel: the place in the pattern that the drawn list gives every fragment of every line against GL's count over the diamonds that the line leaves, in strips, loops, separate lines, several `glBegin` pairs and the sub-draws of one call, for five factors, thin and wide, with ends at every quarter of a pixel in all directions and between two sixteenths, cut at every side of the view volume and at a perspective's near plane, in a framebuffer, a window, a wide window and a viewport past the vertex range, with flat colours and either provoking vertex; indices of 8, 16 and 32 bits, base vertices, a false index range and an odd number of vertices; the application's bytes in the list; one changed program for all draws; the texture between a line's and a polygon's pattern and between two lines'; what is skipped, by name, without a buffer left behind |
| [test_smooth_points.c](../../src/gallium/mesa/poulsback/tests/test_smooth_points.c) | `GL_POINT_SMOOTH` and `GL_LINE_SMOOTH` through a real GL context over the modelled kernel: which draws are sprites by the program with the edge, which stay as they were, squares where a program has no such form, and the width of lines; no pixels |
| [test_uniform_variants.c](../../src/gallium/mesa/poulsback/tests/test_uniform_variants.c) | When a program gets a variant for a new uniform value or texture grouping ([compile budget](../internals/mesa/draw-state.md#cache-and-compile-budget)), through a real GL context over the modelled kernel: as a frame's first draw, after a clear and after another draw; a loop that the budget would cut and a program that the backend refuses, whose new value has its variant at once; two values in one frame; the first values of several programs in one frame, one that draws once, one that takes the frame's compile from a loop that the budget then cuts, and one whose variant is refused; the variants made and the draws left to the program over 1000 frames of new, alternating and held values; a steady value behind ones that never come back, up to more of them than notes; switches that are floats, by their values and as many sets of them as variants and one more; [programs refused at their creation](../internals/mesa/draw-state.md#programs-refused-at-their-creation), whose values draw or are skipped each by its own variant, in both orders and with nothing else changed between the draws, an int and a bool together, the compiles of one that no value saves and of ten programs in one frame, one value more than variants, the reasons that skipped draws and the link name, each with one line for each program however they take turns, and polygon stipple and point sprites; a polygon stipple beside eight to sixteen textures, refused by its name at sixteen; programs and variants made again with more room for constants, where the program draws and where it does not; what counts as one frame; and a second context |
| [test_viewport_mask.c](../../src/gallium/mesa/poulsback/tests/test_viewport_mask.c) | The context's mask, clear and stencil orchestration on a raster model of the emitted mask rectangles, the box of a cut under a small viewport and its cost beside a mask over the whole target, whole operations against the writer's TA window, the region a frame asks, and the wide window stage's origins, loads, stores and clear fills |
| [test_vertex_primitives.c](../../src/gallium/mesa/poulsback/tests/test_vertex_primitives.c) | The primitives `poulsback_vertex.c` emits, read back as the GPU fetches them and compared with the GL reference for every primitive type, count and index form ([cases](#larger-fixtures)) |
| [test_raster_state.c](../../src/gallium/mesa/poulsback/tests/test_raster_state.c) | The rasterizer states a draw may have: one without a path is refused under its own name; polygon mode LINE and POINT per triangle draw, and which draws of unequal faces go as a pair; points and lines, one pixel or wide, into a depth-only framebuffer as triangles go, an adjacency primitive refused as on a colour target |
| [test_hud.c](../../src/gallium/mesa/poulsback/tests/test_hud.c) | Mesa's `GALLIUM_HUD` overlay is made on a real context over the capability table's kernel, in a build with assertions ([hud-no-uniforms.patch](building.md#mesa)) |
| [test_buffer_writes.c](../../src/gallium/mesa/poulsback/tests/test_buffer_writes.c) | What writes into buffers cost while queued frames read them, through a real GL context over the modelled kernel: an application that records display lists again in each frame has hardly any 1 MiB buffer of lists copied ([display-list-pool.patch](building.md#mesa)), and one that writes a few bytes of a large buffer before each draw has it copied once at most, with one job a frame ([buffers written in parts](../internals/mesa/resources.md#buffers-written-in-parts)); one that maps the whole buffer unsynchronized for each draw and flushes the bytes has nothing copied and its calls drawn 32 at a time ([maps beside open calls](../internals/mesa/draw-state.md#maps-beside-open-calls)). 6000 `glBegin` batches between changes of state map their buffer twice, and each reads its own vertices; all are drawn, too, where an option makes every map wait for the GPU; feedback and selection read theirs from the mapped buffer ([vertex-buffer-mapped.patch](building.md#mesa)). Draws copy fetches up to 1 KiB of such a buffer, and stop some time after its last write. In 20000 writes and draws in any order from two contexts no write changes a byte that a job reads, and each draw reads what was written last, also when the other context replaces the storage in the middle of the draw: between its plan and its elements, or just before bytes of the buffer are copied for it |
| [test_framebuffer_formats.c](../../src/gallium/mesa/poulsback/tests/test_framebuffer_formats.c) | Framebuffers of the 16-bit and 32-bit colour formats, sRGB ones too, through a real GL context over the modelled kernel: complete on a level of a 2D texture, a cube's face, a rectangle and a [volume's slice](../internals/mesa/resources.md#rendering-into-volume-slices) alike, with a clear and a draw that reach the GPU; the texture words with which an sRGB slice's jobs read the volume and the staging image, which decode nothing; and the copies into an sRGB volume, which queue no job unless they flip or convert |
| [test_one_sample.c](../../src/gallium/mesa/poulsback/tests/test_one_sample.c) | The sample state over a target with one sample, on real contexts over the capability table's kernel: a mask that has the sample draws as a full one, a target of one declared sample as one that declares none, multisampling on or off; any other mask, two samples wanted, multisampling on over a target that declares none, alpha to coverage or to one skips the draw, the clear before it is done, and none stops the context |
| [test_writer_refusal.c](../../src/gallium/mesa/poulsback/tests/test_writer_refusal.c) | The frame writer's refusals on real contexts over the capability table's kernel. A single draw whose reservation is gone is skipped: the frame keeps its clear, load and other draws and lists none of its buffers, a covering first draw's frame is dropped, or, where a new uniform value waits, its variant draws in a frame that loads the target, an occlusion query counts 0, joined calls are drawn apart, and stderr has one line per context. A draw in bands ends at the refused band and keeps those before it, the next draw has all its bands, and a draw refused after it split the frame leaves the next job its loads and the depth chain. After a refused mipmap pass the CPU makes the levels, and a target drawn through a copy keeps its bytes. A face pair refused with its first face is skipped, too. The same refusal of a load, a clear's object, a preparation or a frame, any other error of the draw and a pair's second face that fails stop the context. Every context, stopped in the middle of a frame or not, is destroyed with its screen and leaves no buffer. More buffers than a frame lists go into several frames with every draw. On a kernel with a small BO budget whose rest the screen keeps in empty slabs, a texture, a buffer, a second context, the new storage of a busy buffer, a frame's depth storage, the draw-mask scratch of a cut frame and a volume slice's raw job are had after one refusal, a frame's depth storage also when the slabs' job still runs, and a slice's kept job goes out with the next flush, or is dropped when the kernel, asked with its wait, still has no room for the scratch; after a failed job, or a wait that did not end, the slabs stay and nothing is asked again; with no room anywhere the kernel is asked twice and the frame is dropped, and the next one with room is drawn |
| [test_context_draws.c](../../src/gallium/mesa/poulsback/tests/test_context_draws.c) | What a draw hands down to its frame, on real contexts over the capability table's kernel: faces of two polygon modes, one with an offset, enter the frame triangle by triangle as the two draws that each face alone is; a vertex and a fragment program past their temporaries each read the scratch area of their own stage, in both faces of such a pair too; the run metrics count the draws under a chained colour word, a pair as two; a wide window's depth that another context wrote is lost to this one until a whole clear, another window's is not; a wide window's whole clear reaches the depth and stencil of each stage origin drawn at later, once and before the draw; a rectangle wider than the stage is drawn in tiles only where its corners say all of it: under its program's own w, with no clamped or flat colour that differs |
| [test_gpu_core.c](../../src/gallium/mesa/poulsback/tests/test_gpu_core.c) | [The GPU's core](../architecture/gpu-cores.md#how-a-program-gets-its-core) that the kernel names, from the screen to every program in the frame, on real contexts over the capability table's kernel: a cleared triangle is submitted on an SGX535 and on an SGX545; textures of each kind are read as each core stores them, and which levels of one are targets; a draw into a level or a face, in place or through a copy, keeps every texel around it and those it does not write; what the SGX545 cannot draw yet is skipped by name there, before the frame takes it, and the next triangle draws; through a GL context, a varying that every vertex gives the same value is iterated on an SGX545 as one that differs, for each size, the fog, a texture coordinate and both colours; a cut draw mask names no scratch there, and a polygon offset is in the job's registers; the depth word and the stencil bases of a frame with a depth or stencil buffer that is cleared, kept, loaded again, alone or with the target's old picture, or discarded at a swap; the CPU's map of such a buffer, which keeps the float of a depth that it does not change; the texture words of a depth read on either core, by levels, filter, wrap and comparison; a copy of the depth or the stencil alone by the CPU, either way up and inside a scissor, with the other part kept, and what it refuses; under an occlusion query a triangle that discards is one counted draw on an SGX535, and on an SGX545 an object that counts and a draw that does not, each draw of a call for itself, in every frame that the query spans and in none of its draws outside the query; a point that discards is skipped by name on an SGX545 while a query counts; where the writer refuses the object that counts, the draw is skipped and its frame goes on, and where it refuses only the draw behind it, the context stops and submits nothing; programs that read a colour, a coordinate, both or a texel draw smooth and flat on both cores, alone, with a draw for each face and, where they discard, counted; an unscaled copy whose draw is refused is the CPU's, with nothing counted as skipped, and a scaled copy is skipped once, for its draw's reason; a screen on another core is refused |
| [test_draw_runs.c](../../src/gallium/mesa/poulsback/tests/test_draw_runs.c) | Sub-draws and open calls through the context's real `gpu_draw` and `gpu_operation` ([cases](#larger-fixtures)) |
| [test_depth_copy.c](../../src/gallium/mesa/poulsback/tests/test_depth_copy.c) | Which depth blits take the packed copy, and the vertex-elements state's admission |
| [test_polygon_stipple.c](../../src/gallium/mesa/poulsback/tests/test_polygon_stipple.c) | `GL_POLYGON_STIPPLE`: the pattern's sampler unit, program variant and texture, and when the texture is written; the unit projector mask kept between binds follows every state it is made from; the texel that `GL_LINE_STIPPLE`'s variant reads |
| [test_query_mask.c](../../src/gallium/mesa/poulsback/tests/test_query_mask.c) | A draw under an occlusion query that writes no colour, colour-masked or into a depth-only target, keeps its tag and is counted |
| [test_fanout.c](../../src/gallium/mesa/poulsback/tests/test_fanout.c) | Framebuffer admission, context destruction and the kind a skipped operation is counted as |
| [test_point_sprite.c](../../src/gallium/mesa/poulsback/tests/test_point_sprite.c) | A point sprite's coordinate by `sprite_coord_mode`, a line's width word, and `GL_COORD_REPLACE`'s program variant and the units a draw replaces |
| [test_two_sided_flat.c](../../src/gallium/mesa/poulsback/tests/test_two_sided_flat.c) | Flat shading of every colour a fragment program reads: primary, secondary and back |
| [test_flat_inputs.c](../../src/gallium/mesa/poulsback/tests/test_flat_inputs.c) | The inputs a flat draw takes from each primitive's provoking vertex, over programs with the dataflow of Mesa's fixed-function ones (unlit, directional and positional lights, a local viewer) and GLSL shapes that share a colour input with another output; for these the split program, whose colours are the provoking vertex's and whose other outputs its own, bit for bit |
| [test_flat_colours.c](../../src/gallium/mesa/poulsback/tests/test_flat_colours.c) | The rows of flat draws whose colours are computed from the position, through a real GL context over the modelled kernel: a triangle that the clipper cuts, one it leaves whole, both in one call, lines, outlines and points, under fixed function and a GLSL program |
| [test_flat_cache.c](../../src/gallium/mesa/poulsback/tests/test_flat_cache.c) | A flat draw's verdict, canonical list and gathered rows kept over buffers that keep their write counts ([cases](#larger-fixtures)) |
| [test_stencil_scissor.c](../../src/gallium/mesa/poulsback/tests/test_stencil_scissor.c) | A stencil update under a draw mask smaller than the target takes the stencil punch-through variant, also of a program that uses every iteration or keeps an if round its loops, whose stencil writes take one form over the whole target and in its bands, or is refused by name; and a program with a visibility test has the two-sided option where the faces' stencil functions or operations differ |
| [test_polygon_offset.c](../../src/gallium/mesa/poulsback/tests/test_polygon_offset.c) | A polygon offset's factor and units in ISPB, and a step of the depth buffer for each unit as a move of the depth in the draw's viewport words: their order up to a million, signs, depth ranges, targets, a 16-bit depth buffer, points, lines, outlines and face pairs, huge and tiny units, and the draws after one with an offset; on an SGX545 the offset apart from both |
| [test_frame_textures.c](../../src/gallium/mesa/poulsback/tests/test_frame_textures.c) | The open frame's room for a new texture: its 160 holds and the deleted textures it still samples, each miss counted by its cause, an operation of every advertised unit fitting its capture, and two contexts that share images each finding what their own frame holds |
| [test_frame_gpu.c](../../src/gallium/mesa/poulsback/tests/test_frame_gpu.c) | GPU-shaded and CPU draws through the frame writer on fake BOs: TA entries, state records, PDS, programs, indices, BO lists, mip passes and their raster-only jobs, split chains, region frames, also past the shapes that a frame state holds, the unchanged-planes, discarded and depthless store skips (ISP depth and stencil writes, loads, chains) with the kernel's `NOSTORE_SPLIT`, and without it every store bit kept, transactional refusals, and the quick room check of one draw against the plan |
| [test_blitter_fs.c](../../src/gallium/mesa/poulsback/tests/test_blitter_fs.c) | Mesa-built shaders (util_blitter's, fixed-function and application shapes) through `poulsback_nir_from_tgsi` and both backends, the fragment program cache's keys, and which of a vertex shader's programs a draw layout takes |
| [test_fragment_bodies.c](../../src/gallium/mesa/poulsback/tests/test_fragment_bodies.c) | The fragment body and variant a draw takes, with and without the colour's alpha, over programs and epilogues in shuffled order against the rule worked out from scratch; one search of each a draw, no compile once the slots hold a client's states, refused and evicted bodies, an adapter without memory; [work on uniforms](../internals/compiler/fragment.md#work-on-uniforms) done once until a uniform changes, and left to the program for a denormal |
| [test_fs_nir.cpp](../../tests/unit/test_fs_nir.cpp) | Backend word evaluation, fragment or with `--vertex` vertex, against Mesa's NIR evaluation for a supplied shader corpus; built with the set, run on a corpus; `make check` runs it on the shaders of `tests/compiler` ([`fs-pins`](#quality-gates)) |

A NIR/model comparison has host scope, separate from device execution or API conformance.

#### Larger fixtures

`test_private_mip.c` checks:

- private mip storage, renames under an open frame, the texture binding cache, shadows and aprons,
  and slices;
- the texels a shadow's refresh tiles after scattered boxes, one more than it keeps apart, rows or
  squares side by side, and rows that close the gaps between others, beside scattered texels;
- a shadow after a whole mark and a box, an apron copy after boxes on rows apart, and the copy of an
  import with wider rows after two boxes within a frame;
- capacity refusals kept or dropped by name;
- a texture whose copy found no memory, read without it for the frame and asked for again in the
  next;
- kept texture words that answer only for their own key;
- the level of a chain in rows that the LOD clamps hold a read inside control flow at: the backend's
  program for the captured form, run on the USE model with the constants of the capture;
- an import with wider rows refused as a render target before a frame opens, and one over 2048 drawn
  through its stage;
- a container held for every operation of a call;
- the depth entry's validity across a window frame's parts and after a split chain given up;
- the [discarded window depth](../internals/mesa/frames.md#discarded-window-depth) at EGL's swap
  and at GLX's over the whole screen (a split chain's last part, too; a Z-free part that keeps its
  attachment stores; on a kernel without `NOSTORE_SPLIT` the swap's ZLSCTL is GLX's);
- the fence system calls a job costs, on a kernel with `CONTEXT_STATUS` and on one without;
- a GPU loss counted by whichever call reads the failed job first, a CPU map's wait too, not again
  for a context that has stopped for it or reported it, and not by the release of a destroyed
  context's jobs;
- an [own image's](../internals/mesa/index.md#cpu-access-and-cleanup) jobs, known without a system
  call, a texture rewritten every frame between two BOs, and the limit and return of that kept
  storage.

`test_vertex_primitives.c` also checks:

- client arrays whose span no frame copies drawn whole by gathered slices;
- flat draws whose colour element each corner fetches from its primitive's provoking vertex, both
  conventions, outlines too, and those that keep their plan (one colour per primitive, a current or
  instanced colour, points);
- direct index lists, the bytes they mark as read, their range checks and a robust context's index
  copies, made before the range is read;
- a robust context's draws past its vertex or index buffer refused before any list, every fetched
  row inside the buffer.

`test_draw_runs.c` checks:

- runs, their capacity fallbacks and bounds;
- a split slice gathered when its span copy fits no frame;
- a refused sub-draw skipped under its own name;
- what ends open calls, open calls of user pointers drawn from their copies, and those of user
  indices into buffers, whose indices alone are copied;
- runs of sub-draws whose rows lie apart, and which rows are copied and so keep them alone;
- open calls of unindexed lists: their order, which of them join a run, the end of the 16-bit
  indices, a rewritten vertex buffer and flat shading;
- `draw`'s answers to a call's arguments, and the context flags;
- the debug message of a skipped draw: once per reason, at most 16, none without a callback;
- the parts of a run that is refused, unindexed lists apart from the runs between them;
- the NPOT box route, and containers [within one
  period](../internals/mesa/resources.md#npot-chain-within-one-period), also with a vertex colour of
  bytes or floats, or a derivative, in the same program;
- a call whose fragment program the backend refuses before anything is drawn: drawn again without the
  unit's own reads or the variant, or with the variant of a uniform value that waits for its second
  frame;
- bands of a program with an if round its loops, with and without a stencil write: every band draws
  the form whose coordinates the vertex program is linked for, and together they cover the target
  once;
- the loop budget of a draw: its caps, bands, slices, jobs and waits; bands beside vertex loops, which
  leave each band the rest of a job, and the smallest draw with endless loops in both programs; a
  mip-filtered padded volume priced by its highest band;
- the linear coordinate bias route (its vertex words, and the NPOT units whose reads drop the USE
  map and stay the PDS's).

`test_flat_cache.c` checks that what a flat draw keeps is:

- equal to the same draws without the cache, scanned and uploaded once;
- computed again after a write of the vertex or index buffer (stale entries given up) and after each
  key field changed alone (start, bias, convention, buffer offset, element layout, colour
  inputs);
- never kept for a mapped vertex or index buffer or user memory.

It also checks that a split plan's partial slices stream their rows, that the oldest of 64 shapes
is given up, and that no reference is held on the app's buffers; that up to 64 rows of one colour
need no list and no entry; and that a shape inside the view volume is drawn as it was prepared,
one past any of its planes gathered; and that a shape whose colours share its position needs the
split program in the same cases, from its first draw on, with its positions read once.

#### Fixture rules

The Gallium fixture set is every `test()` of tests/meson.build, each with its `args`
(`poulsback-vertex-upload` has five: no argument, `destroy`, `stream`, `failed-fence` and
`contexts`), `poulsback-frame-gpu`
([test_frame_gpu.c](../../src/gallium/mesa/poulsback/tests/test_frame_gpu.c)) and
`poulsback-blitter-shaders`
([test_blitter_fs.c](../../src/gallium/mesa/poulsback/tests/test_blitter_fs.c)) among them.

Two rules hold for it:

- **One selfcheck mode on both sides.** The fixture objects compile with the `-DPOULSBACK_SELFCHECK`
  value of the driver archive they link: the overlay's
  [meson.build](../../src/gallium/mesa/poulsback/meson.build) sets it once (`poulsback_selfcheck`, 0
  for the product archive) for the library and every fixture.

    A checked archive (1) runs the fixtures' selfcheck cases; with the product archive they compile
    out as the archive does.

    A source alone defaults to 1 ([poulsback_selfcheck.h](../../src/raster/poulsback_selfcheck.h));
    a fixture compiled so and linked with the product archive would run its selfcheck cases against
    code without them.

- **No known failure.** A Mesa, raster or compiler change runs the whole set, and every
  fixture passes at every commit. A failure has a cause and is fixed with the change; it is
  never carried as stale or as unchanged from the base.

The [Mesa package build](building.md#mesa) runs two of them on the product with `build-tests` off
(`poulsback-glvnd-patch` and `poulsback-loader-refusal`, declared outside its `with_tests` block);
Alpine's, without libglvnd, runs only the second. Before that it runs five others in a build of their
own, to count for [the profile](building.md#the-profile).

#### Price of a plain draw

A test for a rare feature that runs in every draw slows every program down, and no picture shows it.
So `make check-gallium` ends with a count: [draw_price.py](../../tools/draw_price.py) runs
`poulsback-draw-price` under valgrind's callgrind and compares the instructions of a draw with the
numbers in [draw-price.txt](../../src/gallium/mesa/poulsback/tests/draw-price.txt).

| Kind | A draw of it |
| --- | --- |
| `plain` | a triangle by an element buffer, nothing changed since the last |
| `joined` | a strip from a vertex buffer, nothing changed: the driver collects the calls |
| `pointruns` | four aliased points from a vertex buffer, nothing changed: the driver collects the calls |
| `smoothruns` | the same under `GL_POINT_SMOOTH`: each call is drawn at once, as sprites |
| `texture` | a triangle from a buffer under another texture |
| `uniform` | a triangle from a buffer by a GLSL program with another matrix and colour |
| `begin` | a `glBegin` strip under another texture, as Quake draws |
| `arrays` | client arrays under another texture, blend, depth and unit state, as id Tech 3 draws |

Mesa's instructions count, and the driver's, and the fixture's few around them. The C library's do
not: its copies take more or fewer by where the memory lies. So a test that leaves its work to
`memcmp` shows only by the call. The same source gives the same number in every run and every build
folder.

A number that is off by more than 50 in either direction fails:

- **It rose.** Look for a test that every draw now runs, and let it ask one flag that the feature's
  own state sets. If every draw needs the cost, write the new number into `draw-price.txt` in the same
  commit and say in its message what the draws get for it.
- **It fell.** Write the new number down in the same commit. Otherwise the next rise would hide below
  the old one.

The report names the line to write. `callgrind_annotate BUILD_DIR/gallium/KEY/draw-price/KIND` lists
the functions of a count; compare it with one of the commit before.

The numbers hold for the build that `make check-gallium` makes (assertions on) and for the GCC version
in the file, that of the [check image](#checks-on-github). They are no measure of a release's speed.
With another GCC, or without valgrind and its headers, the step says `not counted` and passes; in the
check image, which sets `DRAW_PRICE=required`, it fails.

### Capability table

`poulsback-captable` ([test_captable.c](../../src/gallium/mesa/poulsback/tests/test_captable.c))
checks that every capability the published screen advertises is accepted: each legal GL use of each
claim reaches the frame the kernel is given.

The screen is the product's, made on the table's kernel
([test_captable_kernel.c](../../src/gallium/mesa/poulsback/tests/test_captable_kernel.c)), which
models the UAPI the userspace calls and grants every legal request, so a refusal the table sees is
userspace's. For `test_writer_refusal.c` it also refuses memory past a budget, and jobs run until
they are waited for, or fail.

The cases are generated from the screen itself (`is_format_supported`, its caps and shader caps): a
claim added or dropped changes them on the next run. Each case builds the state of one use, draws
one primitive (or clears, exports, imports or maps) and flushes.

One meson test per section, in the suite `captable` (all of them take under a second):

| Section | Cases |
| --- | --- |
| `F1-<target>`, `F2` | Every sampler-view claim (1D, 2D, cube, 3D; rect) at a power-of-two and an NPOT size, one level and a chain, every min and mag filter and wrap, read by an implicit-LOD fragment read |
| `F3-<target>` | The same claims with LOD bias at the published limit, a shader bias, LOD clamps, base and max level, swizzles, a border colour, a projected read and mixed wraps |
| `F4-<target>` | Depth sampler views: every compare function, filters and sizes, the wraps with a border (compared and not), and the depth modes |
| `V1-<target>` | F1's claims read by the vertex stage at an explicit LOD, and the mip filters under LOD clamps that leave one level |
| `R1-<target>`, `R2-<target>` | Every render-target claim at each size, level and face or slice: clears, a draw, and (R2) blend equations and factors, constant colour, colour masks, dither, alpha test and depth attachments |
| `Z1-<target>` | Depth-stencil claims: depth functions and writes, stencil functions and operations, two-sided stencil, polygon offset and clears |
| `D1-<target>` | Display-target, scanout, shared and linear claims: created, exported as a dma-buf, imported and mapped |
| `B1`, `B2`, `B3` | Every vertex-buffer format at each stride, offset and source and indexed; every primitive mode, indexed and not, and 100000-vertex fans and loops; index spans and constant buffers at the published size |
| `L1`, `L2` | Caps at their published limits (texture sizes and levels, line widths, point sizes and sprites, polygon stipple, fragment coordinates, every vertex buffer, occlusion queries, a robust context); depth-stencil targets past the draw-mask scratch and several contexts each drawing a long program |
| `R3` | Rasterizer state: line stipple, polygon modes with culling, smooth points and lines, edge flags, clip planes as Mesa lowers them, polygon stipple and offset under LINE and POINT, flat shading |
| `captable-claims` | The published screen's ledger dump against [captable-claims.txt](../../src/gallium/mesa/poulsback/tests/captable-claims.txt), the PCI ids aside |

A case id is `SECTION/TARGET/FORMAT/key=value,...`.

A case is accepted when:

- no creation returned NULL;
- no refusal site fired;
- the context skipped nothing;
- the frame was submitted.

A case that is not accepted fails unless a row names it:

- `tests/known-failing/<ID>`: a refusal or skip of a recorded defect;
- `tests/limits/<ID>`: a legal creation refusal (GL_OUT_OF_MEMORY to the application), never a
  skipped draw.

Each file's name, its ID, is a short kebab-case description of the defect (such as `stride-level-read`);
the file starts with `# <ID>: <the defect>` lines and lists `case <glob>` lines.

A row is added only with its defect written down, never to quiet a new failure; the fix of a row
deletes its globs or its file.

Two row errors fail the section:

- XPASS: a case named by either kind of row is accepted;
- STALE: a row names no case of the section.

A run of cases a GLOB selects judges no row.

Run one case alone, traced, with its id as a glob, from the Mesa build in `BUILD_DIR/gallium/<key>/mesa-build`:

```sh
POULSBACK_TRACE=1 src/gallium/drivers/poulsback/tests/poulsback-captable F1-2d \
  ../mesa-source/src/gallium/drivers/poulsback/tests \
  'F1-2d/2d/b8g8r8a8_unorm/size=64x64,levels=1,min=N,mag=L,wrap=REPEAT'
```

`--list SECTION` prints a section's case ids.

A change to a claim changes `captable-claims`' result: write the new list with
`poulsback-captable --dump`, less the `vendor_id`, `device_id` and `pci_*` lines, into
captable-claims.txt in the same change.

The strict/UBSAN `vertex`, `fs-backend`, `use-encode`, `isp-words`,
`texture-layout`, `texture-words`, `pixel-pds` and `mte-state` C suites are
runnable here through `tools/build-userspace.py`. For example:

```sh
python3 -I -B tools/build-userspace.py --build-target host \
  --component vertex --component fs-backend --component use-encode
```

`fs-backend` takes the longest. On a slow processor several runs can share it: `--part K/N` runs
every Nth of its tests from the Kth on, K from 0, and the N runs together make the checks of a whole
one.

Their host results do not establish that an operation is connected to Mesa or
has passed on the GPU. Use the [compiler](../internals/compiler/index.md) and
[3D status](../hardware/3d.md#verification) boundaries when selecting device cases.

The USE simulator (`tests/unit/sgx_use_sim.c`) leaves a sample result pending until its wait
instruction. An eighth outstanding read, a branch or the program's end with a read in flight stop
the program ([FMAD fusion and reads](../internals/compiler/index.md)).

The `fs-backend` suite runs a padded cube's read (`padded_cube_in_use`) on the simulator, whose
texture unit is the stored cube, against a double-precision cube of the logical size: every face,
tie, logical edge, gradient rate and chain level, with the words of the 2D and power-of-two cube
reads held to their earlier hashes. The LOD that USE makes for a power-of-two cube's chain is
checked so too, with nearest and linear filters, one, two and four words a texel, and in quads that
lie on one, two or three faces.

It also runs the coordinate chain of a read the texture unit filters after a wrap in USE
(`unit_filter_chain`): REPEAT into an apron copy and the MIRRORED_REPEAT fold, sizes 1 to 2046,
exact centres, both seams and a float step past them, negative and large coordinates.

The unit's linear weights at the sampled coordinate, less the map's 1/128-texel bias, equal GL's at
the original one within 2^-11 per texel.

`unit_clamp_bias` checks the clamped form: every read of such a unit (an unchanged smooth varying,
a computed coordinate, a packed p and q, a flat varying) is a USE sample without `.skipinv` that
reaches the unit `sgx_fs_npot_bias_steps(n)` / 1024 texel higher on an NPOT axis of n texels
(14 to 16, pinned at 37, 832, 900, 1000, 1280 and 2047) and unchanged on a POT one.

### External API test selection

`gles2.spec-to-case-map` and `gl21.spec-to-case-map` require a versioned specification-to-case
mapping before claiming coverage. Retain:

- specification revision and hashes;
- suite commits, dependencies and build flags;
- platform and context configuration;
- advertised limits/extensions;
- full enumerated case names, selection hashes and a reason for each exclusion.

Include required behavior absent from a suite as explicit project tests. A family name or a passing
sample cannot substitute for that enumeration.

The [Khronos GLES registry](https://registry.khronos.org/OpenGL/index_es.php) provides GLES 2.0 and
GLSL ES 1.00 specifications. The
[desktop GL registry](https://registry.khronos.org/OpenGL/index_gl.php) supplies the OpenGL and
shading-language specifications.

Use the exact revisions selected by the contract, rather than silently moving to a newer API.

[VK-GL-CTS](https://github.com/KhronosGroup/VK-GL-CTS) contains Khronos graphics API tests and
documents its result logs, including embedded comparison images. Select an applicable GLES package.

For OpenGL 2.1, establish which GL CTS cases actually apply and supplement them with pinned Piglit
and explicit legacy requirements; the current CTS package must not be assumed to certify that older
target.

Mesa recommends applicable Piglit/dEQP regression checks in its
[submission guide](https://docs.mesa3d.org/submittingpatches.html), and lists testing utilities in
its [utilities guide](https://docs.mesa3d.org/utilities.html).

These references identify specifications and test tools. Acceptance also requires a pinned, complete
runtime case enumeration.

External suite binaries and complete external test-name files are not bundled with this repository.
Smoke and regression selections do not substitute for the complete lists.

Run API conformance suites with `MESA_SHADER_CACHE_DISABLE=true`: a program from the
[program cache](../internals/mesa/index.md#program-cache) has no compiler or linker messages, so a
result would depend on what ran before.

A result binds one exact commit and the board that produced it; host results keep their own scope.

### Hardware and API stages

The hardware stages build on each other: bootstrap, offscreen rasterization, repeated depth-tested
frames, EGL, Xorg and gears. Each stage requires its own inputs, complete output, completion and
retirement evidence.

Full API qualification covers the areas below and is separate from those stage results.

- Launch and numerical/control-flow semantics
- Geometry, rasterization and sampling
- Render targets and fragment state
- API errors, objects, contexts and synchronization
- Complete selection and repeated frames
- Desktop GL legacy behavior and additional features

Mesa may lower API behavior to programmable hardware; qualification checks the required observable
semantics and the actual hardware path.

Retain renderer, loaded library/module and shader/resource identities, raw framebuffer readback,
comparison criteria and suite logs.

Test rejected input and allocation failures, context isolation, sharing, ordered fences and
destruction under load.

No software renderer or hidden CPU raster fallback closes a hardware case.

Use deterministic scenes with numbered moving frames, texture/depth/blend changes and sampled or
failed framebuffer PNGs.

Fullscreen glxgears is useful for visible presentation and application regression, but does not
verify all shader or API behavior.

Mandatory skips, crashes, known driver failures and XFAIL results stay open; changing their label
does not satisfy required behavior. A bounded scene result must not advertise the complete target
API; formal Khronos certification is also a separate process.

<a id="wayland-research"></a>

### Wayland verification

In an Xwayland session record the X client renderer separately from the compositor's
backend, renderer and enabled outputs. For a video surface, verify decode output, plane
assignment or composition, and release as separate outcomes. The
[desktop guide](../using/desktops.md) and [playback guide](../using/playback.md) describe those paths.

Record the compositor and client versions, the [desktop configuration](../using/desktops.md),
protocols, negotiated formats and modifiers, synchronization model, loaded libraries and renderer
identities.

Test the client and compositor independently: a GPU client with a software compositor, or the
reverse, does not qualify the complete accelerated path. A nested compositor does not qualify direct
KMS presentation.

Exercise dma-buf import, acquire/release ordering, buffer reuse, damage, opaque and alpha
composition, scrolling, resize, occlusion and client disconnect.

Include invalid layouts and allocation/import failures. Check VT/session changes and compositor
teardown for scanout lifetime and resource leaks. Retain reference images, raw captures, protocol
traces, kernel events and resource accounting.

Use the [Wayland protocol](https://wayland.freedesktop.org/docs/html/apa.html) to distinguish frame
pacing from buffer release. A frame callback is a drawing hint, not proof of presentation or
retirement; also honor negotiated release fences when explicit synchronization is used.

CPU rendering to `wl_shm` may test protocol behavior within its CPU scope. Keep the test selection
and its output oracle with each result.

## Offscreen rasterization

Frames reach the GPU through the
[GPU engine](../internals/kernel/engine.md#p3-engine) and are checked on the device.

## Video

The [video component](../internals/video/va-driver.md) owns firmware, descriptor and transport interfaces.
This procedure covers MPEG-2, the other decoded profiles and video processing.

### CPU checks

These components of the CPU runner run strict and UBSAN tests. Their suites check layouts,
boundaries, transactional rejection and ring expectations.

| Component | Suite |
| --- | --- |
| `msvdx-proto` | [message, stream and ring](../../tests/unit/test_msvdx_proto.c) (every vector of `tests/vectors/msvdx-video`) |
| `msvdx-s3` | [S3 state check](../../tests/unit/test_msvdx_s3.c) (the RENDEC re-read sequences of the recorded runs, every HOLD case and the recovery cap) |
| `msvdx-hw` | [firmware loader, rings and reset](../../tests/kernel/test_msvdx_hw.c) |
| `video-decode` | [the program for a machine](../../tests/unit/test_video_decode.c) on a kernel without hardware |

```sh
python3 -I -B tools/build-userspace.py --build-target host \
  --component msvdx-proto --component msvdx-s3 --component msvdx-hw
```

Tests check:

- exact layouts/lengths and noncanonical packets;
- descriptor bounds;
- transactional stream failure;
- ownership/epoch/access/range/alias errors;
- 10,000 independently checked ring-index states.

The loader suite runs the module's own loader and built-in image on a register model: every word at
its place and read back, and an error for:

- a word that reads back wrong;
- a busy RAM window or core register port;
- a missing or wrong signature.

See [building](building.md) for execution and retained result reports.

The register model runs no firmware. Device consumption,
completion and decoded planes are checked by the hardware stages below.

### One picture on a machine

[video-decode.c](../../tests/device/video-decode.c) decodes a picture that it holds itself, with the VA
driver's own code on the kernel's video requests, and compares every byte. It is one static binary and
needs no libva, player or display server; its first lines give the command that builds it.

```sh
./video-decode --until info    # VIDEO_INFO alone; the first one starts the decoder's firmware
./video-decode --until build   # buffers and commands, which are not sent
./video-decode mpeg2-i         # one MPEG-2 intra picture of 176x144
./video-decode --repeat 100 mpeg2-i
```

It names each step before it takes it and tells what the kernel answers.

| Judged | |
| --- | --- |
| Every byte of the picture | The first ten wrong ones are told |
| 64 KiB before the surface and 64 KiB behind its last row | They must stay as they were |
| The interrupt | A picture that takes a second or more had none: the kernel then finds it finished after two seconds |
| `resets` and `failed` of VIDEO_INFO | They must not rise. One reset for the first picture may be for what the decoder did before, so it is told and one more picture is decoded, for which there may be none. If that first picture was sent twice, the kernel log has `MSVDX CMD_FAILED` |

A failure ends the program with exit status 1. Status 3 is a HOLD: the decoder is lost until the
machine is restarted, and the program sends it nothing more.

Only told: the writes beside the picture, in the same rows, and below it up to the 32nd row; the time
of each picture; a file that `--save` could not write. `--save FILE` keeps the surface's whole buffer
of the last picture, after the comparison.

`--class images` puts the surface where the texture unit of a core without a 2D core reads; a kernel
that decodes into general buffers alone refuses the submission.

Each block of `mpeg2-i` has a DC coefficient alone, and the exact value of each pixel is at most a
quarter from the expected one. A decoder whose inverse transform errs by less than a quarter makes
exactly these bytes. IEEE 1180 does not ask for that much, so a picture that is off by one can also
come from a decoder within it. `--stream FILE` writes the picture as a stream, for a comparison with a
software decoder on any computer:

```sh
./video-decode --stream picture.m2v
ffmpeg -i picture.m2v -f rawvideo -pix_fmt nv12 picture.nv12
```

#### Case files

`--case FILE` decodes pictures that belong together, with surfaces of the program's own for their
references. [tests/vectors/video-decode](../../tests/vectors/video-decode/README.md) has the files and
says what each one tests.

```sh
./video-decode --case mpeg2-p.case                            # by the checksum of each picture
./video-decode --case mpeg2-p.case --pictures mpeg2-p.nv12    # by the pictures themselves
```

| Codec | A picture passes when |
| --- | --- |
| H.264, VC-1 | it is right in every byte: the standards define them all |
| MPEG-2, MPEG-4 | it is right in every byte or, with `--pictures`, no sample differs by more than 2 (D + 1) and the mean square of a plane is at most 0.08 (D + 1)², after D predictions in a row |

The limits are chosen after IEEE 1180, not proved by it. In its test with random blocks the inverse
transform of a decoder may be off by at most 1 against the exact one, and by 0.02 in the mean
square: twice as much and four times as much for two decoders, and more with each prediction, which
adds its own difference to the one of its reference. The blocks of a picture are not random. A right
decoder may be outside the limits where many values are exact halves, and a fault that changes the
last bit alone may be inside: inverted rounding of the vectors in every P picture of `mpeg4-p.case`
is. There is no limit for a block. After each picture the program tells how many samples differ, the
largest difference, the mean squares, and whether it was judged by the checksum or with the picture.
On an SGX535 the MPEG-2 and MPEG-4 cases differed by 1 at most, with mean squares up to 0.0031 for
luma and 0.0050 for chroma: far more than that is worth a look, even inside the limits.
`PASS, within the tolerance` at the end says that some picture is not byte for byte the expected
one.

A case can also hold a picture that the driver has to refuse, with the VA status that it must answer. The
program sends nothing for it, even if the driver would:

| Refused | VA status |
| --- | --- |
| MPEG-4 with data partitioning or reversible codes | `UNSUPPORTED_PROFILE` |
| MPEG-4 with global motion of two or more warping points | `DECODING_ERROR` |
| MPEG-4 video packets in a B picture or outside Simple profile | `DECODING_ERROR` |

The component `video-decode` runs the program on a kernel without hardware, which writes the picture
when it is waited for. The submission must pass the kernel's validator and name the picture's
slices, the parameters must say what the stream's headers say, and each planted fault must be found.
The kernel here knows only the parameters of a case file, so the test gives a copy of the file other
pictures and their sums: it proves the submissions, the references and the judgement, not the
decoded pictures. With a case file and its pictures as arguments the test runs that case alone.

### MPEG-2 checks

Freeze `mpeg2.profile-matrix` first: advertised codec/profile/level, dimensions, chroma, interlace,
surface layout and performance configurations must have identified input streams and predetermined
reference criteria.

Retain each stream's original bytes, provenance, hash and reference-decoder identity.

Resolution/frame-rate probes in the contract are experiments, not support promises. A filename,
container label or a player choosing a codec is inadequate stream identification.

Record expected coded pictures, pictures submitted by the frontend, completed decoded pictures and
presented frames separately.

Check the final picture at end-of-stream and after decoder drain against the selected stream's
reference. A picture never submitted by the player is not evidence of a GPU decode drop.

| Purpose | Contract case |
| --- | --- |
| Firmware/KMD pairing, MTX transport and completion | `mpeg2.firmware-pair` |
| One independently known intra frame | `mpeg2.first-intra` |
| Prediction and reference ordering | `mpeg2.prediction-sequences` |
| Fields, crop, chroma and surface strides | `mpeg2.surface-layouts` |
| Malformed input, resources and concurrent contexts | `mpeg2.decode-error-matrix` |
| Truthful VA-API queries and configuration | `mpeg2.vaapi-configurations` |
| Decode correctness followed by visible playback | `mpeg2.headless-then-visible` |
| Declared realtime configurations and sustained playback | `mpeg2.playback-long` |

Decoded-frame correctness requires authenticated firmware/host compatibility, owned command and
frame resources, ring publication, actual device completion and certified release. Retain
transport/events and resource accounting alongside every decoded plane.

Compare coded and visible dimensions, crop, stride and plane offsets. Freeze defined samples,
permitted device padding writes and forbidden guards; check every applicable Y/U/V sample and
forbidden byte.

Fix normative tolerance before hardware execution; disagreement between software IDCT
implementations does not authorize an arbitrary blanket tolerance.

Exercise malformed streams and failed allocation/publication as well as valid pictures. Keep primary
decode and cleanup errors distinct; uncertain completion retains resources in HOLD.

Check reference surfaces, context isolation and reuse only after their ownership and retirement
conditions have been established.

VA-API capabilities must describe actual supported configurations. Opening a VA driver, obtaining a
capability string or software-decoding through a fallback cannot close hardware decode cells.

### Visible playback and performance

Prove headless output planes first, then present those same decoded surfaces. Retain PTS and frame
IDs with submitted/completed/presented, duplicate and drop counters and an explicit presentation
timebase.

Save every correctness surface and its comparison; retain framebuffer PNGs and frame indexes
according to the selected case's capture rule.

Color conversion and presentation need their own comparison, so a visually plausible RGB screenshot
cannot replace Y/U/V checks.

The playback acceptance run plays each clip of its declared set on the hardware
decode path and judges it by three limits:

- no dropped or delayed frame after the first second;
- at most 5 dropped frames in the first second, which are reported;
- a wall-clock frame rate of at least 0.97 times the stream's media frame rate.

A clip that leaves hardware decode, returns an error or stalls fails. MPEG-4 Part 2 under
mpv is reported, not judged, because mpv decodes it in software ([MPEG-4 Part 2 under mpv](../using/playback.md#mpeg-4-part-2-under-mpv)).

Decode corruption, late presentation and insufficient sustained throughput are different findings.
Realtime claims require the specific advertised configuration to meet the contract under recorded
CPU, memory and power-source conditions.

AC transitions and thermal/kernel observations accompany latency and drop measurements under
[diagnostic rules](diagnostics.md).

Do not invent GPU utilization or watt readings when the device exposes no qualified counter.

H.264 and VC-1 repeat the relevant profile, transport, plane, lifecycle and
presentation gates in their own contract domains. Video processing is separate
from decode.
