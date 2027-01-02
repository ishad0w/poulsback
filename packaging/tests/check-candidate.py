#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Verify a signed candidate against pinned digests and compile against its headers.

Every file is checked against the manifest, every signature against the pinned
public key, every package's version against the release identity, and the
kernel payload against the shared build, and every package for its licence
files and for files that another user than root could change, before a probe module is built from
the packaged headers in the target SDK.
"""

import argparse
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tarfile
import tempfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from build_targets import ARCHITECTURES  # noqa: E402

LOCK = Path(__file__).resolve().parents[1] / "release.lock.json"
SPEC = Path(__file__).resolve().parents[1] / "packages.json"
KERNEL_LOCK = Path(__file__).resolve().parents[2] / "kernel/linux/6.1/sources.lock.json"
SOURCE = re.compile(r"\.(c|cc|cpp|cxx|h|hh|hpp|S|s|rs|y|l|patch|diff|orig|rej)$")
ARCHIVE = re.compile(r"\.(tar(\.[a-z0-9]+)?|tgz|tbz2?|txz|zip|7z|deb|rpm|xbps|gpkg|apk)$")
# Files a kernel build adds to the headers tree (configuration, generated headers,
# Kbuild command records, host tools and their flex/bison output).
GENERATED = re.compile(
    r"^(\.config|Module\.symvers|System\.map|arch/x86/boot/bzImage|include/(generated|config)/.*|arch/[^/]+/include/generated/.*"
    r"|(.*/)?\.[^/]+\.cmd|.*\.o|scripts/.*\.(lex\.c|tab\.[ch])"
    r"|scripts/mod/(devicetable-offsets\.[hs]|elfconfig\.h)|scripts/module\.lds"
    r"|tools/objtool/objtool)$"
)
# Third-party development headers a package may ship (the XLibre server SDK).
THIRD_PARTY_HEADERS = ("usr/include/xorg/",)
KEY_FILES = {
    "deb": "test-keyring.gpg",
    "xbps": "void-signing.pub.pem",
    "gentoo": "test-signing-key.gpg",
}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def deb_packages(candidate, suite, arch, keyring):
    """Follow the signed chain InRelease -> Packages of Debian's ARCH -> .deb; return {deb: fields}."""
    dists = candidate / "dists" / suite
    subprocess.run(["gpgv", "--quiet", "--keyring", keyring, dists / "InRelease"], check=True)
    release = (dists / "InRelease").read_text()
    sums = {name: sha for sha, name in re.findall(r"^ ([0-9a-f]{64}) +\d+ (\S+)$", release, re.M)}
    name = f"main/binary-{arch}/Packages"
    index = dists / name
    if sums.get(name) != digest(index):
        raise ValueError("Packages index differs from the signed Release")
    packages = {}
    for stanza in index.read_text().strip().split("\n\n"):
        fields = dict(re.findall(r"^([A-Za-z0-9-]+): (.*)$", stanza, re.M))
        deb = candidate / fields["Filename"]
        if digest(deb) != fields["SHA256"]:
            raise ValueError(f"{deb.name} differs from the signed index")
        packages[deb] = fields
    if set(packages) != set(candidate.rglob("*.deb")):
        raise ValueError("Candidate contains packages outside the signed index")
    return packages


def xbps_packages(candidate, arch, key):
    """Check the index key against the pin and every package's detached signature."""
    index = candidate / f"{arch}-repodata"
    meta = plistlib.loads(
        subprocess.check_output(["tar", "--zstd", "-xOf", index, "index-meta.plist"])
    )
    if meta["public-key"] != key.read_bytes():
        raise ValueError("Repository index is signed by a different key")
    entries = plistlib.loads(
        subprocess.check_output(["tar", "--zstd", "-xOf", index, "index.plist"])
    )
    packages = {}
    for name, entry in entries.items():
        archive = candidate / f"{entry['pkgver']}.{entry['architecture']}.xbps"
        subprocess.run(
            ["openssl", "dgst", "-sha256", "-verify", key, "-signature"]
            + [archive.with_suffix(".xbps.sig2"), archive],
            check=True,
            capture_output=True,
        )
        if digest(archive) != entry["filename-sha256"]:
            raise ValueError(f"{archive.name} differs from the signed index")
        packages[archive] = {"Package": name, "Version": entry["pkgver"][len(name) + 1 :]}
    if set(packages) != set(candidate.glob("*.xbps")):
        raise ValueError("Candidate contains packages outside the signed index")
    return packages


