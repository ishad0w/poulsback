# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Restore the signed Linux sources declared by the project."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import urllib.request


ROOT = Path(__file__).resolve().parents[1]
# The series a command takes when none is named: the one the packages build.
SERIES = "6.1"


def all_series(root=ROOT):
    """Every kernel series with an input directory, the oldest first."""
    locks = (root / "kernel/linux").glob("*/sources.lock.json")
    return sorted((p.parent.name for p in locks), key=lambda n: [int(x) for x in n.split(".")])


def series_directory(series=SERIES, root=ROOT):
    """The input directory of a kernel series, kernel/linux/SERIES/; its source lock alone names the
    exact release (docs/development/building.md#kernel-dependencies)."""
    directory = root / "kernel/linux" / series
    lock = directory / "sources.lock.json"
    if not lock.is_file():
        raise ValueError(f"Expected the kernel/linux/{series}/ input directory with its lock")
    version = json.loads(lock.read_text()).get("version")
    if not isinstance(version, str) or not re.fullmatch(re.escape(series) + r"\.[0-9]+", version):
        raise ValueError(f"kernel/linux/{series}/ locks {version!r}, not a {series} release")
    return directory


SOURCE_DIRECTORY = series_directory()
# The lock keys that name a series' configuration files: the result (on x86_64 only where it is packaged), the base and the
# fragments in merge order.
CONFIG_INPUTS = ("config", "config_base", "config_common", "config_fragment")
GMA500 = Path("drivers/gpu/drm/gma500")
# Every kernel and module build's make prefix and environment.
KERNEL_MAKE = ("make", "ARCH=x86", "CC=gcc", "HOSTCC=gcc")


def kernel_env():
    """The environment for a kernel or module build: no outer make or Kbuild overrides
    (MAKEFLAGS, MFLAGS, GNUMAKEFLAGS, KBUILD_OUTPUT, LOCALVERSION), the C locale."""
    env = {
        name: value
        for name, value in os.environ.items()
        if name not in ("MAKEFLAGS", "MFLAGS", "GNUMAKEFLAGS", "KBUILD_OUTPUT", "LOCALVERSION")
    }
    env["LC_ALL"] = "C"
    return env


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def checked_input(directory, item):
    path = (directory / item["name"]).resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"Expected an ordinary archive or signature: {path}")
    if "bytes" in item and path.stat().st_size != item["bytes"]:
        raise ValueError(f"Input has a different size: {path}")
    if digest(path) != item["sha256"]:
        raise ValueError(f"Input has a different SHA-256: {path}")
    return path


def verify_signature(archive, signature, public_key, fingerprint, output):
    keyring = output / "kernel-release.gpg"
    subprocess.run(
        [
            "gpg",
            "--batch",
            "--no-options",
            "--homedir",
            str(output),
            "--dearmor",
            "--output",
            str(keyring),
            str(public_key),
        ],
        check=True,
    )
    with subprocess.Popen(["xz", "-dc", str(archive)], stdout=subprocess.PIPE) as stream:
        result = subprocess.run(
            [
                "gpgv",
                "--homedir",
                str(output),
                "--keyring",
                str(keyring),
                "--status-fd",
                "1",
                str(signature),
                "-",
            ],
            stdin=stream.stdout,
            capture_output=True,
            text=True,
        )
        stream.stdout.close()
        unpack_status = stream.wait()
    (output / "signature.log").write_text(result.stdout + result.stderr)
    signature_prefix = f"[GNUPG:] VALIDSIG {fingerprint} "
    if (
        result.returncode
        or unpack_status
        or not any(line.startswith(signature_prefix) for line in result.stdout.splitlines())
    ):
        raise ValueError("Upstream Linux signature verification failed")


def load_lock(directory=SOURCE_DIRECTORY, arch="i686"):
    """The series' lock for ARCH. Its configuration and stack policy keys are i686's, the released
    architecture; its `x86_64` holds the ones that differ there and the patch of Linux itself. Only
    the series with an x86_64 package has a checked-in result (`config`) for it."""
    lock = json.loads((directory / "sources.lock.json").read_text())
    x86_64 = lock.pop("x86_64")
    if arch == "x86_64":
        del lock["config"]  # i686's
        lock.update(x86_64)
    return lock


def patch_linux(linux, directory, lock, logfile):
    """The LOCK's patch of Linux outside gma500, which only x86_64 has, applied to the tree LINUX."""
    if "linux_patch" not in lock:
        return
    path = directory / lock["linux_patch"]
    command = ["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", str(path)]
    with logfile.open("w") as log:
        for options in (["--dry-run"], []):
            result = subprocess.run(
                [*command, *options],
                cwd=linux,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env={**os.environ, "LC_ALL": "C"},
            )
            log.write(result.stdout)
            if result.returncode or re.search(r"\boffset\b", result.stdout):
                raise ValueError(f"Patch requires review: {logfile}")


def verified_archive(inputs, output, directory=SOURCE_DIRECTORY):
    lock = load_lock(directory)
    archive = checked_input(inputs, lock["archive"])
    signature = checked_input(inputs, lock["signature"])
    verify_signature(
        archive,
        signature,
        directory / lock["signature"]["key"],
        lock["signature"]["fingerprint"],
        output,
    )
    return archive, signature


def extract_archive(archive, destination):
    destination.mkdir()
    subprocess.run(
        ["tar", "-xf", str(archive), "--strip-components=1", "-C", str(destination)],
        check=True,
    )


class HTTPSRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not newurl.startswith("https://"):
            raise ValueError("Download redirected away from HTTPS")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def download(item, destination):
    """A locked input over HTTPS only, never past its locked size when it has one;
    the caller checks its SHA-256."""
    url = item["url"]
    if not url.startswith("https://"):
        raise ValueError("Download requires HTTPS")
    opener = urllib.request.build_opener(HTTPSRedirects)
    with opener.open(url, timeout=30) as source, destination.open("xb") as output:
        if "bytes" not in item:
            shutil.copyfileobj(source, output)
            return
        remaining = item["bytes"]
        while block := source.read(min(1024 * 1024, remaining + 1)):
            remaining -= len(block)
            if remaining < 0:
                raise ValueError(f"Download exceeds the locked size: {url}")
            output.write(block)
        if remaining:
            raise ValueError(f"Download is shorter than the locked size: {url}")


def fetch(output, inputs=None, *, extract=False, series=SERIES):
    output = Path(os.path.abspath(output))
    if output != output.resolve():
        raise ValueError("Use a canonical restoration output path")
    if output.is_relative_to(ROOT) or (inputs and output.is_relative_to(inputs.resolve())):
        raise ValueError("Use a new output directory outside the checkout and inputs")
    directory = series_directory(series)
    output.mkdir(mode=0o700)
    lock = load_lock(directory)
    for name in ("archive", "signature"):
        item = lock[name]
        destination = output / item["name"]
        if inputs is None:
            download(item, destination)
        else:
            shutil.copyfile(checked_input(inputs, item), destination)
    archive, signature = verified_archive(output, output, directory)
    if extract:
        extract_archive(archive, output / "linux")
    report = {
        "status": "VERIFIED_SIGNED_LINUX_SOURCES",
        "version": lock["version"],
        "source_lock_sha256": digest(directory / "sources.lock.json"),
        "archive": archive.name,
        "signature": signature.name,
    }
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report
