#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Run the suite's own lintian over every package of a matrix Debian candidate.

The candidate is mounted read-only into a disposable container of the target's
build image, as its manifest names it, which installs lintian from the suite's
mirror. Every tag is written to OUTPUT; errors and warnings fail the check.
"""

import argparse
import json
from pathlib import Path
import subprocess


SCRIPT = r"""
set -eu
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq && apt-get install -y -qq --no-install-recommends lintian >/dev/null
lintian --version
status=0
lintian --no-tag-display-limit --display-info  \
    /candidate/pool/main/*.deb || status=$?
# 0 clean, 1 fail-level tags (counted below), anything else a run-time error.
test "$status" -le 1
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cell", type=Path, help="Matrix Debian target output")
    parser.add_argument("output", type=Path, help="Tag list to write")
    args = parser.parse_args()
    cell = args.cell.resolve()
    manifest = json.loads((cell / "manifest.json").read_text())
    image = manifest["image"]  # the target's build image, as the producer used it
    result = subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "--pull=never",
            "--memory=4g",
            "--pids-limit=256",
            "--user=0:0",
            "-v",
            f"{cell / 'candidate'}:/candidate:ro",
            image,
            "sh",
            "-ec",
            SCRIPT,
        ],
        capture_output=True,
        text=True,
    )
    if result.returncode:  # a lintian run-time error checked nothing: a tool error, not clean
        raise SystemExit(
            f"lintian: tool error (status {result.returncode})\n{result.stderr[-2000:]}"
        )
    args.output.write_text(result.stdout + result.stderr)
    tags = [line for line in result.stdout.splitlines() if line[:2] in ("E:", "W:", "I:", "P:")]
    counts = {kind: sum(t.startswith(kind) for t in tags) for kind in ("E:", "W:", "I:", "P:")}
    print(f"lintian {manifest['target']}: {counts} ({args.output})")
    if counts["E:"] or counts["W:"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
