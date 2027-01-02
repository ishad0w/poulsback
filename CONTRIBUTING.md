# Contributing to poulsback

<a id="ways-to-help"></a>

Questions, small fixes and unfinished ideas are useful starting points. Share
what you saw, improve an explanation or send a focused patch. Use
[Support](SUPPORT.md) for reports and patch routes, and report suspected
vulnerabilities privately through [Security](SECURITY.md). Please follow the
[code of conduct](CODE_OF_CONDUCT.md).

<a id="finding-your-way-around"></a>

The [map](MAP.md) names the component owners. [Building](docs/development/building.md)
and [Tests](docs/development/tests.md) cover dependencies and checks.

## Preparing a pull request

1. Name the starting revision. Explain the problem, change and compatibility
   impact. Include a small reproducer when useful.
2. Follow the [local formatting rules](docs/development/building.md#source-formatting) and
   update the owner page in the same commit when behaviour or an interface changes.
3. Run the relevant checks, report what ran and mention missing dependencies
   or hardware. Discuss large changes early.
4. Give the pull request a [title](#pull-request-titles) that says what it changes and where.

### Pull request titles

A title has the form `type(area): summary`, for example
`perf(video): scan MPEG-4 packets in cached memory`, so that pull requests can be found by
component and by kind of change.

- **Type:** `feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `build` or `chore`.
- **Area:** `kernel`, `display` (DRM/KMS), `mesa`, `compiler`, `raster`, `xorg` (the DDX),
  `video` (MSVDX and VA-API), `packaging`, `benchmark`, `tests`, `docs`, `devices` or `tools`.
  [`.github/areas.json`](.github/areas.json) lists the paths of each. Name the main one; the
  change must touch it.
- A `docs` or `test` title may name the area it is about, such as `docs(video): …`, or leave the
  area out.

Labels follow by themselves: `type:…` from the title, `area:…` from the changed paths and from the
area a `docs` or `test` title names. `docs`, `devices` and `tests` are area labels only when
nothing else changes or the title names them. `sgx:535` and `sgx:545` mark a change of one GPU
core's own files, `sgx:core` one of GPU code that serves both, and a pull request can have several.
A title that says `SGX535` or `SGX545` adds that core's label: name the core where a change concerns
one of them, as most such changes are in files that serve both. Give a revert a title of this form
too, in place of GitHub's `Revert "…"`.

Not sure about the title? Open the pull request anyway: the check suggests one, and a maintainer
can change it. To check a title first:

```sh
python3 -I -B tools/pr-title.py check "fix(video): short summary"
```

Commit subjects keep the form `area: summary`, with the same areas.

## Verification

For documentation changes, follow the [documentation checks](docs/development/tests.md#selecting-checks),
including the project regression. Build the site from the virtual environment of the pinned
[site dependencies](requirements-docs.txt), as
[Documentation checks](docs/development/tests.md#documentation-checks) describes:

```sh
mkdocs build --strict
```

For code changes, [select the relevant tests](docs/development/tests.md#selecting-checks) and
[run the full checks](docs/development/tests.md#run-checks); GitHub runs them too
([checks on GitHub](docs/development/tests.md#checks-on-github)).

Report build, CPU, kernel runtime, GPU and presentation results separately. Include machine and
loaded runtime identities for hardware results. A hardware experiment needs identified sources,
a prediction and a [recovery procedure](docs/development/diagnostics.md). Discuss unfamiliar
experiments before running them.

## Authorship, licences and sources

You retain the rights you hold in your contribution. Preserve applicable copyright
and permission notices, and add new copyright notices alongside existing ones.
Identify the origin, version and licence of adapted material. See
[Notices](NOTICES.md) and the [SPDX convention](AGENTS.md#licensing). Hardware work
follows the [source guide](docs/re/sources.md) and [publication rules](docs/re/publication.md).

<a id="credit"></a>

Maintainers preserve authorship and agreed coauthor credit. See
[contributor credit](AUTHORS.md#contribution-credit) for adding names with consent.
Describe material AI assistance in the pull request. The submitter is responsible
for the change and its verification.
