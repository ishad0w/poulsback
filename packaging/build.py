#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Build native Poulsback packages from the inputs fixed by the checkout."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from build_targets import ARCHITECTURES
from kernel_source import checked_input, digest, load_lock, series_directory


ROOT = Path(__file__).resolve().parents[1]


def load_tool(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


renderer = load_tool("poulsback_render_packages", ROOT / "packaging/tools/render-packages.py")


def kernel_builder(driver):
    tools = driver / "tools"
    sys.path.insert(0, str(tools))
    spec = importlib.util.spec_from_file_location(
        "poulsback_kernel_builder", tools / "build-kernel.py"
    )
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    return builder


# --ccache: Kbuild's gcc and HOSTCC resolve to the kernel image's ccache links; the statistics of
# this build alone go to ccache-stats.log, also when it fails.
CCACHE_RUN = (
    'export PATH="/usr/lib/ccache:$PATH" && ccache --zero-stats >/dev/null && "$@"; status=$?;'
    ' ccache --show-stats --verbose >/out/ccache-stats.log; exit "$status"'
)
# The target whose image builds the kernel of every target of an architecture.
KERNEL_TARGETS = {"i686": "debian-12-i386", "x86_64": "debian-12-amd64"}
IMAGE_ROLES = ("image", "graphics_image", "xlibre_image", "apps_image")
STAGES = ("all", "kernel", "userspace", "package", "release")


def kernel_name(series, arch):
    """What a matrix build calls an architecture's kernel of SERIES (its directory is linux-NAME). The
    i686 one has the series alone, and no other's name begins with a series: the names are prefixes
    of cache keys (.github/workflows/packages.yml)."""
    return series if arch == "i686" else f"{arch}-{series}"


def image_roles(target):
    """The target's build images by release.lock role (apps_images.<app> for per-app images)."""
    roles = {role: target[role] for role in IMAGE_ROLES if role in target}
    roles.update({f"apps_images.{app}": ref for app, ref in target.get("apps_images", {}).items()})
    return roles


def apply_images(lock, path):
    """Replace the lock's local image IDs by the registry references of packaging/images/images.py
    refs, pull each that is not local and return the digest (or local ID) each resolved to."""
    digests = {}
    for name, entry in json.loads(path.read_text()).items():
        target = lock["targets"][name]
        for role, reference in entry["roles"].items():
            field, _, app = role.partition(".")
            if app:
                target.setdefault(field, {})[app] = reference
            else:
                target[field] = reference
            if reference in digests:
                continue
            # Tags are content-addressed: a local image of the same tag (a local images.py
            # build) is the same recipe; otherwise pull it.
            inspect = ["docker", "image", "inspect", "--format", "{{json .}}", reference]
            found = subprocess.run(inspect, capture_output=True, text=True)
            if found.returncode:
                platform = ARCHITECTURES[target["arch"]].platform
                subprocess.run(
                    ["docker", "pull", "--quiet", "--platform", platform, reference],
                    check=True,
                    stdout=subprocess.DEVNULL,
                )
                found = subprocess.run(inspect, capture_output=True, text=True, check=True)
            image = json.loads(found.stdout)
            digests[reference] = (image.get("RepoDigests") or [image["Id"]])[0]
    return digests


def git(*arguments):
    return subprocess.check_output(["git", "-C", str(ROOT), *arguments], text=True).strip()


def container(output, image, jobs, workdir, command, logfile, mounts=(), *, root=False, env=()):
    with (output / logfile).open("w") as log:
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
                str(jobs),
                "--user",
                "0:0" if root else f"{os.getuid()}:{os.getgid()}",
                "--mount",
                f"type=bind,src={output},dst=/out",
                *[argument for mount in mounts for argument in ("--mount", mount)],
                *[argument for item in env for argument in ("--env", item)],
                "--workdir",
                workdir,
                image,
                *command,
            ],
            stdout=log,
            stderr=subprocess.STDOUT,
            check=True,
        )


