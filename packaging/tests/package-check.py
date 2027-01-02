#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Lint a matrix target's candidate and install it into a clean container of its distribution.

With --upstream-kernel, check-candidate.py first verifies the candidate against its own manifest
and key (the producer is the same run) and builds a probe module from its headers. The format's
own linter runs next (lintian for APT, signature checks for APK and XBPS, gemato and
pkgcheck for the Gentoo overlay). Then a fresh container of TEST_IMAGE takes the candidate as a local
repository with its key, prepares the system (retried: a mirror failure is an infrastructure
failure), installs the recommended selection, runs the cases of
packaging/tests/formats/<format>.sh, and the check requires exit code 0, the kernel image, module,
DRI, DDX and VA driver in place, the kernel build's signature on every installed module, and an
install log without the format's error and warning lines, except the exact lines of
packaging/tests/formats/<format>.allow.

With --relations, two more fresh containers check the servers and the DDX packages of a Debian or
Void candidate (packaging/tests/formats/relations.sh): Xorg to XLibre and back, the other server's
DDX refused, a headless load of each DDX, and neither server nor DDX with poulsback-wayland.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import uuid


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from build_targets import ARCHITECTURES  # noqa: E402

LOCK = HERE.parent / "release.lock.json"
FORMATS = HERE / "formats"
# Lines that make an install log unclean, per format, besides the shared ones.
UNCLEAN = {
    # Debian 12's update-initramfs names each module whose firmware package is not installed, as on any
    # system without firmware-realtek and the like; that is the system's choice, not a packaging fault.
    "deb": (
        r"^[EW]: (?!Possible missing firmware )",
        r"^dpkg: (warning|error)",
        r"Errors were encountered",
        r"^WARNING",
    ),
    "apk": (r"^(WARNING|ERROR):", r"script exited with error"),
    "xbps": (r"^(WARNING|ERROR)", r"failed to"),
    "ebuild": (r"^!!! ", r"^ \* ERROR", r"QA Notice"),
}
SHARED = (r"depmod: (WARNING|ERROR)", r"^ldconfig: ", r"[Ss]egmentation fault")
# What scripts/sign-file ends a signed module with.
SIGNED = "~Module signature appended~"
# Every selection installs these: find -path patterns under /boot, /lib and /usr (KR: kernel release).
FILES = (
    "/boot/vmlinuz-{kr}",
    "*/modules/{kr}/*/poulsback.ko*",
    "*/dri/poulsback*_dri.so",
    "*/xorg/modules/drivers/poulsback_drv.so",
    "*/dri/poulsback_drv_video.so",
)


def docker(*arguments, check=True, **kwargs):
    return subprocess.run(["docker", *arguments], check=check, text=True, **kwargs)


def candidate_check(form, cell, upstream, output):
    """check-candidate.py, pinned to the manifest and public key the run produced."""
    candidate = cell / "candidate"
    keys = {
        "deb": "test-keyring.gpg",
        "xbps": "void-signing.pub.pem",
        "ebuild": "test-signing-key.gpg",
    }
    key = next(candidate.glob("*.rsa.pub"), None) if form == "apk" else candidate / keys[form]
    if key is None or not key.is_file():
        (output / "check-candidate.log").write_text("no candidate public key\n")
        return False
    command = [
        sys.executable, "-I", "-B", str(HERE / "check-candidate.py"), str(cell),
        str(output / "check-candidate"), "--manifest-sha256", digest(cell / "manifest.json"),
        "--key-sha256", digest(key), "--upstream-kernel", str(upstream),
    ]  # fmt: skip
    result = subprocess.run(command, capture_output=True, text=True)
    (output / "check-candidate.log").write_text(result.stdout + result.stderr)
    return result.returncode == 0


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def lint(form, cell, image, platform, output):
    if form == "deb":
        command = [
            sys.executable,
            "-I",
            "-B",
            str(HERE / "lintian-candidate.py"),
            str(cell),
            str(output / "lintian.txt"),
        ]
        return subprocess.run(command).returncode == 0
    result = docker(
        "run",
        "--rm",
        "--platform",
        platform,
        "--user",
        "0:0",
        "-v",
        f"{cell / 'candidate'}:/candidate:ro",
        "-v",
        f"{FORMATS}:/check:ro",
        image,
        "sh",
        f"/check/{form}.sh",
        "lint",
        check=False,
        capture_output=True,
    )
    (output / "lint.log").write_text(result.stdout + result.stderr)
    return result.returncode == 0


def unclean_lines(form, log, allowed):
    patterns = [re.compile(p) for p in (*UNCLEAN[form], *SHARED)]
    return [
        line
        for line in log.splitlines()
        if line.strip() not in allowed and any(p.search(line) for p in patterns)
    ]