def gentoo_packages(candidate, keyring, image):
    """Verify the signed overlay Manifest tree (Gentoo's gemato, in the target SDK) and
    the distfiles it names."""
    overlay = candidate / "overlay"
    subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "--pull=never",
            "--network=none",
            "--user",
            f"{os.getuid()}:{os.getgid()}",
            "--env",
            "HOME=/tmp",
            "-v",
            f"{candidate}:/candidate:ro",
            image,
            "gemato",
            "verify",
            "--require-signed-manifest",
            "--no-refresh-keys",
            "--openpgp-key",
            f"/candidate/{keyring.relative_to(candidate)}",
            "/candidate/overlay",
        ],
        check=True,
        capture_output=True,
    )
    packages = {}
    # Portage reads DIST entries only from a package's plain Manifest.
    if list(overlay.glob("*/*/Manifest.gz")):
        raise ValueError("a package Manifest is compressed; Portage cannot read its DIST entries")
    for manifest in overlay.glob("*/*/Manifest"):
        for line in manifest.read_text().splitlines():
            kind, name, size, *hashes = line.split()
            if kind != "DIST":
                continue
            distfile = next(candidate.glob(f"distfiles/*/{name}"))
            sha512 = dict(zip(hashes[::2], hashes[1::2], strict=True))["SHA512"]
            data = distfile.read_bytes()
            if len(data) != int(size) or hashlib.sha512(data).hexdigest() != sha512:
                raise ValueError(f"{name} differs from its signed Manifest")
        package = manifest.parent.name
        for ebuild in manifest.parent.glob("*.ebuild"):
            packages[ebuild] = {"Package": package, "Version": ebuild.stem[len(package) + 1 :]}
    if len(packages) != len(list(overlay.glob("*/*/*.ebuild"))) or not packages:
        raise ValueError("an ebuild lacks a signed package Manifest")
    return packages


def apk_streams(path):
    """The gzip streams of an apk (signature, control, data) or an APKINDEX, undecoded."""
    data, streams = path.read_bytes(), []
    while data:
        inflater = zlib.decompressobj(31)
        inflater.decompress(data)
        streams.append(data[: len(data) - len(inflater.unused_data)])
        data = inflater.unused_data
    return streams


def apk_member(stream, name=None):
    """(name, bytes) of a member of one gzip stream: NAME, or the first when None."""
    with tarfile.open(fileobj=io.BytesIO(zlib.decompress(stream, 31))) as tar:
        member = tar.getmember(name) if name else tar.next()
        return member.name, tar.extractfile(member).read()


def apk_signed(streams, key, work):
    """Verify the signature stream over the control stream with the pinned public key."""
    name, signature = apk_member(streams[0])
    if name != f".SIGN.RSA.{key.name}":
        raise ValueError(f"signed by {name}, not by the pinned key {key.name}")
    (work / "signature").write_bytes(signature)
    (work / "signed").write_bytes(streams[1])
    subprocess.run(
        ["openssl", "dgst", "-sha1", "-verify", key, "-signature", work / "signature"]
        + [work / "signed"],
        check=True,
        capture_output=True,
    )


def apk_packages(candidate, arch, key):
    """Follow the signed chain APKINDEX -> package control checksum -> signed .apk."""
    with tempfile.TemporaryDirectory() as work:
        return apk_signed_packages(candidate / "alpine" / arch, arch, key, Path(work))