def index_candidate(target, output, jobs):
    container(
        output,
        target["image"],
        jobs,
        "/out",
        [
            "sh",
            "/out/driver/packaging/targets/debian/index.sh",
            target["suite"],
            "/out/packages",
            "/out/candidate",
            ARCHITECTURES[target["arch"]].debian,
        ],
        "apt-index.log",
    )
    repo = output / "candidate"
    suite = repo / "dists" / target["suite"]
    with tempfile.TemporaryDirectory(prefix="poulsback-sign-") as keyring:
        gpg = ["gpg", "--homedir", keyring, "--no-options", "--batch"]
        subprocess.run(
            [
                *gpg,
                "--pinentry-mode",
                "loopback",
                "--passphrase",
                "",
                "--quick-generate-key",
                "Poulsback local package test <test@invalid>",
                "ed25519",
                "sign",
                "1d",
            ],
            check=True,
        )
        with (repo / "test-keyring.gpg").open("xb") as stream:
            subprocess.run([*gpg, "--export"], stdout=stream, check=True)
        subprocess.run(
            [*gpg, "--clearsign", "--output", str(suite / "InRelease"), str(suite / "Release")],
            check=True,
        )


def source_date(receipt):
    """Package timestamps follow the release's build time (debpkg, dpkg-deb)."""
    return f"SOURCE_DATE_EPOCH={int(datetime.fromisoformat(receipt['created_at']).timestamp())}"


def target_env(target):
    """What the build and package scripts read of TARGET: its architecture (tools/build_targets.py)
    and whether its packages say how they share a system with another architecture's."""
    return (
        f"POULSBACK_ARCH={target['arch']}",
        *(("POULSBACK_MULTI_ARCH=yes",) if target.get("multi_arch") else ()),
    )


# Targets whose distro packages no XLibre: the pinned server is built here and packaged with
# the stack. Its Xorg.wrap follows the distro's own Xorg (Void ships it, Alpine does not).
XLIBRE_SUID_WRAPPER = {"apk": "false", "xbps": "true"}


def build_xlibre(options, target, lock, output, receipt):
    """Debian builds and packages the pinned XLibre server; other targets install
    XLibre from their distro and only need its ABI SDK for the DDX build, except Alpine and
    Void, which package none: their pinned server is built here and packaged with the stack."""
    pins = lock["xlibre"]
    sources = output / "xlibre-sources"
    sources.mkdir()
    # The scripts read stable names (the pinned name is the lock's alone): KEY.tar.EXT.
    for key in ("xorgproto", "server", "input_libinput"):
        item = pins[key]
        suffix = item["name"][item["name"].index(".tar") :]
        os.link(checked_input(options.inputs.resolve(), item), sources / (key + suffix))
    (output / "xlibre").mkdir()
    if target["format"] == "deb":
        versions = receipt["xlibre_versions"]
        image = target["xlibre_image"]
        command = [
            "sh",
            "/out/driver/packaging/targets/debian/build-xlibre.sh",
            "/out/xlibre-sources",
            "/out/xlibre",
            str(options.jobs),
            versions["server"],
            versions["input_libinput"],
        ]
    elif target["format"] in XLIBRE_SUID_WRAPPER:
        # The packaged server's build also stages the SDK the DDX compiles against.
        image = target["image"]
        command = [
            "sh",
            "/out/driver/packaging/tools/build-xlibre.sh",
            "/out/xlibre-sources",
            "/out/xlibre",
            str(options.jobs),
            "--libexecdir=libexec",
            "-Dsystemd_logind=false",
            f"-Dsuid_wrapper={XLIBRE_SUID_WRAPPER[target['format']]}",
        ]
    else:
        image = target["image"]
        command = [
            "sh",
            "/out/driver/packaging/tools/stage-xlibre-sdk.sh",
            "/out/xlibre-sources",
            "/out/xlibre",
        ]
    container(
        output,
        image,
        options.jobs,
        "/out",
        command,
        "xlibre-build.log",
        env=(source_date(receipt),),
    )


def unowned(member):
    """A source bundle's entry without the account that built it."""
    member.uid = member.gid = 0
    member.uname = member.gname = ""
    return member


