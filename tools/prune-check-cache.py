#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Keep the pre-commit hook's host-suite cache to the last hour.

See docs/development/tests.md#pre-commit-hook.

Run by tools/pre-commit under its lock, before `make check`: removes the build runs older than
MINUTES except the newest, and the objects older than MINUTES that no kept run's report names
(an object's .o and .json share its key).

usage: prune-check-cache.py CACHE [--minutes 60]
"""

import argparse
import json
from pathlib import Path
import shutil
import sys
import time


def prune(cache, minutes, now=None):
    """Remove what the next check does not need; return (runs, object files) removed."""
    limit = (time.time() if now is None else now) - minutes * 60
    runs = sorted(
        (path for path in (cache / "runs").glob("*") if path.name.isdigit()),
        key=lambda path: int(path.name),
    )
    old = [path for path in runs[:-1] if path.stat().st_mtime < limit]
    for path in old:
        shutil.rmtree(path)
    named = set()
    for path in (path for path in runs if path not in old):
        try:
            named.update(
                row["key"] for row in json.loads((path / "report.json").read_text())["objects"]
            )
        except (OSError, ValueError, KeyError, TypeError):
            continue
    objects = [
        path
        for path in (cache / "objects").glob("*/*")
        if path.stem not in named and path.stat().st_mtime < limit
    ]
    for path in objects:
        path.unlink()
    return len(old), len(objects)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("cache", type=Path)
    parser.add_argument("--minutes", type=float, default=60.0)
    args = parser.parse_args(argv)
    runs, objects = prune(args.cache, args.minutes)
    if runs or objects:
        print(
            f"pre-commit: pruned {runs} runs, {objects} object files over {args.minutes:g} min old"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