def apk_signed_packages(directory, arch, key, work):
    streams = apk_streams(directory / "APKINDEX.tar.gz")
    apk_signed(streams, key, work)
    packages = {}
    index = apk_member(streams[1], "APKINDEX")[1].decode()
    for stanza in index.strip().split("\n\n"):
        fields = dict(re.findall(r"^(\w):(.*)$", stanza, re.M))
        apk = directory / f"{fields['P']}-{fields['V']}.apk"
        parts = apk_streams(apk)
        apk_signed(parts, key, work)
        if fields["C"] != "Q1" + base64.b64encode(hashlib.sha1(parts[1]).digest()).decode():
            raise ValueError(f"{apk.name} differs from the signed index")
        info = dict(
            re.findall(r"^(\w+) = (.*)$", apk_member(parts[1], ".PKGINFO")[1].decode(), re.M)
        )
        if (info["pkgname"], info["pkgver"], info["arch"]) != (fields["P"], fields["V"], arch):
            raise ValueError(f"{apk.name}: .PKGINFO differs from the signed index")
        packages[apk] = {"Package": fields["P"], "Version": fields["V"]}
    if set(packages) != set(directory.glob("*.apk")):
        raise ValueError("Candidate contains packages outside the signed index")
    return packages


def check_versions(form, packages, manifest):
    """One release identity: every package carries the release's version."""
    versions = manifest["versions"]
    expected = {
        "deb": {
            versions["deb"],
            versions["deb_kernel"],
        },
        "xbps": {versions["xbps"], versions["xbps_kernel"]},
        "gentoo": {versions["gentoo"], versions["gentoo_kernel"]},
        "apk": {f"{versions['apk']}-r0"},
    }[form]
    expected |= set(manifest.get("xlibre_versions", {}).values())  # the pinned XLibre packages
    if form == "gentoo":  # replacement applications keep their upstream version plus _p<release>
        expected |= {
            app["version"] + versions["gentoo_app_suffix"]
            for app in manifest.get("apps", {}).values()
        }
    found = {fields["Package"]: fields["Version"] for fields in packages.values()}
    wrong = {name: version for name, version in found.items() if version not in expected}
    if wrong:
        raise ValueError(f"Packages outside the release identity: {wrong}")


def extract(form, package, directory):
    if form == "deb":
        subprocess.run(["dpkg-deb", "-x", package, directory], check=True)
    elif form == "xbps":  # zstd tar archives; GNU tar and zstd are on every build host and runner
        subprocess.run(["tar", "--zstd", "-xf", package, "-C", directory], check=True)
    else:  # apk and gentoo: tar reads concatenated gzip streams
        subprocess.run(
            ["tar", "-xf", package, "-C", directory], check=True, stderr=subprocess.DEVNULL
        )


def archive_members(form, package):
    """The tar entries of a package's files."""
    if form == "gentoo":
        source = {"name": package}
    else:
        if form == "deb":
            data = subprocess.check_output(["dpkg-deb", "--fsys-tarfile", package])
        elif form == "xbps":
            data = subprocess.check_output(["zstd", "-dcq", package])
        else:
            data = zlib.decompress(apk_streams(package)[-1], 31)
        source = {"fileobj": io.BytesIO(data)}
    with tarfile.open(**source) as tar:
        return tar.getmembers()


def check_owners(form, candidate, packages):
    """Every packaged entry belongs to root and nobody else can write it; only the X server's
    wrapper is setuid. Return the number of entries checked."""
    artifacts = sorted(candidate.glob("distfiles/*/*") if form == "gentoo" else packages)
    findings, checked = [], 0
    for artifact in artifacts:
        for member in archive_members(form, artifact):
            checked += 1
            problems = []
            if (member.uid, member.gid) != (0, 0):
                problems.append(f"owner {member.uid}:{member.gid}")
            if not member.issym() and member.mode & 0o022:
                problems.append(f"mode {member.mode:o}")
            if member.mode & 0o6000 and Path(member.name).name != "Xorg.wrap":
                problems.append("setuid or setgid")
            if problems:
                findings.append(f"{artifact.name}: {member.name}: {', '.join(problems)}")
    if findings:
        raise ValueError(
            f"{len(findings)} entries with a wrong owner or mode:\n" + "\n".join(findings[:40])
        )
    if not checked:
        raise ValueError("No packaged files to check")
    return checked