def build_graphics(options, target, pin, driver, output, receipt):
    spec = importlib.util.spec_from_file_location(
        "poulsback_mesa", driver / "packaging/tools/mesa.py"
    )
    mesa = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mesa)
    inputs = options.inputs.resolve()
    mesa_lock = json.loads((driver / "src/gallium/graphics.lock.json").read_text())
    mesa_archive = mesa_lock["artifacts"]["mesa"]
    source = checked_input(
        inputs, {"name": mesa_archive["filename"], "sha256": mesa_archive["sha256"]}
    )
    mesa_version = mesa_archive["filename"].removeprefix("mesa-").removesuffix(".tar.xz")
    protocols = checked_input(inputs, pin["wayland"])
    meson = options.meson.resolve()
    if mesa.tree_digest(meson) != pin["meson_tree_sha256"]:
        raise ValueError(f"Input tree has a different SHA-256: {meson}")

    graphics = output / "graphics"
    graphics.mkdir()
    mesa.stage(graphics, source, driver, protocols)
    if (graphics / "mesa-source/VERSION").read_text().strip() != mesa_version:
        raise ValueError("Mesa source version does not match the locked artifact")
    container(
        output,
        target.get("graphics_image", target["image"]),
        options.jobs,
        "/out/graphics",
        ["sh", "/out/driver/packaging/tools/build-mesa.sh", str(options.jobs)],
        "mesa-build.log",
        mounts=(f"type=bind,src={meson},dst=/tool/mesonbuild,readonly",),
        env=(
            *target_env(target),
            f"POULSBACK_MESA_LAYOUT={target.get('mesa_layout', 'glvnd')}",
        ),
    )
    container(
        output,
        target["image"],
        options.jobs,
        "/out",
        [
            "sh",
            "/out/driver/packaging/tools/build-graphics.sh",
            "/out/driver",
            "/out/graphics/mesa-build/src/gallium/drivers/poulsback/libpoulsback.a",
            "/out/graphics",
        ],
        "graphics-build.log",
        env=(*target_env(target), "XLIBRE_PKG_CONFIG_PATH=/out/xlibre/sdk/usr/lib/pkgconfig"),
    )
    mesa_inputs = {
        **pin,
        "source": mesa_archive,
        "version": mesa_version,
        "graphics_image": target.get("graphics_image", target["image"]),
        "layout": target.get("mesa_layout", "glvnd"),
    }
    mesa.write_receipt(graphics / "mesa", receipt["commit"], mesa_inputs=mesa_inputs)
    for directory in ("ddx", "ddx-xlibre", "va"):
        mesa.write_receipt(graphics / directory, receipt["commit"])
    with tarfile.open(output / "graphics-corresponding-source.tar", "x") as bundle:
        bundle.add(protocols, arcname=protocols.name, filter=unowned)
        bundle.add(source, arcname=source.name, filter=unowned)
        bundle.add(output / "driver.tar", arcname="driver.tar", filter=unowned)
        for source in sorted((output / "xlibre-sources").iterdir()):
            bundle.add(source, arcname=source.name, filter=unowned)
    receipt["graphics_source"] = digest(output / "graphics-corresponding-source.tar")


