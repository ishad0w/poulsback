#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Assemble isolated Debian i386 packages from one checked build output."""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from build_targets import I686_LIBDIR  # noqa: E402
import debpkg  # noqa: E402

COPYRIGHT = Path(__file__).resolve().parents[2] / "files/copyright-poulsback"
APP_COPYRIGHT = Path(__file__).resolve().parents[2] / "files"


DRIVER_ROOT = Path(__file__).resolve().parents[3]
LIBDIR = f"usr/{I686_LIBDIR}"

DIVERT_PREINST = """#!/bin/sh
set -e
if [ "$1" = install ] || [ "$1" = upgrade ]; then
@ADD@
fi
"""
DIVERT_POSTRM = """#!/bin/sh
set -e
if [ "$1" = remove ] || [ "$1" = abort-install ] || [ "$1" = disappear ]; then
@REMOVE@
fi
"""
ENV_INSTALL = Path(__file__).resolve().parents[2] / "files/env/install.sh"
EXCLUSIVE_RULES = (
    Path(__file__).resolve().parents[2] / "files/exclusive/70-poulsback-exclusive.rules"
)
EXCLUSIVE_FALLBACK = "/run/poulsback-egl-mesa.json"
EXCLUSIVE_POSTINST = """#!/bin/sh
set -e
if [ "$1" = configure ] && command -v udevadm >/dev/null && [ -d /run/udev ]; then
    # udevd may not have read the rules file just unpacked: the trigger would miss it.
    udevadm control --reload-rules || true
    udevadm trigger --action=add --subsystem-match=pci --attr-match=class=0x03* || true
fi
"""
# Every package that ships our machine code (built for tools/build_targets.py's Bonnell
# baseline) refuses to install on a CPU below it; the kernel image package runs the same check.
CPU_PREINST = (
    "#!/bin/sh\nset -e\n"
    + (Path(__file__).resolve().parents[2] / "files/cpu-preinst.sh").read_text()
)


def divert_scripts(name, paths):
    """preinst/postrm that move PATHS aside to PATH.NAME while NAME is installed."""
    command = "    dpkg-divert --package {2} --rename --divert {0}.{2} --{1} {0}"
    return {
        script: template.replace(
            f"@{action.upper()}@",
            "\n".join(command.format(path, action, name) for path in paths),
        )
        for script, template, action in (
            ("preinst", DIVERT_PREINST, "add"),
            ("postrm", DIVERT_POSTRM, "remove"),
        )
    }