def install(form, cell, image, platform, manifest, suite, output):
    """Problems found by the install check; an empty list is a pass."""
    name = f"poulsback-check-{uuid.uuid4().hex[:8]}"
    docker(
        "run",
        "--detach",
        "--name",
        name,
        "--platform",
        platform,
        "--user",
        "0:0",
        "-v",
        f"{cell / 'candidate'}:/candidate:ro",
        "-v",
        f"{FORMATS}:/check:ro",
        "-e",
        f"SUITE={suite}",
        "--entrypoint",
        "sleep",
        image,
        "infinity",
        stdout=subprocess.DEVNULL,
    )
    try:
        for attempt in range(3):
            prepared = docker(
                "exec",
                name,
                "sh",
                "/check/" + form + ".sh",
                "prepare",
                check=False,
                capture_output=True,
            )
            (output / "prepare.log").write_text(prepared.stdout + prepared.stderr)
            if prepared.returncode == 0:
                break
        else:
            return ["infrastructure: preparing the system failed three times (prepare.log)"]
        installed = docker(
            "exec", name, "sh", f"/check/{form}.sh", "install", check=False, capture_output=True
        )
        log = installed.stdout + installed.stderr
        (output / "install.log").write_text(log)
        problems = []
        if installed.returncode:
            problems.append(f"install exited with {installed.returncode} (install.log)")
        release = manifest["kernel_release"]
        for pattern in FILES:
            path = pattern.format(kr=release)
            # A trailing slash follows /lib where it links to /usr/lib.
            found = docker(
                "exec",
                name,
                "sh",
                "-c",
                f"find /boot/ /lib/ /usr/ -path '{path}' -print 2>/dev/null | head -n 1",
                check=False,
                capture_output=True,
            ).stdout.strip()
            if not found:
                problems.append(f"missing after install: {path}")
        # A package manager that strips the modules takes the signature with the symbols.
        signatures = docker(
            "exec",
            name,
            "sh",
            "-c",
            # Only the end is read: BusyBox's grep misses the text in a whole module.
            f"find /lib/modules/{release}/ -name '*.ko' | while read -r module; do "
            f"tail -c 28 \"$module\" | grep -q '{SIGNED}' || echo \"$module\"; done",
            check=False,
            capture_output=True,
        )
        unsigned = signatures.stdout.split()
        if signatures.returncode:
            problems.append(f"reading the modules' signatures exited with {signatures.returncode}")
        if unsigned:
            problems.append(f"{len(unsigned)} installed modules are unsigned: {unsigned[0]}")
        allow = FORMATS / f"{form}.allow"
        allowed = set()
        if allow.is_file():
            allowed = {
                line.split("  #", 1)[0].strip()
                for line in allow.read_text().splitlines()
                if line.strip() and not line.startswith("#")
            }
        problems += [f"install log: {line}" for line in unclean_lines(form, log, allowed)]
        return problems
    finally:
        docker("rm", "--force", name, check=False, stdout=subprocess.DEVNULL)


def relations(form, cell, image, platform, suite, output):
    """Problems of the server and DDX relations; each case starts from a clean system."""
    problems = []
    for case in ("switch", "wayland"):
        result = docker(
            "run",
            "--rm",
            "--platform",
            platform,
            "--user",
            "0:0",
            "-v",
            f"{cell / 'candidate'}:/candidate:ro",
            "-v",
            f"{FORMATS}:/check:ro",
            "-e",
            f"SUITE={suite}",
            image,
            "sh",
            f"/check/{form}-relations.sh",
            case,
            check=False,
            capture_output=True,
        )
        (output / f"relations-{case}.log").write_text(result.stdout + result.stderr)
        if result.returncode:
            problems.append(f"relations {case} failed (relations-{case}.log)")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cell", type=Path, help="Matrix target output (manifest.json, candidate/)")
    parser.add_argument("output", type=Path, help="New directory for the logs")
    parser.add_argument("--test-image", required=True, help="Clean image of the distribution")
    parser.add_argument(
        "--upstream-kernel", type=Path, help="The locked Linux archive (check-candidate.py)"
    )
    parser.add_argument(
        "--relations", action="store_true", help="Also check the Xorg, XLibre and Wayland relations"
    )
    options = parser.parse_args()
    cell = options.cell.resolve()
    manifest = json.loads((cell / "manifest.json").read_text())
    target = json.loads(LOCK.read_text())["targets"][manifest["target"]]
    form = target["format"]
    platform = ARCHITECTURES[target["arch"]].platform
    if options.relations and not (FORMATS / f"{form}-relations.sh").is_file():
        parser.error(f"--relations has no check for {form}")
    output = options.output.resolve()
    output.mkdir(parents=True)
    # The Gentoo overlay lints in its build image, which holds gemato and the Gentoo repository.
    lint_image = manifest["image"] if form == "ebuild" else options.test_image
    verified = True
    if options.upstream_kernel:
        verified = candidate_check(form, cell, options.upstream_kernel.resolve(), output)
    linted = lint(form, cell, lint_image, platform, output)
    suite = target.get("suite", "")
    problems = install(form, cell, options.test_image, platform, manifest, suite, output)
    if options.relations:
        problems += relations(form, cell, options.test_image, platform, suite, output)
    if not linted:
        problems.insert(0, f"{form} lint failed ({output})")
    if not verified:
        problems.insert(0, f"check-candidate.py failed ({output / 'check-candidate.log'})")
    checked = "lint, install, relations" if options.relations else "lint, install"
    (output / "result.txt").write_text("".join(f"{p}\n" for p in problems) or f"PASS ({checked})\n")
    for problem in problems:
        print(f"{manifest['target']}: {problem}")
    print(f"{manifest['target']}: {'FAIL' if problems else 'PASS'} ({checked}; logs in {output})")
    raise SystemExit(1 if problems else 0)


if __name__ == "__main__":
    main()
