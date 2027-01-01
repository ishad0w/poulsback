#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Name, build and push the package build images from their recipes in packaging/images/<target>/.

Each target directory holds a multi-stage Dockerfile and images.json, which maps the image roles of
release.lock.json (image, graphics_image, xlibre_image, apps_image, apps_images.<app>) to Dockerfile
stages and names the image the install test starts from (a clean distribution image, or a role).
An image's tag is a content address, <registry>/poulsback-build:<target>-<stage>-<hash>, the hash
covering the target's recipe files and RECIPE_FORMAT: a changed recipe gets new tags and an
unchanged one is never rebuilt. copy moves images to another registry without rebuilding them: same
tags, same digests.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from build_targets import ARCHITECTURES  # noqa: E402

RECIPES = ROOT / "packaging/images"
LOCK = ROOT / "packaging/release.lock.json"
REPOSITORY = "poulsback-build"
# Raise when the way this tool builds an image changes (its build options, the stage layout), so
# every tag changes with it; other changes to this tool leave the tags alone.
RECIPE_FORMAT = b"poulsback-build-images-1"
# The package manager's own list of what an image holds, recorded beside every build.
PACKAGES = (
    "if command -v dpkg-query >/dev/null; then dpkg-query -W -f '${Package}\\t${Version}\\n';"
    # No pipefail in every image's sh: the listing is captured first, so its failure fails the record.
    " elif command -v apk >/dev/null; then list=$(apk info -v) && printf '%s\\n' \"$list\" | sort;"
    " elif command -v xbps-query >/dev/null; then"
    " list=$(xbps-query -l) && printf '%s\\n' \"$list\" | awk '{print $2}' | sort;"
    " else list=$(qlist -ICv) && printf '%s\\n' \"$list\" | sort; fi"
)


def enabled_targets():
    lock = json.loads(LOCK.read_text())
    return [name for name, target in lock["targets"].items() if target.get("enabled", True)]


def spec(target):
    return json.loads((RECIPES / target / "images.json").read_text())


def platform(target):
    """The container platform of TARGET's architecture."""
    return ARCHITECTURES[json.loads(LOCK.read_text())["targets"][target]["arch"]].platform


def recipe_hash(target):
    digest = hashlib.sha256(RECIPE_FORMAT)
    directory = RECIPES / target
    for path in sorted(p for p in directory.rglob("*") if p.is_file()):
        digest.update(path.relative_to(directory).as_posix().encode() + b"\0")
        digest.update(path.read_bytes())
    return digest.hexdigest()[:12]


def references(registry, target):
    """The lock's image roles of TARGET as registry references, plus its install test image."""
    images = spec(target)
    tag = recipe_hash(target)
    refs = {
        role: f"{registry}/{REPOSITORY}:{target}-{stage}-{tag}"
        for role, stage in images["stages"].items()
    }
    # The install test image: a clean distribution image, or one of the target's roles (Gentoo).
    test = refs.get(images["test"], images["test"])
    return {"roles": refs, "test": test}


def stages(target):
    return list(dict.fromkeys(spec(target)["stages"].values()))


def exists(reference):
    return (
        subprocess.run(
            ["docker", "buildx", "imagetools", "inspect", reference],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        ).returncode
        == 0
    )


def build(registry, target, push, cache, records):
    tag = recipe_hash(target)
    for stage in stages(target):
        reference = f"{registry}/{REPOSITORY}:{target}-{stage}-{tag}"
        if push and exists(reference):
            print(f"present {reference}")
            continue
        command = [
            "docker",
            "buildx",
            "build",
            "--platform",
            platform(target),
            "--target",
            stage,
            "--tag",
            reference,
            "--provenance",
            "false",
            "--push" if push else "--load",
        ]
        if os.environ.get("GITHUB_REPOSITORY"):
            # Links a pushed package to the repository on GitHub (access and visibility).
            server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
            source = f"{server}/{os.environ['GITHUB_REPOSITORY']}"
            command += ["--label", f"org.opencontainers.image.source={source}"]
        if cache:
            cache_ref = f"{registry}/{REPOSITORY}:cache-{target}"
            command += ["--cache-from", f"type=registry,ref={cache_ref}"]
            if push:
                command += ["--cache-to", f"type=registry,ref={cache_ref},mode=max"]
        subprocess.run([*command, str(RECIPES / target)], check=True)
        print(f"built {reference}")
        if records:
            records.mkdir(parents=True, exist_ok=True)
            listing = subprocess.run(
                [
                    "docker",
                    "run",
                    "--rm",
                    "--platform",
                    platform(target),
                    reference,
                    "sh",
                    "-c",
                    PACKAGES,
                ],
                check=True,
                capture_output=True,
                text=True,
            ).stdout
            (records / f"{target}-{stage}.txt").write_text(listing)


def copy(source, registry, target):
    """Copy TARGET's images from the SOURCE registry: a registry-side copy, digests unchanged."""
    for stage in stages(target):
        name = f"{REPOSITORY}:{target}-{stage}-{recipe_hash(target)}"
        if exists(f"{registry}/{name}"):
            print(f"present {registry}/{name}")
            continue
        subprocess.run(
            ["docker", "buildx", "imagetools", "create", "--tag", f"{registry}/{name}",
             f"{source}/{name}"],
            check=True,
        )  # fmt: skip
        print(f"copied {registry}/{name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("refs", "build", "copy"):
        command = sub.add_parser(name)
        command.add_argument("--registry", required=True, help="e.g. ghcr.io/OWNER")
        command.add_argument("--target", action="append", help="default: every enabled target")
    build_parser = sub.choices["build"]
    build_parser.add_argument("--push", action="store_true", help="push, skipping present tags")
    build_parser.add_argument(
        "--cache", action="store_true", help="registry build cache per target"
    )
    build_parser.add_argument("--records", type=Path, help="write each image's package list here")
    sub.choices["copy"].add_argument("--from", dest="source", required=True, help="source registry")
    options = parser.parse_args()
    registry = options.registry.rstrip("/").lower()
    targets = options.target or enabled_targets()
    if options.command == "refs":
        json.dump({t: references(registry, t) for t in targets}, sys.stdout, indent=2)
        print()
    elif options.command == "copy":
        for target in targets:
            copy(options.source.rstrip("/").lower(), registry, target)
    else:
        for target in targets:
            build(registry, target, options.push, options.cache, options.records)


if __name__ == "__main__":
    main()