def load_renderer():
    path = Path(__file__).resolve().parents[2] / "tools/render-packages.py"
    spec = importlib.util.spec_from_file_location("poulsback_render_packages", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


RENDERER = load_renderer()


def verify_elf(path):
    with path.open("rb") as stream:
        header = stream.read(20)
    if not header.startswith(b"\x7fELF\x01\x01") or struct.unpack_from("<H", header, 18)[0] != 3:
        raise ValueError(f"Not an i386 ELF artifact: {path}")


def verify_build(directory, tool, names, driver):
    receipt = json.loads((directory / f"manifest.{tool}.json").read_text())
    if receipt["driver"]["commit"] != driver or receipt["driver"]["undeclared"]:
        raise ValueError(f"Unexpected driver source in {tool}")
    for name in names:
        contents = (directory / name).read_bytes()
        expected = receipt["files"][name]
        if expected != {"bytes": len(contents), "sha256": hashlib.sha256(contents).hexdigest()}:
            raise ValueError(f"Build artifact changed: {directory / name}")


def package(
    output,
    meta,
    version,
    files,
    *,
    symlinks=(),
    private_libdirs=(),
    stage_from=None,
    control=None,
    overrides=(),
    section=None,
    copyright_file=COPYRIGHT,
):
    name = meta["name"]
    with tempfile.TemporaryDirectory(dir=output, prefix=f".{name}-") as stage:
        root = Path(stage)
        if stage_from is not None:
            stage_from(root)
        (root / "DEBIAN").mkdir(exist_ok=True)
        for control_name, text in (control or {}).items():
            (root / "DEBIAN" / control_name).write_text(text)
            if text.startswith("#!"):
                (root / "DEBIAN" / control_name).chmod(0o755)
        if overrides:
            path = root / "usr/share/lintian/overrides" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("".join(f"{name}: {line}\n" for line in overrides))
        for source, destination in files:
            target = root / destination
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
        for destination, link in symlinks:
            target = root / destination
            target.parent.mkdir(parents=True, exist_ok=True)
            target.symlink_to(link)
        if any(debpkg.is_elf_object(path) for path in debpkg.payload(root)):
            # The CPU check runs first; a package's own preinst body follows it.
            preinst = root / "DEBIAN/preinst"
            own = preinst.read_text().split("\n", 2)[2] if preinst.exists() else ""
            preinst.write_text(CPU_PREINST + own)
            preinst.chmod(0o755)
        fields = [
            f"Package: {name}",
            f"Version: {version}",
            "Architecture: i386",
            "Maintainer: Poulsback <repo@poulsback.in>",
            f"Section: {section or ('graphics' if files or stage_from else 'metapackages')}",
            "Priority: optional",
        ]
        for field in ("depends", "recommends", "breaks", "conflicts", "replaces", "provides"):
            if meta.get(field):
                fields.append(f"{field.capitalize()}: {', '.join(meta[field])}")
        extended = "".join(f"\n {line}" for line in meta["long_description"].splitlines())
        fields.extend(
            ["Homepage: https://poulsback.in/", f"Description: {meta['description']}{extended}"]
        )
        (root / "DEBIAN").mkdir(exist_ok=True)
        (root / "DEBIAN/control").write_text("\n".join(fields) + "\n")
        debpkg.build(root, output, copyright_file=copyright_file, private_libdirs=private_libdirs)


def package_apps(output, pkgs, spec, apps, version):
    """The opt-in replacement applications (render-packages APPS) built under APPS, run in
    the target's apps image, whose libraries dpkg-shlibdeps reads."""
    output.mkdir()
    for key in RENDERER.APPS:
        built = apps / spec["packages"][key]["app"] / "root"
        if not built.is_dir():
            continue
        meta = pkgs[key]
        # The diverted binary, and the package's own configuration file (a conffile).
        paths = [path.lstrip("/") for path in meta["divert"]]
        paths += [spec["packages"][key]["config"]] if "config" in spec["packages"][key] else []
        package(
            output,
            meta,
            version,
            [(built / path, path) for path in paths],
            control=divert_scripts(key, meta["divert"]),
            section="video" if key == "poulsback-mpv" else "x11",
            copyright_file=APP_COPYRIGHT / f"copyright-{spec['packages'][key]['app']}",
            # The upstream manual page stays with the system package.
            overrides=[f"no-manual-page [{path.lstrip('/')}]" for path in meta["divert"]],
        )


def package_common(output, meta, version):
    # The common package pins the XLibre packages built here to this repository, so a
    # distribution's own XLibre server (antiX: 2:25.2.2 and later) never replaces them.
    preferences = Path(__file__).resolve().parent / "apt-preferences"
    package(
        output,
        meta,
        version,
        [(preferences, "etc/apt/preferences.d/poulsback")],
        section="metapackages",
        overrides=[
            # Out-of-archive repository setup package pinning XLibre packages to o=Poulsback.
            "package-installs-apt-preferences [etc/apt/preferences.d/poulsback]",
        ],
    )


def package_desktop(output, meta, version):
    # Empty, so that an upgrade from the November 2026 release drops the old library override.
    helper = "".join(
        f"dpkg-maintscript-helper rm_conffile {path} {version} -- \"$@\"\n"
        for path in meta["obsolete_conffiles"]
    )
    package(
        output,
        meta,
        version,
        [],
        section="oldlibs",
        control={
            script: f"#!/bin/sh\nset -e\n{helper}" for script in ("preinst", "postinst", "postrm")
        },
        # Packages are built without debhelper; these are the calls dh_installdeb's
        # maintscript support writes.
        overrides=["maintainer-script-should-not-use-dpkg-maintscript-helper *"],
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stack", type=Path, help="Graphics build output (the stack)")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--driver", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--kernel-release", required=True)
    parser.add_argument("--kernel-version", required=True)
    parser.add_argument("--apps", type=Path, help="Built replacement applications (build.py apps/)")
    args = parser.parse_args()
    if (args.stack is None) == (args.apps is None):
        parser.error(
            "give either --stack (the graphics build) or --apps (the replacement applications)"
        )
    for version in (args.version, args.kernel_version):
        subprocess.run(["dpkg", "--validate-version", version], check=True)

    renderer = RENDERER
    pkgs = renderer.render_deb(
        renderer.load_spec(),
        version=args.version,
        kernel_release=args.kernel_release,
        kernel_version=args.kernel_version,
    )

    if args.apps:
        package_apps(args.output, pkgs, renderer.load_spec(), args.apps, args.version)
        return
    mesa = args.stack / "mesa"
    ddx = args.stack / "ddx"
    ddx_xlibre = args.stack / "ddx-xlibre"
    va = args.stack / "va"
    receipt = json.loads((mesa / "manifest.build-mesa-fast.json").read_text())
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", receipt["mesa_inputs"]["version"]):
        raise ValueError("Invalid Mesa release version")
    mesa_files = sorted(receipt["files"])
    verify_build(mesa, "build-mesa-fast", mesa_files, args.driver)
    verify_build(ddx, "build-ddx", ("poulsback_drv.so",), args.driver)
    verify_build(ddx_xlibre, "build-ddx-xlibre", ("poulsback_drv.so",), args.driver)
    verify_build(va, "build-va-package", ("poulsback_drv_video.so",), args.driver)
    elfs = [
        *(mesa / name for name in mesa_files if name.endswith((".so", ".so.0"))),
        ddx / "poulsback_drv.so",
        va / "poulsback_drv_video.so",
        ddx_xlibre / "poulsback_drv.so",
    ]
    for path in elfs:
        verify_elf(path)

    spec = renderer.load_spec()

    def staged(key):
        return lambda root: renderer.stage_files(
            spec, key, root, libdir=LIBDIR, graphics=args.stack, driver=DRIVER_ROOT
        )

    args.output.mkdir()
    package(
        args.output,
        pkgs["poulsback-mesa"],
        args.version,
        [],
        private_libdirs=[
            spec["packages"]["poulsback-mesa"]["private_libdir"].replace("@LIBDIR@", LIBDIR)
        ],
        stage_from=staged("poulsback-mesa"),
        # As Debian's libegl-mesa0/libglx-mesa0: a shlibs entry and the ldconfig trigger.
        control={
            "shlibs": "".join(
                f"{soname} 0 poulsback-mesa (>= {args.version})\n"
                for soname in ("libEGL_poulsback", "libGLX_poulsback")
            ),
            "triggers": "activate-noawait ldconfig\n",
        },
        overrides=[
            # Vendor libraries that libglvnd opens by name; no program links them, so they
            # need no library package of their own (Debian's libegl-mesa0 holds one each).
            "package-name-doesnt-match-sonames *",
        ],
    )
    for key, build in (("poulsback-ddx-xorg", ddx), ("poulsback-ddx-xlibre", ddx_xlibre)):
        meta = pkgs[key]
        package(
            args.output,
            meta,
            args.version,
            [(build / "poulsback_drv.so", meta["module_path"])],
            stage_from=staged(key),
        )

    def stage_vaapi(root):
        staged("poulsback-vaapi")(root)
        # poulsback-env, its gstreamer-va set and its session hooks (packaging/files/env).
        subprocess.run(["sh", str(ENV_INSTALL), str(root), "debian"], check=True)

    package(
        args.output,
        pkgs["poulsback-vaapi"],
        args.version,
        [],
        stage_from=stage_vaapi,
        # A small tool; docs/using/environment.md is its manual.
        overrides=["no-manual-page [usr/bin/poulsback-env]"],
    )
    exclusive = pkgs["poulsback-exclusive"]
    # The diverted Mesa vendor comes back through /run while no display device runs the
    # Poulsback driver (a recovery kernel); its udev rule decides at each boot, and the
    # postinst applies it to the running system.
    (vendor,) = exclusive["divert"]
    package(
        args.output,
        exclusive,
        args.version,
        [(EXCLUSIVE_RULES, "usr/lib/udev/rules.d/70-poulsback-exclusive.rules")],
        symlinks=[(vendor.lstrip("/"), EXCLUSIVE_FALLBACK)],
        control={
            **divert_scripts("poulsback-exclusive", exclusive["divert"]),
            "postinst": EXCLUSIVE_POSTINST,
        },
        # The diverted file belongs to libegl-mesa0, which this package does not depend on.
        overrides=[
            f"diversion-for-unknown-file {path.lstrip('/')} *" for path in exclusive["divert"]
        ],
    )
    package_desktop(args.output, pkgs["poulsback-desktop"], args.version)
    package_common(args.output, pkgs["poulsback"], args.version)
    for meta_key in ("poulsback-xorg", "poulsback-xlibre", "poulsback-wayland"):
        package(args.output, pkgs[meta_key], args.version, [])


if __name__ == "__main__":
    main()
