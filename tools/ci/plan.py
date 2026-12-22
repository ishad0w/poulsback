#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Plan a packages run (.github/workflows/packages.yml) as GitHub output lines: the target x kernel
series matrix, the kernel series, one build epoch for every job (the commit's committer time, so a
rerun gives the same versions), the release id and the targets whose build images are missing."""

import argparse
from datetime import datetime, timezone
import importlib.util
import json
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[2]
KERNEL_TARGET = "debian-12-i386"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def plan(registry, check_registry=True, only=None, commit=None, epoch=None):
    """The run's plan; COMMIT and EPOCH (its commit time) default to the checkout's HEAD, so a tree
    without .git (an exported one, such as a release archive) passes them."""
    images = load("poulsback_images", "packaging/images/images.py")
    renderer = load("poulsback_render_packages", "packaging/tools/render-packages.py")
    kernel_source = load("poulsback_kernel_source", "tools/kernel_source.py")
    lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
    if commit is None:
        commit = subprocess.check_output(
            ["git", "-C", str(ROOT), "rev-parse", "HEAD"], text=True
        ).strip()
    if epoch is None:
        epoch = int(
            subprocess.check_output(
                ["git", "-C", str(ROOT), "show", "-s", "--format=%ct", commit], text=True
            )
        )
    targets = images.enabled_targets()
    if only:
        unknown = set(only) - set(targets)
        if unknown:
            raise SystemExit(f"not enabled targets: {sorted(unknown)}")
        targets = [name for name in targets if name in only]
    cells = [
        {"target": name, "series": series}
        for name in targets
        for series in lock["targets"][name]["kernel_series"]
    ]
    series = sorted({cell["series"] for cell in cells})
    kernel_lock = kernel_source.series_directory(series[0], ROOT) / "sources.lock.json"
    kernel_base = json.loads(kernel_lock.read_text())["version"]
    stamp = datetime.fromtimestamp(epoch, timezone.utc)
    release_id = renderer.versions(stamp, commit, kernel_base)["release_id"]
    missing = []
    # The kernel builds in the Debian 12 images, whichever targets run.
    image_targets = list(dict.fromkeys([*targets, KERNEL_TARGET]))
    if check_registry:
        missing = [
            name
            for name in image_targets
            if not all(
                images.exists(ref) for ref in images.references(registry, name)["roles"].values()
            )
        ]
    return {
        "cells": cells,
        "series": series,
        "epoch": epoch,
        "release_id": release_id,
        "missing": missing,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", required=True, help="e.g. ghcr.io/OWNER")
    parser.add_argument("--offline", action="store_true", help="do not ask the registry")
    parser.add_argument("--targets", help="comma-separated subset of the enabled targets")
    options = parser.parse_args()
    only = options.targets.split(",") if options.targets else None
    result = plan(options.registry.rstrip("/").lower(), not options.offline, only)
    result["registry"] = options.registry.rstrip("/").lower()
    for key, value in result.items():
        print(f"{key}={value if isinstance(value, (int, str)) else json.dumps(value)}")


if __name__ == "__main__":
    main()