def build_apps(options, target, lock, output, receipt):
    """Build each distribution application the target replaces (release.lock apps: labwc,
    mpv, xfwm4) from its pinned upstream archive and patches, against the target's own
    libraries in its apps image (apps_images names one per application where its build
    dependencies would change the others' builds); installs into apps/<name>/root."""
    inputs = options.inputs.resolve()
    cpu_flags = " ".join(ARCHITECTURES[target["arch"]].cpu_flags)
    receipt["apps"] = {}
    with tarfile.open(output / "apps-corresponding-source.tar", "x") as bundle:
        for name, version in sorted(target["apps"].items()):
            pins = lock["apps"][name]
            image = target.get("apps_images", {}).get(name, target["apps_image"])
            archive = checked_input(inputs, pins["archives"][version])
            directory = output / "apps" / name
            directory.mkdir(parents=True)
            os.link(archive, directory / archive.name)
            patches = [f"/out/driver/packaging/{patch}" for patch in pins["patches"][version]]
            container(
                output,
                image,
                options.jobs,
                "/out",
                [
                    "sh",
                    f"/out/driver/packaging/tools/build-{name}.sh",
                    f"/out/apps/{name}/{archive.name}",
                    version,
                    cpu_flags,
                    str(options.jobs),
                    f"/out/apps/{name}",
                    *patches,
                ],
                f"{name}-build.log",
                env=(source_date(receipt),),
            )
            (directory / archive.name).unlink()
            (directory / "version").write_text(version + "\n")
            container(
                output,
                image,
                options.jobs,
                "/out",
                [
                    "sh",
                    "/out/driver/packaging/tools/app-depends.sh",
                    target["format"],
                    f"/out/apps/{name}/root",
                    f"/out/apps/{name}",
                ],
                f"{name}-depends.log",
            )
            bundle.add(archive, arcname=archive.name, filter=unowned)
            for patch in pins["patches"][version]:
                bundle.add(output / "driver/packaging" / patch, arcname=patch, filter=unowned)
            receipt["apps"][name] = {
                "version": version,
                "archive": pins["archives"][version]["sha256"],
            }
        # The build scripts and configuration the written offers name.
        bundle.add(output / "driver.tar", arcname="driver.tar", filter=unowned)
    receipt["apps_source"] = digest(output / "apps-corresponding-source.tar")


def package_debian(options, target, output, receipt):
    container(
        output,
        target["image"],
        options.jobs,
        "/out",
        [
            "python3",
            "-I",
            "-B",
            "/out/driver/packaging/targets/debian/package-stack.py",
            "--stack",
            "/out/graphics",
            "--output",
            "/out/graphics-packages",
            "--driver",
            receipt["commit"],
            "--version",
            receipt["versions"]["deb"],
            "--kernel-release",
            receipt["kernel_release"],
            "--kernel-version",
            receipt["versions"]["deb_kernel"],
        ],
        "graphics-packages.log",
        env=(source_date(receipt), *target_env(target)),
    )
    if (output / "apps").is_dir():
        # In the apps image: dpkg-shlibdeps reads the libraries the applications link.
        container(
            output,
            target["apps_image"],
            options.jobs,
            "/out",
            [
                "python3",
                "-I",
                "-B",
                "/out/driver/packaging/targets/debian/package-stack.py",
                "--apps",
                "/out/apps",
                "--output",
                "/out/apps-packages",
                "--driver",
                receipt["commit"],
                "--version",
                receipt["versions"]["deb"],
                "--kernel-release",
                receipt["kernel_release"],
                "--kernel-version",
                receipt["versions"]["deb_kernel"],
            ],
            "apps-packages.log",
            env=(source_date(receipt), *target_env(target)),
        )
    for package in [
        *(output / "apps-packages").glob("*.deb"),
        *(output / "graphics-packages").glob("*.deb"),
        *(output / "xlibre/debs").glob("*.deb"),
    ]:
        shutil.copy2(package, output / "packages" / package.name)


def package_native(options, target, output, receipt, archive, payload):
    format_name = target["format"]
    versions = receipt["versions"]
    command = [
        "sh",
        "/out/driver/packaging/tools/package-native.sh",
        format_name,
        receipt["kernel_release"],
        versions[{"ebuild": "gentoo"}.get(format_name, format_name)],
        versions["xbps_kernel" if format_name == "xbps" else "gentoo_kernel"],
        receipt["release_id"],
        "/input/kernel-source.tar.xz",
    ]
    container(
        output,
        target["image"],
        options.jobs,
        "/out",
        command,
        "native-packages.log",
        mounts=(
            f"type=bind,src={archive},dst=/input/kernel-source.tar.xz,readonly",
            f"type=bind,src={payload},dst=/kernel,readonly",
        ),
        root=True,
        env=(source_date(receipt), *target_env(target)),
    )


