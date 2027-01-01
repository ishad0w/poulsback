# Agent guide

Read this file, then [MEMORY.md](MEMORY.md) for the working context and
[MAP.md](MAP.md) to find a component's documentation and tests.

## Before changing code

1. Inspect `git status`, the recent log and the working diff; keep other work's changes.
2. Read the affected component in MAP and its implementation. For a hardware
   question, start from the [hardware evidence methods](docs/re/methods.md).
3. Separate what the source builds, what an experiment observed and what the
   public interface admits. Evidence qualifies only its recorded source and device.

## Rules

- **Standalone builds and tests.** Keep all project-specific tools, fixtures, and
  build inputs required by standard build and test commands in this repository,
  or fetch them as declared, pinned dependencies.
- **Build configuration.** Keep one product build. Add a parameter, flag or option
  only when the supported configuration needs one. `POULSBACK_SELFCHECK` (debug builds, host tests)
  is the only
  compile-time selector; no endpoint per implementation step. Debug output goes
  through the single `debug` module parameter ([diagnostics](docs/development/diagnostics.md))
  and `POULSBACK_TRACE` and `POULSBACK_METRICS` in userspace.
- **Placement.** The GPU (3D or 2D core) by default. The CPU only where the
  hardware cannot (cited source) or measurements show the CPU is faster on the applicable boards;
  chosen up front, exact, counted, and a row in [CPU routes](docs/internals/mesa/index.md#cpu-routes).
  A known refusal before submission may take a CPU route; unknown GPU state stays
  HOLD. Capacity errors flush, wait, retry or split; their one retry owner is the
  layer that can free or split, the others pass them on. Only EIO or unknown GPU
  state stops a context. Never silently skip a legal request on an advertised path;
  advertise only what has a path. GPU-specific fast paths (texture formats,
  compression, layouts) are welcome.
- **Validate once, at the trust boundary.** Always check ioctl and CSO input (sizes,
  handles, ownership, arithmetic, packet fields); hot paths (render, submit, compiler,
  flip) validate once, and nothing checks states its callers rule out. Re-verifying
  the driver's own data (frozen copies, recompile-and-compare, "nothing changed
  during this call") compiles only with `POULSBACK_SELFCHECK`. Hardware gates and
  HOLD stay.
- **Keep it simple.** One mechanism per concern, one path per job; a special case
  needs a recorded hardware or decision reason. Reuse before adding: an abstraction
  needs two real users (no forward-only wrappers or layer per call); share a helper
  only for the same meaning, not similar text. If it can be much shorter with the same
  behaviour, write it short. Every changed line traces to the feature: delete dead
  code in what you change, never flag it off; unrelated dead code gets its own commit
  or a review note, never a drive-by removal. Split files only at responsibility
  boundaries, never for a line count, and never into an `.inc` only the old file
  includes. Comments state invariants and ownership, not the implementation.
- **Performance ratchet.** Each device has a baseline measured at production
  debug=0; it only moves up. A metric fails only past max(5 %, its band) per change,
  and a device's cumulative drift since the fixed reference stays within max(5 %,
  band); either failure blocks the change; explain it by profiling matched frames. A
  deliberate cost needs a recorded win in exchange, stated in the commit message.
  GPU-specific fast paths are welcome under the placement rule.
  [Performance measurement](docs/development/performance.md) defines the workloads and
  measurements behind each performance result. The reference and the bands are the
  maintainer's measurements: without them, measure before and after the change on one
  board and report both.
