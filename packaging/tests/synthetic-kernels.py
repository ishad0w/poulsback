#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Package a chain of newer releases of one matrix cell, for the cleanup test.

Each synthetic release reuses the cell's kernel and graphics payload under a new
release identity (the cell's build time plus N seconds, so every version grammar
moves forward exactly as a real rebuild would) and goes through the same
package recipes and repository signing as the cell itself. Nothing is booted
from them; they exist so that the distro's stock kernel cleanup has a realistic
pile of installed releases to work on.
"""

import argparse
from datetime import datetime, timedelta
import importlib.util
import json
import os
from pathlib import Path
import shutil


ROOT = Path(__file__).resolve().parents[2]


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def link_tree(source, destination):
    shutil.copytree(source, destination, symlinks=True, copy_function=os.link)


def receipt_for(manifest, lock, renderer, index):
    created = datetime.fromisoformat(manifest["created_at"]) + timedelta(seconds=index)
    base = manifest["kernel_release"].split("-poulsback-")[0]
    versions = renderer.versions(created, manifest["commit"], base)
    receipt = {
        **manifest,
        "created_at": created.isoformat(),
        "release_id": versions["release_id"],
        "kernel_release": versions["kernel_release"],
        "versions": versions,
    }
    target = lock["targets"][manifest["target"]]
    if target["format"] == "deb":
        suffix = target["version_suffix"]
        versions["deb"] += suffix
        versions["deb_kernel"] += suffix
        receipt["package_version"] = versions["deb_kernel"]
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cell", type=Path, required=True, help="Matrix target output directory")
    parser.add_argument("--payload", type=Path, required=True, help="The cell's kernel payload")
    parser.add_argument("--inputs", type=Path, required=True, help="Checked build inputs")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--images", type=Path, help="Registry image references (images.py refs)")
    parser.add_argument("--count", type=int, default=6)
    parser.add_argument("--jobs", type=int, default=8)
    options = parser.parse_args()
    build = load(ROOT / "packaging/build.py", "pb_build")
    renderer = build.renderer
    lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
    if options.images:
        build.apply_images(lock, options.images)
    cell = options.cell.resolve()
    manifest = json.loads((cell / "manifest.json").read_text())
    target = lock["targets"][manifest["target"]]
    old_release = manifest["kernel_release"]
    output = options.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    releases = []
    for index in range(1, options.count + 1):
        receipt = receipt_for(manifest, lock, renderer, index)
        release = receipt["kernel_release"]
        out = output / f"feed{index}"
        out.mkdir(mode=0o700)
        link_tree(cell / "driver", out / "driver")
        link_tree(cell / "graphics", out / "graphics")
        if target["format"] in ("apk", "xbps"):
            link_tree(cell / "xlibre", out / "xlibre")  # packaged with every release
        payload = out / "kernel"
        link_tree(options.payload.resolve(), payload)
        (payload / "modules" / old_release).rename(payload / "modules" / release)
        (out / "packages").mkdir()
        if target["format"] == "deb":
            build.container(
                out,
                target["image"],
                options.jobs,
                "/out",
                [
                    "sh",
                    "/out/driver/packaging/targets/debian/package-kernel.sh",
                    release,
                    receipt["package_version"],
                    "/out/kernel",
                    "/out/packages",
                    str(renderer.load_spec()["kernel_uapi"]),
                    build.ARCHITECTURES[target["arch"]].debian,
                ],
                "kernel-packages.log",
                env=(build.source_date(receipt), *build.target_env(target)),
            )
            build.package_debian(options, target, out, receipt)
            build.index_candidate(target, out, options.jobs)
        else:
            archive = (options.inputs / manifest["kernel_archive"]).resolve(strict=True)
            build.package_native(options, target, out, receipt, archive, payload)
        releases.append(release)
        print(f"synthetic {index}: {release}", flush=True)
    (output / "releases.json").write_text(json.dumps(releases, indent=2) + "\n")


if __name__ == "__main__":
    main()