def build_kernel(options):
    if git("status", "--porcelain"):
        raise ValueError("Build from a clean commit")
    revision = git("rev-parse", "HEAD")
    timestamp = datetime.fromtimestamp(options.build_epoch, timezone.utc)
    output = options.output.resolve()
    inputs = options.inputs.resolve()
    if output.is_relative_to(ROOT) or output.is_relative_to(inputs):
        raise ValueError("Use a new output directory outside the checkout and inputs")
    output.mkdir(mode=0o700)
    driver_archive = output / "driver.tar"
    driver = output / "driver"
    linux = output / "linux"
    driver.mkdir()
    with driver_archive.open("wb") as stream:
        subprocess.run(["git", "-C", str(ROOT), "archive", revision], stdout=stream, check=True)
    subprocess.run(["tar", "-xf", str(driver_archive), "-C", str(driver)], check=True)
    lock = json.loads((driver / "packaging/release.lock.json").read_text())
    kernel_image = options.kernel_image or lock["targets"][KERNEL_TARGETS[options.arch]]["image"]
    source_dir = series_directory(options.series, driver)
    source = load_lock(source_dir, options.arch)
    versions = renderer.versions(timestamp, revision, source["version"])
    builder = kernel_builder(driver)
    # the release module never keeps POULSBACK_SELFCHECK, whatever the builder's environment;
    # the module's version is the packages' release
    archive, signature = builder.prepare_sources(
        inputs,
        output,
        driver=driver,
        series=options.series,
        arch=options.arch,
        selfcheck=False,
        release=versions["release"],
    )
    receipt = {
        "commit": revision,
        "created_at": timestamp.isoformat(),
        "release_id": versions["release_id"],
        "release": versions["release"],
        "series": options.series,
        "kernel_release": versions["kernel_release"],
        "package_version": versions["deb_kernel"],
        "versions": versions,
        "source_lock": digest(source_dir / "sources.lock.json"),
        "kernel_image": kernel_image,
        "kernel_archive": source["archive"]["name"],
        "kernel_selfcheck": False,
    }
    if kernel_image in options.image_digests:
        receipt["kernel_build_image"] = options.image_digests[kernel_image]
    if options.prepare_only:
        (output / "prepared.json").write_text(json.dumps(receipt, indent=2) + "\n")
        return receipt

    payload = output / "kernel"
    payload.mkdir()
    command = builder.build_command(
        Path("/out/driver"),
        "/out/driver/" + source_dir.relative_to(driver).as_posix(),
        options.arch,
        receipt["kernel_release"],
        options.jobs,
        "/out/kernel",
        git("show", "-s", "--format=%cI", revision),
    )
    mounts = env = ()
    if options.ccache:
        # A hit is the object GCC made from the same preprocessed source, flags and compiler in the
        # same build path; ccache compiles .incbin sources itself (the signing certificate).
        options.ccache.mkdir(parents=True, exist_ok=True)
        command = ["sh", "-c", CCACHE_RUN, "sh", *command]
        mounts = (f"type=bind,src={options.ccache.resolve()},dst=/ccache",)
        env = ("CCACHE_DIR=/ccache",)
        receipt["kernel_ccache"] = True
    container(
        output,
        kernel_image,
        options.jobs,
        "/out/linux",
        command,
        "kernel-build.log",
        mounts,
        env=env,
    )
    builder.verify_stack(
        linux / "drivers/gpu/drm/gma500",
        linux / ".config",
        source["stack_policy"],
        output / "kernel-build.log",
    )
    receipt["module_signing_certificate"] = digest(linux / "certs/signing_key.x509")
    module = payload / "modules" / receipt["kernel_release"]
    receipt["kernel_payload"] = {
        "vmlinuz": digest(payload / "boot/vmlinuz"),
        "poulsback.ko": digest(module / "kernel/drivers/gpu/drm/gma500/poulsback.ko"),
        "Module.symvers": digest(payload / "headers/Module.symvers"),
        "config": digest(payload / "boot/config"),
    }
    with tarfile.open(output / "kernel-corresponding-source.tar", "x") as bundle:
        for path in (archive, signature, driver_archive, linux / ".config"):
            bundle.add(path, arcname=path.name, filter=unowned)
    receipt["corresponding_source"] = digest(output / "kernel-corresponding-source.tar")
    (output / "kernel-manifest.json").write_text(json.dumps(receipt, indent=2) + "\n")
    return receipt