- **A plain draw pays for nothing rare.** In a draw a rare feature asks one flag, which its own state
  sets, never its whole test. `make check-gallium` counts the instructions of a few plain draws
  against [draw-price.txt](src/gallium/mesa/poulsback/tests/draw-price.txt)
  ([how](docs/development/tests.md#price-of-a-plain-draw)): a number there rises only for a cost that
  every draw needs, in the commit that brings it and with the reason in its message, and follows
  every fall.
- **Whole-operation preparation.** Keep failure atomicity, every resource budget
  and HOLD ownership. Render prepares once per batch, never once per glyph.
- **Hardware care.** Outside the driver's own
  [SGX recovery](docs/architecture/lifetime.md#sgx-recovery), an unknown GPU outcome
  keeps its resources in HOLD: no retry, reset, unload or release. A known outcome is not unknown: a
  job whose client exits still finishes and releases normally. Use only clock settings and power
  sequences supported by evidence for the platform. On the Fujitsu Q550, keep the stock
  gma500 operating range unless a measurement qualifies a change.
- **Hardware facts come from sources.** Resolve a hardware question from the matched
  EMGD/PSB producer and consumer before probing the device; never brute-force
  registers, flags or packet values. Written source-backed predictions are required only
  for kernel, register, new packet and other hardware-programming changes.
  Ordinary Mesa/compiler correctness work using established contracts needs the
  relevant test list, not per-shader prediction documents or long pre-run receipts.
- **Current state only.** History is Git; notes about past states and how the work went stay
  outside the repository: no dated notes or chronology ("as of" a past state, "since <date>"),
  quoted decisions, review, lane or series tags, names of AI agents or agent tooling, working
  notes, landing mechanics, run evidence or lab notebooks. Dates that are data stay: SPDX
  copyright years, reproducibility pins, release identifiers in examples and upgrade notes
  between public releases.
- **Stands alone.** Product files, comments, tests and docs name and rely on nothing outside the
  repository that a developer happens to use: no maintainer's test bench, its boards as a bench,
  runners, hosts, queues or procedures, and no contributor's own tooling. Tested boards appear as
  products on their device pages; everything else a check needs is in the tree or a declared,
  pinned input.
- **Errors.** A bug fix starts from a test that reproduces it (host test, replay or
  a recorded failure), never a deliberate device HOLD. Keep primary and cleanup
  errors separate; mark error origins with `POULSBACK_ERRSITE()`.
- **UAPI.** No raw MMIO, physical addresses or unchecked packets. Keep versioned
  layouts and values when renaming.
- **Style.** Kernel conventions in kernel code, the local style elsewhere; `make check` holds
  every source of ours to the pinned formatters and every shell script to ShellCheck; vendored
  sources keep their upstream style
  ([source formatting](docs/development/building.md#source-formatting)).
  Keep strict C warnings; check Python with the existing Ruff rules.

## Verification

- Run `make check` for product changes. It runs the documentation and link
  checker, Python regressions, strict and UBSAN host C suites, and quality gates.
  Use the [declared build dependencies](docs/development/building.md) in a standalone checkout.
- Mesa-side changes also need their Gallium fixtures; kernel changes a module build
  (the stack bound is checked on every build) and, for the frame path, a test on a
  supported board. Device results, presentation, performance and conformance are separate
  scopes from CPU results; a CPU pass is never a GPU claim.
- Documentation-only changes need `python3 -I -B tools/check-project.py check` and
  `git diff --check`, no hardware test.
- **Quality gates** ([tests](docs/development/tests.md#quality-gates)): no new dead, test-only or
  unbuilt code, clone, warning or stale name; size is only reported. A fix deletes its
  `quality-debts.txt` entry in the same commit; a count only falls. A new entry only
  continues one the same commit removes (a moved function) or records a hit that a change to
  the gates finds in unchanged code, never to pass a check, except a `SAME-TEXT` clones entry
  (same text, different meaning; one-line reason), which may also rise. `kernel/gma500/` entered
  [once](docs/development/tests.md#pre-commit-hook) with functions that no host test runs.
- The pre-commit hook checks the staged tree; never stash, never `--no-verify`.
- A pull request title is `type(area): summary`
  ([titles](CONTRIBUTING.md#pull-request-titles)); check it before opening.

## Documentation

When code or a contract changes, update its owner page in the same commit.
[MAP](MAP.md) names the owner. A nearby code comment explains a local invariant.
The owner page tells readers how the changed behaviour works, its limits and
how to check it. Link to that page when another component depends on the contract.

**Text lives and dies with its code.** Documents and comments are part of a change, from the
first line of a feature to its removal. In the same commit:

- **Added:** the owner page says what a user or a developer needs of it: what it does, its
  limits, how to check it. A comment states the invariant that the code cannot show. A new
  component gets its row in MAP.
- **Changed:** every sentence about the old behaviour is corrected, also in files the change
  does not touch.
- **Removed:** its comments, its paragraph, table rows, options, examples, links to it and
  its row in MAP go too. No text remains that explains what is no longer there.
- **Moved or renamed:** the text moves to the new owner page, and links and paths follow.

To find these places, `git grep` the old names, numbers and messages in documents, comments,
tests, help texts and packaging. Then read the owner page's sections about the behaviour and
the pages that link to them, because many describe it without naming a function, and the
comments of the changed functions, of their declarations and of their callers.

**Review covers the text.** Somebody who did not write the change asks three questions:

1. Where was it described? Each of these places is corrected or gone.
2. Where should it be described? The owner page and the comment that a reader would look for
   exist; what the code already says plainly needs none.
3. Is the text true? Each statement in the touched sections, comments and commit message is
   compared with the code.

A wrong, missing or left-over text is reported like a wrong line of code. The `stale` gate finds
only names that are gone; whether a sentence is still true, only a reader can tell.

Keep each hardware fact on the page linked by its [claim ID](docs/re/register.md).
Identify its [source class](docs/re/methods.md) and follow the
[publication rules](docs/re/publication.md). For build and test procedures, give commands
a reader can run from this checkout, and name the hardware or public tools they need.
Remove instructions for retired interfaces. Update [MEMORY](MEMORY.md) when a working
boundary or decision changes. Keep private paths and raw research outside the public guides.

**Per-device pages ([Devices](docs/devices/index.md)).** Each tested machine model has a page in
`docs/devices/<form factor>/` holding its hardware identity, boot requirements, support status, model-level
quirks and latest measured baselines ([device metrics](docs/development/device-metrics.md)):

- Before debugging or changing behaviour tied to a specific board, read its page in
  [Devices](docs/devices/index.md) first.
- Whenever a change or a verified measurement on the board establishes, changes or invalidates
  a board's support status, boot parameters, model quirk or latest measured metric, update that
  board's page in the same commit (replacing the existing row in place for each
  `(Metric ID, Variant, OS / stack, Conditions)` key; Git holds history). Its version cell names
  the first release that contains the measured code, never a commit hash.
- Keep chipset-wide contracts and `HW-*` claim rationales on their owner pages in `docs/hardware/`
  and `docs/internals/`; never copy per-board tables or quirks into component docs — put them on
  the device page and link to its canonical section anchor.
- Never put private hostnames, local IP addresses, private paths, internal test-run IDs or
  single-unit hardware defects into public device pages.

## Commands

| Task | Command |
| --- | --- |
| Full checks | `make check` |
| Host test suites | `make test` |
| Documentation and links | `python3 -I -B tools/check-project.py check` |
| Documentation site | `build/docs-venv/bin/mkdocs build --strict` with [requirements-docs.txt](requirements-docs.txt) and the site hook `tools/mkdocs_site_links.py`, see [Documentation checks](docs/development/tests.md#documentation-checks) |
| Lint / format changed files | `make lint FILES="…"`, `make format FILES="…"` |
| Builds, kernel and Mesa | [Building](docs/development/building.md), then the component in MAP |
| Check image of the GitHub check | `tools/ci/check-image.sh`, see [Checks on GitHub](docs/development/tests.md#checks-on-github) |
| Packages run on GitHub | `tools/ci/plan.py`, `tools/ci/free-disk.sh`, `tools/ci/release.py` in [packages.yml](.github/workflows/packages.yml), see [Packages on GitHub](docs/development/building.md#packages-on-github) |
| Reference kernel container (manual) | `docker buildx build --platform linux/386 --file tools/ci/Dockerfile.kernel …`, see [Building](docs/development/building.md#reference-kernel-container) |
| Before committing | `git diff --check`, `git diff --stat` and the affected diff |
| Before opening a pull request | `python3 -I -B tools/pr-title.py check "type(area): summary"` |
| Slow quality gates (links, LTO) | `make check-reach`; with host coverage `make coverage` |
| Install the pre-commit hook | `ln -sf ../../tools/pre-commit .git/hooks/pre-commit` |

## Licensing

Project-authored code, scripts included, carries a short SPDX header:

```text
SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
SPDX-License-Identifier: MIT
```

Documentation, GitHub files and tool configuration carry none; the root license covers them.

Keep third-party notices and licenses; never relabel third-party or uncertain code
as MIT. Kernel files keep the license identifier on the first commentable line.
[NOTICES](NOTICES.md) owns exceptions and open licensing questions; the root
[LICENSE](LICENSE) covers project-owned MIT files.

Preserve contributor credit under [Contributing](CONTRIBUTING.md) and
[Authors](AUTHORS.md).
[NOTICES](NOTICES.md#authorship-and-redistribution)
owns redistribution guidance, and [TRADEMARK](TRADEMARK.md) owns project identity.

## Boundaries

Normal builds and tests never load modules, submit GPU work, reboot devices or run
vendor binaries. Kernel, register, new packet and other hardware-programming
experiments need an explicit procedure with source-backed inputs, predicted
outcomes and resource-retention rules. Other correctness runs use their test list
and the ordinary resource-retention rules.
Derive implementations from checked contracts, not from copied third-party code.
