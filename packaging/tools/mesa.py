# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Stage the pinned Mesa source input and record its private runtime outputs."""

import hashlib
import json
import shutil
import subprocess
from pathlib import Path


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def tree_digest(root):
    files = []
    for path in sorted(root.rglob("*")):
        name = path.relative_to(root)
        if "__pycache__" in name.parts:
            continue
        if path.is_symlink():
            files.append((name.as_posix(), "link", str(path.readlink())))
        elif path.is_file():
            files.append((name.as_posix(), "file", digest(path)))
    return hashlib.sha256(json.dumps(files, separators=(",", ":")).encode()).hexdigest()


def series(driver):
    """The Mesa patches in series order. Every patch in the directory is listed: all are mandatory."""
    directory = driver / "src/gallium/mesa/patches"
    names = (directory / "series").read_text().split()
    if sorted(names) != sorted(path.name for path in directory.glob("*.patch")):
        raise ValueError(f"{directory}/series does not list exactly the patches beside it")
    return [directory / name for name in names]


OVERLAY = "src/gallium/drivers/poulsback"
# the fixtures' sources outside the overlay: what the compiler's host tests share (tests/meson.build
# names them) and the kernel's check of shader code (tests/test_code_write_model.h)
FIXTURE_SOURCES = (
    "tests/unit/test_fs_nir.cpp",
    "tests/unit/sgx535_use_sim.c",
    "tests/unit/sgx535_use_sim.h",
    "kernel/memory/poulsback_code_check.c",
    "kernel/memory/poulsback_code_check.h",
    "kernel/source/sgx535_types.h",
)


def overlay(driver, target, copy=shutil.copy2):
    """The driver's Gallium directory, with its compiler, raster and UAPI sources and its fixtures'
    shared sources, at TARGET (a Mesa tree's src/gallium/drivers/poulsback); COPY copies one file."""
    for source, destination in (
        (driver / "src/gallium/mesa/poulsback", target),
        (driver / "src/compiler", target / "compiler"),
        (driver / "src/raster", target / "raster"),
        (driver / "include/uapi/poulsback", target / "uapi"),
    ):
        shutil.copytree(source, destination, dirs_exist_ok=True, copy_function=copy)
    for name in FIXTURE_SOURCES:
        copy(driver / name, target / "tests" / Path(name).name)


def stage(output, archive, driver, protocols):
    mesa = output / "mesa-source"
    mesa.mkdir()
    subprocess.run(
        ["tar", "-xf", str(archive), "--strip-components=1", "-C", str(mesa)], check=True
    )
    for patch in series(driver):
        subprocess.run(
            ["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", str(patch)],
            cwd=mesa,
            check=True,
        )
    overlay(driver, mesa / OVERLAY)
    wayland = output / "wayland-protocols"
    wayland.mkdir()
    subprocess.run(
        ["tar", "-xf", str(protocols), "--strip-components=1", "-C", str(wayland)], check=True
    )


def write_receipt(output, release):
    runtime = output / "mesa"
    files = {
        path.relative_to(runtime).as_posix(): {"bytes": path.stat().st_size, "sha256": digest(path)}
        for path in sorted(runtime.rglob("*"))
        if path.is_file()
    }
    record = {
        "tool": "build-mesa-fast",
        "driver": {"commit": release["driver_commit"], "undeclared": []},
        "mesa_inputs": release["mesa"],
        "files": files,
        "meson_options": (output / "mesa-build/meson-private/cmd_line.txt").read_text(),
    }
    (runtime / "manifest.build-mesa-fast.json").write_text(json.dumps(record, indent=2) + "\n")


def write_artifact_receipt(directory, commit, tool, name):
    artifact = directory / name
    receipt = {
        "driver": {"commit": commit, "undeclared": []},
        "files": {name: {"bytes": artifact.stat().st_size, "sha256": digest(artifact)}},
    }
    (directory / f"manifest.{tool}.json").write_text(json.dumps(receipt, indent=2) + "\n")