def build_target(options, lock, target_name, output, kernel_output, kernel_receipt, parts="all"):
    """Build one target: parts "userspace" (XLibre, graphics, apps; no kernel payload needed) and
    "package" (kernel packages, stack packages, index) split "all" between CI jobs."""
    target = lock["targets"][target_name]
    receipt = {**kernel_receipt, "target": target_name, "image": target["image"]}
    if options.image_digests:
        receipt["build_images"] = {
            role: options.image_digests[ref] for role, ref in image_roles(target).items()
        }
    if target["format"] == "deb":
        # Same release, one build per suite: the suite suffix lets a dist-upgrade
        # move to the newer suite's build (Debian's +debNN convention).
        suffix = target["version_suffix"]
        versions = receipt["versions"]
        receipt["versions"] = {
            **versions,
            "deb": versions["deb"] + suffix,
            "deb_kernel": versions["deb_kernel"] + suffix,
        }
        receipt["package_version"] = receipt["versions"]["deb_kernel"]
        receipt["xlibre_versions"] = {
            name: version + suffix for name, version in lock["xlibre"]["debian_versions"].items()
        }
    elif target["format"] == "apk":
        # One xlibre.APKBUILD: the server and its libinput subpackage share its version.
        receipt["xlibre_versions"] = {"server": lock["xlibre"]["alpine_version"]}
    elif target["format"] == "xbps":
        receipt["xlibre_versions"] = dict(lock["xlibre"]["void_versions"])
    if parts == "package":
        userspace = json.loads((output / "userspace.json").read_text())
        for key in ("commit", "created_at", "release_id"):
            if userspace[key] != receipt[key]:
                raise ValueError(f"{output.name}: its userspace was built for another {key}")
        receipt.update({key: value for key, value in userspace.items() if key not in receipt})
        os.link(
            kernel_output / "kernel-corresponding-source.tar",
            output / "kernel-corresponding-source.tar",
        )
    elif output != kernel_output:
        output.mkdir(mode=0o700)
        shutil.copytree(kernel_output / "driver", output / "driver", copy_function=os.link)
        os.link(kernel_output / "driver.tar", output / "driver.tar")
        if not options.prepare_only and parts == "all":
            os.link(
                kernel_output / "kernel-corresponding-source.tar",
                output / "kernel-corresponding-source.tar",
            )
    if options.prepare_only:
        (output / "prepared.json").write_text(json.dumps(receipt, indent=2) + "\n")
        return
    payload = kernel_output / "kernel"
    if target["format"] == "deb" and parts != "userspace":
        container(
            output,
            target["image"],
            options.jobs,
            "/out",
            [
                "sh",
                "/out/driver/packaging/targets/debian/package-kernel.sh",
                receipt["kernel_release"],
                receipt["package_version"],
                "/kernel",
                "/out/packages",
                str(renderer.load_spec()["kernel_uapi"]),
                ARCHITECTURES[target["arch"]].debian,
            ],
            "kernel-packages.log",
            mounts=(f"type=bind,src={payload},dst=/kernel,readonly",),
            env=(source_date(receipt), *target_env(target)),
        )
    if not options.kernel_only:
        if parts != "package":
            build_xlibre(options, target, lock, output, receipt)
            build_graphics(options, target, lock["mesa"], output / "driver", output, receipt)
            if target.get("apps"):
                build_apps(options, target, lock, output, receipt)
        if parts == "userspace":
            (output / "userspace.json").write_text(json.dumps(receipt, indent=2) + "\n")
            return
        if target["format"] == "deb":
            package_debian(options, target, output, receipt)
        else:
            archive = (options.inputs / receipt["kernel_archive"]).resolve(strict=True)
            package_native(options, target, output, receipt, archive, payload)
    if target["format"] == "deb":
        index_candidate(target, output, options.jobs)
    candidate = output / "candidate"
    receipt["candidate"] = {
        path.relative_to(candidate).as_posix(): digest(path)
        for path in sorted(candidate.rglob("*"))
        if path.is_file()
    }
    (output / "manifest.json").write_text(json.dumps(receipt, indent=2) + "\n")