def kernel_tree(form, candidate, packages, release, extracted):
    """Extract the kernel and headers; return (vmlinuz, headers directory)."""
    if form == "gentoo":
        extract(form, next(candidate.glob("distfiles/*/poulsback-kernel-bin-*.tar.xz")), extracted)
        headers = extracted / f"usr/src/linux-{release}"
        return headers / "arch/x86/boot/bzImage", headers
    names = {
        "deb": (f"linux-image-{release}", f"linux-headers-{release}"),
        "xbps": ("linux-poulsback", "linux-poulsback-headers"),
        "apk": (f"linux-poulsback-{release}", f"linux-poulsback-headers-{release}"),
    }[form]
    for path, fields in packages.items():
        if fields["Package"] in names:
            extract(form, path, extracted)
    return extracted / f"boot/vmlinuz-{release}", next(extracted.glob(f"usr/src/*-{release}"))


def upstream_digests(archive, names):
    """SHA-256 of the upstream archive members that the headers tree also has."""
    lock = json.loads(KERNEL_LOCK.read_text())["archive"]
    if digest(archive) != lock["sha256"]:
        raise ValueError(f"{archive} is not the pinned {lock['name']}")
    found = {}
    with tarfile.open(archive) as tar:
        for member in tar:
            name = member.name.split("/", 1)[-1]
            if name not in names:
                continue
            if member.issym():
                found[name] = f"link:{member.linkname}"
            elif member.isfile():
                found[name] = hashlib.sha256(tar.extractfile(member).read()).hexdigest()
    return found


def is_elf(path):
    with path.open("rb") as stream:
        return stream.read(4) == b"\x7fELF"


def check_no_source(form, candidate, packages, release, upstream, work):
    """Fail on any shipped source beyond the stock kernel headers; return the count checked."""
    if form == "gentoo":
        artifacts = sorted(candidate.glob("distfiles/*/*"))
        for ebuild in candidate.glob("overlay/*/*/*.ebuild"):
            if "/sources/" in ebuild.read_text():
                raise ValueError(f"{ebuild.name} fetches from a source location")
    else:
        artifacts = sorted(packages)
    findings, checked = [], 0
    for index, artifact in enumerate(artifacts):
        root = work / str(index)
        root.mkdir()
        extract(form, artifact, root)
        trees = [t for t in root.glob(f"usr/src/*{release}") if t.is_dir()]
        if len(trees) > 1:
            raise ValueError(f"{artifact.name}: several kernel trees")
        tree = trees[0] if trees else None
        if tree is not None:
            members = {
                str(f.relative_to(tree)): f
                for f in tree.rglob("*")
                if f.is_file() or f.is_symlink()
            }
            stock = upstream_digests(upstream, set(members))
            for name, path in members.items():
                if name in stock:
                    ours = f"link:{os.readlink(path)}" if path.is_symlink() else digest(path)
                    if ours != stock[name]:
                        findings.append(f"{artifact.name}: {name} differs from upstream")
                elif not (GENERATED.match(name) or (name.startswith("scripts/") and is_elf(path))):
                    findings.append(f"{artifact.name}: {name} is not upstream or generated")
        for path in root.rglob("*"):
            if path.is_symlink() or not path.is_file():
                continue
            checked += 1
            name = str(path.relative_to(root))
            if tree is not None and path.is_relative_to(tree):
                continue
            if ARCHIVE.search(name) or path.name == "dkms.conf" or "/packaging/" in f"/{name}":
                findings.append(f"{artifact.name}: {name} is an archive or source tree")
            elif SOURCE.search(name) and not name.startswith(THIRD_PARTY_HEADERS):
                findings.append(f"{artifact.name}: {name} is source")
    if findings:
        raise ValueError("Shipped source:\n" + "\n".join(findings[:40]))
    return checked


