#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Fetch or copy the pinned Linux archive and verify the upstream signature."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kernel_source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path, help="New output directory")
    parser.add_argument(
        "--inputs", type=Path, help="Read archive and signature from this directory"
    )
    parser.add_argument(
        "--series",
        choices=kernel_source.all_series(),
        default=kernel_source.SERIES,
        help="The kernel series (default: %(default)s)",
    )
    parser.add_argument(
        "--extract", action="store_true", help="Also extract pristine Linux sources"
    )
    args = parser.parse_args()
    try:
        report = kernel_source.fetch(
            args.output, args.inputs, extract=args.extract, series=args.series
        )
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