def build(options):
    if options.build_epoch is None:
        options.build_epoch = int(datetime.now(timezone.utc).timestamp())
    renderer.require_own_userspace(
        renderer.load_spec(), datetime.fromtimestamp(options.build_epoch, timezone.utc)
    )
    lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
    options.image_digests = apply_images(lock, options.images) if options.images else {}
    enabled = tuple(name for name, target in lock["targets"].items() if target.get("enabled", True))
    if options.target and options.target not in lock["targets"]:
        raise ValueError(f"Unknown target {options.target}")
    # A disabled target is in no release; it still builds by name, outside the stages of one.
    if options.target and options.target not in enabled and options.stage != "all":
        raise ValueError(f"{options.target} is disabled in the release lock")
    names = enabled if options.matrix else (options.target,) if options.target else ()
    for name in names:
        if not all(image_roles(lock["targets"][name]).values()):
            raise ValueError(f"The release lock names no images of {name}: give --images")
    if options.target:
        options.arch = lock["targets"][options.target]["arch"]
    architectures = {lock["targets"][name]["arch"] for name in names} or {options.arch}
    # A kernel builds in its architecture's Debian 12 image: the registry's when --images names it.
    kernel_images = {arch: lock["targets"][KERNEL_TARGETS[arch]]["image"] for arch in architectures}
    kernel_images = {
        arch: image if image in options.image_digests else None
        for arch, image in kernel_images.items()
    }
    if options.ccache and not all(kernel_images.values()):
        raise ValueError("--ccache needs the Debian 12 images in --images (they hold ccache)")
    if options.stage != "all":
        options.kernel_image = kernel_images[options.arch]
        return build_stage(options, lock)
    kernels = {}
    for name in names:
        target = lock["targets"][name]
        if options.kernel_only and target["format"] != "deb":
            if options.matrix:
                continue
            raise ValueError("--kernel-only is available for APT targets")
        series_set = target["kernel_series"] if options.matrix else [options.series]
        for series in series_set:
            if series not in target["kernel_series"]:
                raise ValueError(f"{name} does not support Linux {series}")
            kernels.setdefault((series, target["arch"]), []).append(name)

    output = options.output.resolve()
    if output.is_relative_to(ROOT) or output.is_relative_to(options.inputs.resolve()):
        raise ValueError("Use a new output directory outside the checkout and inputs")
    if options.matrix:
        output.mkdir(mode=0o700)
    releases = {}
    for (series, arch), targets in kernels.items():
        kernel_output = output / f"linux-{kernel_name(series, arch)}" if options.matrix else output
        kernel_options = argparse.Namespace(**vars(options))
        kernel_options.output = kernel_output
        kernel_options.series = series
        kernel_options.arch = arch
        kernel_options.kernel_image = kernel_images[arch]
        receipt = build_kernel(kernel_options)

        def run_target(name):
            target_output = output / f"{name}-linux-{series}" if options.matrix else output
            build_target(options, lock, name, target_output, kernel_output, receipt)

        with ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(run_target, targets))
        releases.setdefault(series, (receipt, []))[1].extend(targets)
    if options.matrix and not options.prepare_only:
        for series, (receipt, targets) in releases.items():
            write_release(output, series, receipt, targets)


def write_release(output, series, receipt, targets):
    release = {
        "release_id": receipt["release_id"],
        "release": receipt["release"],
        "commit": receipt["commit"],
        "kernel_release": receipt["kernel_release"],
        "targets": {
            name: digest(output / f"{name}-linux-{series}" / "manifest.json") for name in targets
        },
    }
    (output / f"release-linux-{series}.json").write_text(json.dumps(release, indent=2) + "\n")