def check_ddx_config(form, packages, work):
    """Each DDX package ships 10-poulsback.conf, so the server selects poulsback without an
    xorg.conf; return the DDX package names checked."""
    servers = json.loads(SPEC.read_text())["servers"].values()
    names = {server[form]["ddx_name"] for server in servers}
    expected = (SPEC.parents[1] / "src/xorg/10-poulsback.conf").read_bytes()
    checked = []
    for index, (path, fields) in enumerate(sorted(packages.items())):
        if fields["Package"] not in names:
            continue
        root = work / str(index)
        root.mkdir()
        extract(form, path, root)
        conf = root / "usr/share/X11/xorg.conf.d/10-poulsback.conf"
        if not conf.is_file() or conf.read_bytes() != expected:
            raise ValueError(f"{path.name} lacks the packaged 10-poulsback.conf")
        checked.append(fields["Package"])
    if not checked:
        raise ValueError(f"No DDX package among {sorted(names)}")
    return sorted(checked)


def licence_dirs(form, path, fields):
    """Where a package keeps its notices: Debian's /usr/share/doc/<package>, elsewhere
    /usr/share/licenses/<package>; a Gentoo distfile names its <P> (the graphics one under
    rootfs/), or the replacement application's poulsback-<name> its app build installs."""
    name = fields["Package"]
    if form == "deb":
        return [f"usr/share/doc/{name}"]
    if form != "gentoo":
        return [f"usr/share/licenses/{name}"]
    p = path.stem
    return [
        f"usr/share/licenses/{p}",
        f"rootfs/usr/share/licenses/{p}",
        f"usr/share/licenses/poulsback-{name}",
    ]


