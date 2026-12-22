#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Finish and build one Debian binary package from a staged root, as dh would.

The staged root holds the payload and DEBIAN/control (plus any maintainer
scripts). This adds what debhelper generates for a stock package: shared-library
dependencies for `${shlibs:Depends}` (dpkg-shlibdeps), stripped ELF objects
(dh_strip), library and document permissions (dh_fixperms), compressed manual
pages (dh_compress), Installed-Size, md5sums, conffiles for /etc, and the
copyright and changelog documents.
"""

import argparse
import gzip
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time


SHLIBS = "${shlibs:Depends}"


def parse_control(text):
    fields = {}
    key = None
    for line in text.splitlines():
        if line.startswith((" ", "\t")) and key:
            fields[key] += "\n" + line
        elif line.strip():
            key, value = line.split(":", 1)
            fields[key] = value.strip()
    return fields


def is_elf_object(path):
    if path.is_symlink() or not path.is_file() or path.suffix == ".ko":
        return False
    with path.open("rb") as stream:
        header = stream.read(18)
    # Executables and shared objects only (ET_EXEC, ET_DYN).
    return header[:4] == b"\x7fELF" and header[16] in (2, 3)


def shlib_depends(root, private_libdirs):
    payload = [
        path
        for path in sorted(root.rglob("*"))
        if path.relative_to(root).parts[0] != "DEBIAN" and is_elf_object(path)
    ]
    if not payload:
        return []
    # Libraries the package itself ships (modules, private libs) resolve inside it.
    own = {path.parent for path in payload if ".so" in path.name}
    libdirs = sorted({*(root / d for d in private_libdirs), *own})
    with tempfile.TemporaryDirectory(prefix="debpkg-") as work:
        (Path(work) / "debian").mkdir()
        (Path(work) / "debian/control").write_text(
            "Source: poulsback\n\nPackage: stage\nArchitecture: any\n"
        )
        command = ["dpkg-shlibdeps", "-O", *(f"-l{d}" for d in libdirs), *map(str, payload)]
        output = subprocess.run(command, cwd=work, capture_output=True, text=True)
    if output.returncode:
        raise RuntimeError(f"dpkg-shlibdeps failed for {root}:\n{output.stderr}")
    for line in output.stdout.splitlines():
        if line.startswith("shlibs:Depends="):
            return [item.strip() for item in line.split("=", 1)[1].split(",") if item.strip()]
    return []


def payload(root):
    return [path for path in sorted(root.rglob("*")) if path.relative_to(root).parts[0] != "DEBIAN"]


def strip(root):
    """dh_strip: shared objects lose unneeded symbols, programs their symbols; kernel
    modules keep theirs (their signatures cover them)."""
    for path in payload(root):
        if not is_elf_object(path):
            continue
        flags = ["--strip-unneeded"] if ".so" in path.name else []
        subprocess.run(
            ["strip", "--remove-section=.comment", "--remove-section=.note", *flags, str(path)],
            check=True,
        )


def fix_permissions(root):
    """dh_fixperms: libraries and documents are not executable, directories 0755."""
    for path in payload(root):
        if path.is_symlink():
            continue
        relative = path.relative_to(root).as_posix()
        if path.is_dir():
            path.chmod(0o755)
        elif ".so" in path.name or relative.startswith(("usr/share/doc/", "usr/share/man/")):
            path.chmod(0o644)


def compress_manuals(root):
    """dh_compress: manual pages are gzip -9n, and links to them follow."""
    manuals = root / "usr/share/man"
    if not manuals.is_dir():
        return
    for path in sorted(manuals.rglob("*")):
        if path.is_symlink() and not path.name.endswith(".gz"):
            target = os.readlink(path)
            path.unlink()
            path.with_name(path.name + ".gz").symlink_to(target + ".gz")
        elif path.is_file() and not path.name.endswith(".gz"):
            with (
                path.open("rb") as source,
                gzip.GzipFile(path.with_name(path.name + ".gz"), "wb", 9, mtime=0) as stream,
            ):
                stream.write(source.read())
            path.unlink()


def installed_size(root):
    # dpkg-gencontrol: each file rounds up to whole KiB, other entries count one.
    total = 0
    for path in root.rglob("*"):
        if path.relative_to(root).parts[0] == "DEBIAN":
            continue
        if path.is_file() and not path.is_symlink():
            total += (path.stat().st_size + 1023) // 1024
        else:
            total += 1
    return total


def write_documents(root, name, version, copyright_file, epoch):
    docs = root / "usr/share/doc" / name
    docs.mkdir(parents=True, exist_ok=True)
    # A Debian revision makes the package non-native: its changelog is changelog.Debian.
    native = "-" not in version.split(":")[-1]
    (docs / "copyright").write_bytes(Path(copyright_file).read_bytes())
    date = time.strftime("%a, %d %b %Y %H:%M:%S +0000", time.gmtime(epoch))
    entry = (
        f"{name} ({version}) unstable; urgency=medium\n\n"
        "  * Poulsback release build; see the project history for changes.\n\n"
        f" -- Poulsback <repo@poulsback.in>  {date}\n"
    )
    with (docs / ("changelog.gz" if native else "changelog.Debian.gz")).open("wb") as raw:
        with gzip.GzipFile(fileobj=raw, mode="wb", mtime=epoch, filename="") as stream:
            stream.write(entry.encode())


def deb_name(fields):
    version = fields["Version"].split(":")[-1]
    return f"{fields['Package']}_{version}_{fields['Architecture']}.deb"


def build(root, output, *, copyright_file, private_libdirs=(), epoch=None):
    root = Path(root).resolve()
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH", "0")) if epoch is None else epoch
    control_path = root / "DEBIAN/control"
    fields = parse_control(control_path.read_text())
    name, version = fields["Package"], fields["Version"]
    write_documents(root, name, version, copyright_file, epoch)
    strip(root)
    fix_permissions(root)
    compress_manuals(root)
    (root / "DEBIAN").chmod(0o755)
    root.chmod(0o755)
    if len(deb_name(fields)) > 64:
        # The release id is part of every version by design (one id across all targets).
        overrides = root / "usr/share/lintian/overrides" / name
        overrides.parent.mkdir(parents=True, exist_ok=True)
        with overrides.open("a") as stream:
            stream.write(f"{name}: package-has-long-file-name *\n")
    if SHLIBS in fields.get("Depends", ""):
        generated = shlib_depends(root, private_libdirs)
        items = [item.strip() for item in fields["Depends"].split(",")]
        items = [entry for item in items for entry in (generated if item == SHLIBS else [item])]
        fields["Depends"] = ", ".join(item for item in items if item)
        if not fields["Depends"]:
            del fields["Depends"]
    fields["Installed-Size"] = str(installed_size(root))
    order = ("Package", "Version", "Architecture", "Maintainer", "Installed-Size")
    last = ("Description",)
    keys = [
        *(k for k in order if k in fields),
        *(k for k in fields if k not in order + last),
        *last,
    ]
    lines = [f"{key}: {fields[key]}" for key in keys]
    control_path.write_text("\n".join(lines) + "\n")

    files = sorted(
        path
        for path in root.rglob("*")
        if path.relative_to(root).parts[0] != "DEBIAN" and path.is_file() and not path.is_symlink()
    )
    with (root / "DEBIAN/md5sums").open("w") as stream:
        for path in files:
            digest = hashlib.md5(path.read_bytes()).hexdigest()  # noqa: S324 - dpkg format
            stream.write(f"{digest}  {path.relative_to(root).as_posix()}\n")
    conffiles = [path for path in files if path.relative_to(root).parts[0] == "etc"]
    if conffiles:
        (root / "DEBIAN/conffiles").write_text(
            "".join(f"/{path.relative_to(root).as_posix()}\n" for path in conffiles)
        )
    for script in ("preinst", "postinst", "prerm", "postrm", "config"):
        if (root / "DEBIAN" / script).exists():
            (root / "DEBIAN" / script).chmod(0o755)
    for path in root.rglob("*"):
        if not path.is_symlink():
            os.utime(path, (epoch, epoch))
    arch = fields["Architecture"]
    if not re.fullmatch(r"[a-z0-9-]+", arch):
        raise ValueError(f"Invalid architecture {arch}")
    deb = Path(output) / deb_name(fields)
    subprocess.run(
        ["dpkg-deb", "--root-owner-group", "-Zxz", "--build", str(root), str(deb)],
        check=True,
        env={**os.environ, "SOURCE_DATE_EPOCH": str(epoch)},
        stdout=subprocess.DEVNULL,
    )
    return deb


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--copyright", required=True, type=Path)
    parser.add_argument(
        "--private-libdir", action="append", default=[], help="Package-relative private lib dir"
    )
    options = parser.parse_args()
    print(
        build(
            options.root,
            options.output,
            copyright_file=options.copyright,
            private_libdirs=options.private_libdir,
        )
    )


if __name__ == "__main__":
    main()