def build_stage(options, lock):
    """One CI job's part of a --matrix build, in the same output layout: kernel (linux-NAME, see
    kernel_name), userspace and package (TARGET-linux-SERIES), release (release-linux-SERIES.json)."""
    output = options.output.resolve()
    output.mkdir(mode=0o700, exist_ok=True)
    series = options.series
    kernel_output = output / f"linux-{kernel_name(series, options.arch)}"
    kernel_options = argparse.Namespace(**vars(options))
    kernel_options.output = kernel_output
    if options.stage == "kernel":
        build_kernel(kernel_options)
    elif options.stage == "userspace":
        # Only the driver tree and the release identity, prepared aside: the kernel is another
        # job's, and a local run may already hold it in linux-NAME.
        prepared = output / f".prepare-{options.target}-linux-{series}"
        kernel_options.output = prepared
        kernel_options.prepare_only = True
        receipt = build_kernel(kernel_options)
        target_output = output / f"{options.target}-linux-{series}"
        build_target(options, lock, options.target, target_output, prepared, receipt, "userspace")
        shutil.rmtree(prepared)
    elif options.stage == "package":
        receipt = json.loads((kernel_output / "kernel-manifest.json").read_text())
        if receipt["commit"] != git("rev-parse", "HEAD") or receipt["series"] != series:
            raise ValueError("The kernel output belongs to another commit or series")
        if int(datetime.fromisoformat(receipt["created_at"]).timestamp()) != options.build_epoch:
            raise ValueError("The kernel output belongs to another build epoch")
        target_output = output / f"{options.target}-linux-{series}"
        build_target(
            options, lock, options.target, target_output, kernel_output, receipt, "package"
        )
    else:
        names = sorted(
            path.name.removesuffix(f"-linux-{series}")
            for path in output.glob(f"*-linux-{series}")
            if (path / "manifest.json").is_file()
        )
        if not names:
            raise ValueError(f"No target manifests for Linux {series} in {output}")
        manifests = [
            json.loads((output / f"{name}-linux-{series}" / "manifest.json").read_text())
            for name in names
        ]
        if len({manifest["release_id"] for manifest in manifests}) != 1:
            raise ValueError("The target manifests name different releases")
        write_release(output, series, manifests[0], names)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target")
    parser.add_argument("--series")
    parser.add_argument(
        "--matrix", action="store_true", help="Build every enabled target and kernel series"
    )
    parser.add_argument("--inputs", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=8, choices=range(1, 17), metavar="1–16")
    parser.add_argument(
        "--build-epoch", type=int, help="UTC Unix time shared by every job in the release"
    )
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--kernel-only", action="store_true")
    parser.add_argument("--meson", type=Path, help="Locked Meson Python package directory")
    parser.add_argument(
        "--stage",
        choices=STAGES,
        default="all",
        help="One part of a matrix build, for CI jobs (needs --series and --build-epoch)",
    )
    parser.add_argument(
        "--arch",
        choices=tuple(ARCHITECTURES),
        default="i686",
        help="The kernel stage's architecture; elsewhere the target names it",
    )
    parser.add_argument(
        "--images", type=Path, help="Registry image references (packaging/images/images.py refs)"
    )
    parser.add_argument(
        "--ccache",
        type=Path,
        metavar="DIR",
        help="Compile the kernel through ccache with this cache directory (needs --images)",
    )
    options = parser.parse_args()
    if options.stage != "all":
        if options.matrix or options.kernel_only or options.prepare_only:
            parser.error("--stage excludes --matrix, --kernel-only and --prepare-only")
        if not options.series or options.build_epoch is None:
            parser.error("--stage needs --series and the shared --build-epoch")
        if bool(options.target) != (options.stage in ("userspace", "package")):
            parser.error("--target goes with the userspace and package stages only")
    elif options.matrix:
        if options.target or options.series:
            parser.error("--matrix and explicit --target/--series are mutually exclusive")
    elif not (options.target and options.series):
        parser.error("Choose --matrix or give both --target and --series")
    if options.arch != "i686" and options.stage != "kernel":
        parser.error("--arch goes with the kernel stage only")
    if options.ccache and (
        not options.images or options.prepare_only or options.stage not in ("all", "kernel")
    ):
        parser.error("--ccache goes with --images and a kernel build (all or the kernel stage)")
    if (
        options.stage in ("all", "userspace")
        and not (options.kernel_only or options.prepare_only)
        and not options.meson
    ):
        parser.error("--meson is required for the complete graphics stack")
    os.umask(0o022)  # The packages keep the modes of the files that this build unpacks.
    try:
        build(options)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
