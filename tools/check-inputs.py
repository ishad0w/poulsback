#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Fetch the locked check or release inputs, or materialize the verified Linux fixture source or libva headers."""

import argparse
import fcntl
import hashlib
import importlib.util
import json
from pathlib import Path
import platform
import struct
import shutil
import subprocess
import tarfile
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import kernel_source  # noqa: E402

TOOLS_LOCK = Path("tools/check-tools.lock.json")


def kernel_lock(root, series=kernel_source.SERIES):
    return json.loads((root / "kernel/linux" / series / "sources.lock.json").read_text())


def inputs_for(root):
    kernel = kernel_lock(root)
    graphics = json.loads((root / "src/gallium/graphics.lock.json").read_text())
    mesa = graphics["artifacts"]["mesa"]
    release = json.loads((root / "packaging/release.lock.json").read_text())
    return {
        "linux": kernel["archive"],
        "linux-signature": kernel["signature"],
        "mesa": {**mesa, "name": mesa["filename"]},
        "wayland": release["mesa"]["wayland"],
        "libva": json.loads((root / TOOLS_LOCK).read_text())["libva"],
    }


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def checked(path, expected):
    if not path.is_file():
        raise ValueError(
            f"Missing {path}; run make fetch-check-inputs, for a kernel series that is not packaged "
            f"make fetch-series, with INPUTS={path.parent}"
        )
    if ("bytes" in expected and path.stat().st_size != expected["bytes"]) or digest(
        path
    ) != expected["sha256"]:
        raise ValueError(f"{path} differs from the locked input")
    return path


def linux_files(source, lock):
    selected = {}
    for relative, expected in lock["linux_source_files"].items():
        path = source / relative
        if path.resolve(strict=True) != path:
            raise ValueError("Symlinked Linux input: " + relative)
        checked(path, expected)
        selected[relative] = {"path": str(path), **expected}
    return selected


def linux_source(root, directory, build_dir, series=kernel_source.SERIES):
    """Restore the exact source needed by the display fixtures and ELF attribution."""
    lock = kernel_lock(root, series)
    archive = directory / lock["archive"]["name"]
    build_dir.mkdir(parents=True, exist_ok=True)
    destination = build_dir / f"linux-source-{lock['archive']['sha256']}"
    with (build_dir / ".linux-source.lock").open("a") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        checked(archive, lock["archive"])
        if destination.exists():
            linux_files(destination.resolve(), lock)
            return destination
        with tempfile.TemporaryDirectory(prefix="linux-source-", dir=build_dir) as staging:
            staging = Path(staging)
            prefix = f"linux-{lock['version']}"
            subprocess.run(
                [
                    "tar", "-xf", str(archive), "-C", str(staging), "--strip-components=1",
                    "--", *(f"{prefix}/{path}" for path in lock["linux_source_files"]),
                ],
                check=True,
            )  # fmt: skip
            linux_files(staging.resolve(), lock)
            staging.rename(destination)
    return destination


def libva_headers(root, directory, build_dir):
    """Extract the locked libva release's public headers (va/*.h, its generated va_version.h
    included); return the include directory holding va/."""
    lock = json.loads((root / TOOLS_LOCK).read_text())["libva"]
    archive = checked(directory / lock["name"], lock)
    build_dir.mkdir(parents=True, exist_ok=True)
    destination = build_dir / f"libva-headers-{lock['sha256']}"
    with (build_dir / ".libva-headers.lock").open("a") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        if destination.exists():
            return destination
        prefix = lock["name"].removesuffix(".tar.bz2") + "/va"
        with tempfile.TemporaryDirectory(prefix="libva-headers-", dir=build_dir) as staging:
            staging = Path(staging)
            subprocess.run(
                [
                    "tar", "-xf", str(archive), "-C", str(staging), "--strip-components=1",
                    "--no-recursion", "--wildcards", "--no-wildcards-match-slash", "--",
                    f"{prefix}/*.h",
                ],
                check=True,
            )  # fmt: skip
            if not (staging / "va/va_version.h").is_file():
                raise ValueError(f"{archive} has no generated va/va_version.h")
            staging.rename(destination)
    return destination


def tool_inputs(root):
    machine = platform.machine()
    if machine in {"x86_64", "i386", "i486", "i586", "i686"}:
        machine = "i686" if struct.calcsize("P") == 4 else "x86_64"
    lock = json.loads((root / TOOLS_LOCK).read_text())
    if machine not in ("i686", "x86_64"):
        raise ValueError(f"No pinned check tools for {machine}")
    return [lock["meson"], lock["shellcheck"], lock["actionlint"], *lock[machine].values()]