def check_licences(form, candidate, packages, work):
    """Every package carries its copyright file, and off Debian the full GPL text beside one
    that names Debian's /usr/share/common-licenses copy; return the package names checked."""
    findings, checked = [], []
    for index, (path, fields) in enumerate(sorted(packages.items())):
        root = work / str(index)
        root.mkdir()
        if form == "gentoo":  # the ebuild's distfile: ${P}.tar.xz, an application's ${P}-poulsback
            artifacts = [
                distfile
                for name in (f"{path.stem}.tar.xz", f"{path.stem}-poulsback.tar.xz")
                for distfile in candidate.glob(f"distfiles/*/{name}")
            ]
        else:
            artifacts = [path]
        for artifact in artifacts:
            extract(form, artifact, root)
        dirs = licence_dirs(form, path, fields)
        found = [root / d for d in dirs if (root / d / "copyright").is_file()]
        notices = (found[0] / "copyright").read_text() if found else ""
        if not notices:
            findings.append(f"{path.name}: no {dirs[0]}/copyright")
            continue
        if form != "deb" and "/usr/share/common-licenses/GPL-2" in notices:
            gpl = found[0] / "GPL-2"
            if not gpl.is_file() or "Version 2, June 1991" not in gpl.read_text():
                findings.append(f"{path.name}: no GPL-2 text beside {dirs[0]}/copyright")
                continue
        checked.append(fields["Package"])
    if findings:
        raise ValueError("Missing licence files:\n" + "\n".join(findings[:40]))
    return sorted(checked)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cell", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--manifest-sha256", required=True, help="Producer's manifest SHA-256")
    parser.add_argument("--key-sha256", required=True, help="Producer's public key SHA-256")
    parser.add_argument(
        "--upstream-kernel", required=True, type=Path, help="The pinned upstream Linux archive"
    )
    args = parser.parse_args()
    cell, output = args.cell.resolve(), args.output.resolve()
    manifest_path = cell / "manifest.json"
    if digest(manifest_path) != args.manifest_sha256:
        raise ValueError("Candidate manifest differs from the package producer pin")
    manifest = json.loads(manifest_path.read_text())
    lock = json.loads(LOCK.read_text())
    target = lock["targets"][manifest["target"]]
    form = {"ebuild": "gentoo"}.get(target["format"], target["format"])
    release = manifest["kernel_release"]
    candidate = cell / "candidate"
    files = {
        str(path.relative_to(candidate)): digest(path)
        for path in candidate.rglob("*")
        if path.is_file()
    }
    if files != manifest["candidate"]:
        raise ValueError("Candidate differs from its release manifest")
    # apk names its key after the signing key: the one *.rsa.pub at the repository root.
    key = (
        next(iter(candidate.glob("*.rsa.pub")), candidate / "missing.rsa.pub")
        if form == "apk"
        else candidate / KEY_FILES[form]
    )
    if digest(key) != args.key_sha256:
        raise ValueError("Candidate public key differs from the package producer pin")
    arch = ARCHITECTURES[target["arch"]]
    if form == "deb":
        packages = deb_packages(candidate, target["suite"], arch.debian, key)
    elif form == "xbps":
        packages = xbps_packages(candidate, target["arch"], key)
    elif form == "apk":
        packages = apk_packages(candidate, arch.alpine, key)
    else:
        packages = gentoo_packages(candidate, key, manifest["image"])
    check_versions(form, packages, manifest)
    owners = check_owners(form, candidate, packages)

    output.mkdir(mode=0o700)
    extracted = output / "extracted"
    extracted.mkdir()
    vmlinuz, headers = kernel_tree(form, candidate, packages, release, extracted)
    payload_files = {
        "vmlinuz": vmlinuz,
        "poulsback.ko": next(
            extracted.glob(f"**/modules/{release}/kernel/drivers/gpu/drm/gma500/poulsback.ko")
        ),
        "Module.symvers": headers / "Module.symvers",
        "config": headers / ".config",
    }
    for name, path in payload_files.items():
        if digest(path) != manifest["kernel_payload"][name]:
            raise ValueError(f"Packaged {name} differs from the shared kernel")
    scan = output / "no-source"
    scan.mkdir()
    scanned = check_no_source(form, candidate, packages, release, args.upstream_kernel, scan)
    ddx = []
    if form != "gentoo":  # Gentoo stages it from its distfiles at merge time
        (output / "ddx").mkdir()
        ddx = check_ddx_config(form, packages, output / "ddx")
    (output / "licences").mkdir()
    licences = check_licences(form, candidate, packages, output / "licences")
    probe_recipe = Path(__file__).with_name("header-module.sh")
    subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "--pull",
            "never",
            "--network",
            "none",
            "--memory=16g",
            "--pids-limit=256",
            "--cpus",
            "2",
            "--volume",
            f"{output}:/check",
            "--volume",
            f"{probe_recipe}:/header-module.sh:ro",
            manifest["image"],
            "sh",
            "/header-module.sh",
            f"/check/extracted/{headers.relative_to(extracted)}",
            release,
            "/check/probe",
        ],
        check=True,
    )
    result = {
        "candidate_manifest": args.manifest_sha256,
        "public_key": args.key_sha256,
        "packages": len(packages),
        "module": digest(output / "probe/pb_header_probe.ko"),
        "kernel_release": release,
        "no_source_files_checked": scanned,
        "root_owned_entries": owners,
        "ddx_config": ddx,
        "licences": licences,
    }
    (output / "check.json").write_text(json.dumps(result, indent=2) + "\n")
    print(
        f"PASS {manifest['target']} {len(packages)} signed packages, root-owned, kernel, header probe, no shipped source, licences"
    )


if __name__ == "__main__":
    main()
