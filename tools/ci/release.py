#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Close a packages run (.github/workflows/packages.yml): write release-linux-<series>.json for the
targets that built, SHA256SUMS over every file of the release, one copy of each corresponding-source
archive, and a Markdown summary of the targets on stdout. Exits 1 when a planned target did not build,
a built one failed its checks, or a built target's kernel or graphics sources, or those of the
applications it built, are not named in its manifest or not among the archives."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
# What packaging/tests/package-check.py writes for a target without problems.
PASSED = ("PASS (lint, install)", "PASS (lint, install, relations)")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="The downloaded target artifacts (matrix layout)")
    parser.add_argument("sources", type=Path, help="The downloaded corresponding sources")
    parser.add_argument("--series", required=True, help="JSON list of kernel series")
    parser.add_argument("--build-epoch", required=True, type=int)
    parser.add_argument("--release-dir", required=True, type=Path)
    parser.add_argument("--sources-dir", required=True, type=Path)
    parser.add_argument(
        "--cells", required=True, help="The plan's JSON list of target and series cells"
    )
    options = parser.parse_args()
    out = options.out.resolve()
    release = options.release_dir.resolve()
    release.mkdir(parents=True)
    rows, built, named = [], {}, {}
    for series in json.loads(options.series):
        cells = sorted(p for p in out.glob(f"*-linux-{series}") if (p / "manifest.json").is_file())
        if cells:
            subprocess.run(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    str(ROOT / "packaging/build.py"),
                    "--stage",
                    "release",
                    "--series",
                    series,
                    "--build-epoch",
                    str(options.build_epoch),
                    "--inputs",
                    str(out),
                    "--output",
                    str(out),
                ],
                check=True,
            )
            name = f"release-linux-{series}.json"
            (release / name).write_bytes((out / name).read_bytes())
        for cell in cells:
            manifest = json.loads((cell / "manifest.json").read_text())
            result = cell / "checks/result.txt"
            verdict = result.read_text().strip() if result.is_file() else ""
            verdict = verdict or "not checked"
            packages = [p for p in (cell / "candidate").rglob("*") if p.is_file()]
            size = sum(p.stat().st_size for p in packages) / 2**20
            images = ", ".join(
                f"{role} `{ref}`" for role, ref in manifest.get("build_images", {}).items()
            )
            rows.append(
                f"| {cell.name} | {len(packages)} files, {size:.0f} MiB | {verdict.splitlines()[0]} | {images} |"
            )
            built[cell.name] = verdict
            sources = ["corresponding_source", "graphics_source"]
            sources += ["apps_source"] if manifest.get("apps") else []
            named[cell.name] = {key: manifest.get(key) for key in sources}
    sums = []
    for path in sorted(out.rglob("*")):
        if path.is_file() and "checks" not in path.relative_to(out).parts:
            sums.append(f"{digest(path)}  {path.relative_to(out).as_posix()}")
    (release / "SHA256SUMS").write_text("".join(f"{line}\n" for line in sums))
    # Corresponding sources: one copy of each distinct archive.
    kept = options.sources_dir.resolve()
    kept.mkdir(parents=True)
    seen = {}
    for path in sorted(options.sources.rglob("*.tar")):
        key = digest(path)
        if key not in seen:
            seen[key] = (
                path.name if path.name not in seen.values() else f"{path.parent.name}-{path.name}"
            )
            os.link(path, kept / seen[key])
    (kept / "SHA256SUMS").write_text("".join(f"{k}  {v}\n" for k, v in seen.items()))
    print("| Target | Candidate | Lint and install | Build images |")
    print("| --- | --- | --- | --- |")
    planned = [f"{c['target']}-linux-{c['series']}" for c in json.loads(options.cells)]
    missing = [name for name in planned if name not in built]
    rows += [f"| {name} | not built | not checked | |" for name in missing]
    lost = [
        f"| {name} | no archive for {key} | | |"
        for name, archives in named.items()
        for key, value in archives.items()
        if value not in seen
    ]
    rows += lost
    print("\n".join(rows) or "| (no target built) | | | |")
    if missing or lost or not built or any(v not in PASSED for v in built.values()):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