def prepare_tools(root, directory, build_dir):
    items = tool_inputs(root)
    files = [checked(directory / item["name"], item) for item in items]
    wheels = [str(path) for path in files if path.suffix == ".whl"]
    interpreter = str(Path(sys.executable).resolve())
    build_dir.mkdir(parents=True, exist_ok=True)
    destination = build_dir / "check-tools"
    mark = destination / ".inputs"
    recipe = hashlib.sha256(
        (interpreter + "".join(item["sha256"] for item in items)).encode()
    ).hexdigest()
    with (build_dir / ".check-tools.lock").open("a") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        if mark.is_file() and mark.read_text() == recipe:
            return
        if destination.exists():
            shutil.rmtree(destination)
        environment = destination / "bin/python3"
        subprocess.run(
            [interpreter, "-I", "-m", "venv", "--system-site-packages", str(destination)],
            check=True,
        )
        subprocess.run(
            [
                str(environment), "-I", "-m", "pip", "--isolated", "--disable-pip-version-check",
                "install", "--no-index", "--no-deps", "--force-reinstall", *wheels,
            ],
            check=True,
        )  # fmt: skip
        # Release archives (ShellCheck, actionlint): only the program each lock entry names, read
        # by its exact member name, so no other path of the archive is ever written.
        for item, path in zip(items, files):
            if "program" in item:
                with tarfile.open(path) as archive:
                    program = archive.extractfile(item["program"]).read()
                target = destination / "bin" / Path(item["program"]).name
                target.write_bytes(program)
                target.chmod(0o755)
        mark.write_text(recipe)


def release_inputs(root):
    """packaging/build.py's inputs: the check inputs, XLibre, the applications and the Meson wheel."""
    release = json.loads((root / "packaging/release.lock.json").read_text())
    xlibre = [release["xlibre"][key] for key in ("xorgproto", "server", "input_libinput")]
    apps = [archive for app in release["apps"].values() for archive in app["archives"].values()]
    meson = json.loads((root / TOOLS_LOCK).read_text())["meson"]
    return [*inputs_for(root).values(), *xlibre, *apps, meson]


def meson_tree(root, directory):
    """Unpack the Meson wheel's package as DIRECTORY/meson/mesonbuild, the tree build.py --meson takes,
    checked against the release lock's digest."""
    spec = importlib.util.spec_from_file_location(
        "poulsback_mesa", root / "packaging/tools/mesa.py"
    )
    mesa = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mesa)
    expected = json.loads((root / "packaging/release.lock.json").read_text())["mesa"]
    tree = directory / "meson/mesonbuild"
    if not tree.is_dir():
        meson = json.loads((root / TOOLS_LOCK).read_text())["meson"]
        wheel = checked(directory / meson["name"], meson)
        with tempfile.TemporaryDirectory(prefix=".meson-", dir=directory) as staging:
            with zipfile.ZipFile(wheel) as archive:
                members = [name for name in archive.namelist() if name.startswith("mesonbuild/")]
                archive.extractall(staging, members)
            tree.parent.mkdir(exist_ok=True)
            Path(staging, "mesonbuild").rename(tree)
    if mesa.tree_digest(tree) != expected["meson_tree_sha256"]:
        raise ValueError(f"{tree} differs from the locked Meson tree")
    return tree


def fetch(root, directory, artifacts=None):
    """Download only through the explicit bootstrap command."""
    directory.mkdir(parents=True, exist_ok=True)
    for artifact in artifacts or [*inputs_for(root).values(), *tool_inputs(root)]:
        destination = directory / artifact["name"]
        if destination.exists():
            checked(destination, artifact)
            continue
        with tempfile.TemporaryDirectory(prefix=".fetch-", dir=directory) as staging:
            file = Path(staging) / artifact["name"]
            print(f"Fetching {artifact['name']}", flush=True)
            kernel_source.download(artifact, file)
            checked(file, artifact)
            try:
                destination.hardlink_to(file)
            except FileExistsError:
                pass
            checked(destination, artifact)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "command", choices=("fetch", "release", "libva-headers", "linux-source", "tools")
    )
    parser.add_argument("--inputs", type=Path, default=ROOT / "build/inputs")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument(
        "--series",
        choices=kernel_source.all_series(),
        help="fetch: only this kernel series' source; linux-source: this series'",
    )
    args = parser.parse_args()
    if args.series and args.command not in ("fetch", "linux-source"):
        parser.error("--series is for fetch and linux-source")
    directory = args.inputs.resolve()
    if args.command == "fetch":
        lock = args.series and kernel_lock(ROOT, args.series)
        fetch(ROOT, directory, lock and [lock["archive"], lock["signature"]])
    elif args.command == "release":
        fetch(ROOT, directory, release_inputs(ROOT))
        print(meson_tree(ROOT, directory))
    elif args.command == "tools":
        prepare_tools(ROOT, directory, args.build_dir.resolve())
    elif args.command == "libva-headers":
        print(libva_headers(ROOT, directory, args.build_dir.resolve()))
    else:
        series = args.series or kernel_source.SERIES
        print(linux_source(ROOT, directory, args.build_dir.resolve(), series))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit(str(error)) from error
