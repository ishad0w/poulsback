#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Render target package metadata (deb, xbps, apk, gentoo) from packaging/packages.json."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys


PACKAGING_DIR = Path(__file__).resolve().parents[1]
SPEC_PATH = PACKAGING_DIR / "packages.json"
SHLIBS = "${shlibs:Depends}"
UAPI_VIRTUAL = "poulsback-kernel-uapi"


# Opt-in packages that replace a distribution application with a patched build of its
# release (release.lock apps); no metapackage pulls them.
APPS = ("poulsback-labwc", "poulsback-mpv", "poulsback-xfwm4")


def load_spec(path=SPEC_PATH):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def subst(text, **values):
    for key, val in values.items():
        text = text.replace(f"${{{key}}}", str(val))
    return text


def versions(created_at, commit, kernel_base):
    """One release identity rendered in each package manager's version grammar."""
    stamp = datetime.fromisoformat(created_at) if isinstance(created_at, str) else created_at
    day, seconds, short = f"{stamp:%Y%m%d}", int(stamp.timestamp()) % 86400, commit[:7]
    release_id, release = f"{day}-{short}-{seconds:05d}", f"0.{day}.{seconds}"
    return {
        "release_id": release_id,
        "release": release,
        "kernel_release": f"{kernel_base}-poulsback-{release_id}",
        "deb": f"0~utc{day}.{seconds}+g{short}",
        "deb_kernel": f"{kernel_base}-1~utc{day}.{seconds}+g{short}",
        "xbps": f"{release}_1",
        "xbps_kernel": f"{kernel_base}.{day}.{seconds}_1",
        "gentoo": release,
        "apk": release,
        "gentoo_kernel": f"{kernel_base}.{day}.{seconds}",
        # A replacement application keeps its upstream version on Gentoo (APPS): <version>_p<this>.
        "gentoo_app_suffix": gentoo_app_version("", release),
    }


def older_userspace(spec, package_format):
    """The packages this kernel no longer works with, as PACKAGE_FORMAT's (name, version) pairs: every
    version below the one of kernel_uapi_since. A kernel package refuses them. The other direction is
    Void's UAPI_VIRTUAL or an exact kernel dependency; Debian has none, as its older kernels stay
    installed beside the new one."""
    epoch = {"deb": "0~utc"}.get(package_format, "0.") + spec["kernel_uapi_since"]
    if package_format == "gentoo":
        return [("x11-drivers/poulsback-bin", epoch)]
    return [
        (spec["servers"][p["server"]][package_format]["ddx_name"] if "server" in p else name, epoch)
        for name, p in spec["packages"].items()
        if p.get("uses_kernel_uapi")
    ]


def require_own_userspace(spec, created_at):
    """Refuses a build whose own packages lie below kernel_uapi_since: its kernel would refuse them."""
    built = (int(f"{created_at:%Y%m%d}"), int(created_at.timestamp()) % 86400)
    if built < tuple(int(part) for part in spec["kernel_uapi_since"].split(".")):
        raise ValueError(
            f"Built at {created_at.isoformat()}, before kernel_uapi_since "
            f"{spec['kernel_uapi_since']}: the kernel package would refuse its own userspace"
        )


def deb_kernel_breaks(spec):
    """The Breaks field of Debian's kernel image package (targets/debian/package-kernel.sh)."""
    return ", ".join(f"{name} (<< {since})" for name, since in older_userspace(spec, "deb"))


def deb_package(name, description, depends=(), **relations):
    return {
        "name": name,
        "description": description,
        "depends": list(depends),
        **{
            key: list(relations.get(key, ()))
            for key in ("recommends", "conflicts", "replaces", "provides")
        },
    }


def render_deb(spec, *, version, kernel_release, kernel_version):
    servers = spec["servers"]
    pkgs = spec["packages"]
    ctx = {"version": version, "kernel_release": kernel_release, "kernel_version": kernel_version}
    out = {}

    mesa = pkgs["poulsback-mesa"]
    out["poulsback-mesa"] = deb_package(
        "poulsback-mesa", mesa["description"], [SHLIBS, *mesa["depends"]["deb"]]
    )
    # Empty: an upgrade from the November 2026 release, whose poulsback-desktop holds a library
    # override, loses its files and conffile this way, as apt upgrade removes no package.
    desktop = pkgs["poulsback-desktop"]
    out["poulsback-desktop"] = {
        **deb_package("poulsback-desktop", desktop["description"]),
        "obsolete_conffiles": desktop["deb_obsolete_conffiles"],
    }
    out["poulsback-vaapi"] = deb_package(
        "poulsback-vaapi", pkgs["poulsback-vaapi"]["description"], [SHLIBS]
    )
    exclusive = pkgs["poulsback-exclusive"]
    out["poulsback-exclusive"] = {
        **deb_package(
            "poulsback-exclusive",
            exclusive["description"],
            [f"{exclusive['requires']} (= {version})"],
        ),
        "divert": exclusive["deb"]["divert"],
    }

    for key in ("poulsback-ddx-xorg", "poulsback-ddx-xlibre"):
        p = pkgs[key]
        srv = servers[p["server"]]["deb"]
        other = servers[p["conflicts_ddx"]]["deb"]["ddx_name"]
        out[key] = {
            **deb_package(
                srv["ddx_name"],
                p["description"],
                [SHLIBS, *srv["ddx_depends"]],
                conflicts=[*srv["ddx_conflicts"], other],
                replaces=[other],
                provides=[p["virtual"]],
            ),
            "artifact": servers[p["server"]]["ddx_artifact"],
            "module_path": servers[p["server"]]["module_path"],
        }

    common_deps = [subst(d, **ctx) for d in pkgs["poulsback"]["common_components"]["deb"]]
    # The common part pulls one display-server selection: poulsback-xorg by default (apt takes
    # the first alternative), while a poulsback-wayland or poulsback-xlibre install satisfies it.
    modes = ("poulsback-xorg", "poulsback-xlibre", "poulsback-wayland")
    common_deps.append(" | ".join(f"{meta} (= {version})" for meta in modes))
    out["poulsback"] = deb_package("poulsback", pkgs["poulsback"]["description"], common_deps)

    for meta in ("poulsback-xorg", "poulsback-xlibre", "poulsback-wayland"):
        p = pkgs[meta]
        deps = [f"poulsback (= {version})"]
        conflicts = list(p["conflicts"])
        if p["server"] is not None:
            srv = servers[p["server"]]["deb"]
            deps.append(f"{srv['ddx_name']} (= {version})")
            deps.extend(srv["meta_depends"])
            # antiX's XLibre commons provide x11-common and xserver-common with versions that
            # satisfy Xorg's dependencies, so only a conflict brings Debian's packages back.
            conflicts.extend(srv.get("meta_conflicts", ()))
        out[meta] = deb_package(
            meta,
            p["description"],
            deps,
            recommends=servers[p["server"]]["deb"].get("meta_recommends", ())
            if p["server"] is not None
            else (),
            conflicts=conflicts,
            replaces=p["replaces"],
        )
    # Replacement applications: their binary takes the system package's path by a diversion
    # (the system package stays installed for its data and libraries); removal restores it.
    for key in APPS:
        app = pkgs[key]
        out[key] = {
            **deb_package(key, app["description"], [SHLIBS, app["system_package"]]),
            "divert": [f"/{app['binary']}"],
        }
    for key, package in out.items():
        package["long_description"] = pkgs[key]["long_description"]
    return out


def render_xbps_env(spec, *, version, kernel_release, kernel_version):
    servers = spec["servers"]
    pkgs = spec["packages"]
    uapi = spec["kernel_uapi"]
    ctx = {"version": version, "kernel_release": kernel_release, "kernel_version": kernel_version}
    lines = []

    def emit(var, val):
        lines.append(f"{var}={shlex.quote(val)}")

    emit("PB_KERNEL_PROVIDES", f"{UAPI_VIRTUAL}-{uapi}_1")
    emit(
        "PB_KERNEL_CONFLICTS",
        " ".join(f"{name}<{since}" for name, since in older_userspace(spec, "xbps")),
    )
    # Userspace that talks to the kernel refuses kernels providing an older uAPI level.
    emit("PB_UAPI_CONFLICTS", f"{UAPI_VIRTUAL}<{uapi}")
    mesa = pkgs["poulsback-mesa"]
    emit("PB_MESA_DEPS", " ".join(mesa["depends"]["xbps"]))
    # poulsback-desktop of the November 2026 release holds a library override: it goes on upgrade.
    emit("PB_MESA_REPLACES", " ".join(f"{name}>=0" for name in mesa["removes"]))
    exclusive = pkgs["poulsback-exclusive"]
    emit("PB_EXCLUSIVE_DEPS", f"{exclusive['requires']}-{version}")
    emit("PB_EXCLUSIVE_REPLACES", " ".join(exclusive["xbps"]["replaces"]))

    for srv_key, tag in (("xorg", "XORG"), ("xlibre", "XLIBRE")):
        p = pkgs[f"poulsback-ddx-{srv_key}"]
        srv = servers[srv_key]["xbps"]
        other = servers[p["conflicts_ddx"]]["xbps"]["ddx_name"]
        emit(f"PB_DDX_{tag}_NAME", srv["ddx_name"])
        emit(f"PB_DDX_{tag}_PATH", servers[srv_key]["module_path"])
        emit(f"PB_DDX_{tag}_DEPS", " ".join(srv["ddx_depends"]))
        emit(
            f"PB_DDX_{tag}_CONFLICTS",
            " ".join([*srv["ddx_conflicts"], f"{other}>=0", f"{UAPI_VIRTUAL}<{uapi}"]),
        )
        emit(f"PB_DDX_{tag}_REPLACES", f"{other}>=0")
        # The Xorg DDX package is itself named "poulsback-ddx", so the XLibre DDX
        # cannot provide that name; both share a distinct virtual instead.
        emit(f"PB_DDX_{tag}_PROVIDES", f"{p['virtual']}-driver-{version}")

    pb = pkgs["poulsback"]
    mode_virt = pb["mode_virtual"]
    common_deps = [subst(d, **ctx) for d in pb["common_components"]["xbps"]]
    common_deps.append(f"{mode_virt}>=0")
    emit("PB_COMMON_DEPS", " ".join(common_deps))

    for meta, tag in (
        ("poulsback-xorg", "META_XORG"),
        ("poulsback-xlibre", "META_XLIBRE"),
        ("poulsback-wayland", "META_WAYLAND"),
    ):
        p = pkgs[meta]
        deps = [f"poulsback-{version}"]
        # xbps refuses to remove one provider of poulsback-session-mode while another stays
        # installed, so on XBPS the selections replace each other: one command switches.
        others = [
            m for m in ("poulsback-xorg", "poulsback-xlibre", "poulsback-wayland") if m != meta
        ]
        conflicts = [f"{c}>=0" for c in others]
        replaces = [f"{r}>=0" for r in others]
        if p["server"] is not None:
            srv = servers[p["server"]]["xbps"]
            deps.append(f"{srv['ddx_name']}-{version}")
            deps.extend(srv["meta_depends"])
            # The DDXes conflict with and replace each other; a selection naming the other
            # DDX too makes xbps drop the DDX it is installing. Upstream xorg-server does not
            # replace xlibre-xserver (the reverse holds), so the Xorg selection removes the
            # XLibre server and input driver itself. xlibre-void's xlibre-xserver provides
            # xorg-server-25.1.11, hence the Xorg range <22 (21.1 is the ABI 25 series).
            replaces.extend(srv.get("meta_replaces", ()))
        if meta != "poulsback-xorg":  # the default provider depends on poulsback-xorg
            conflicts.append("poulsback-default-mode>=0")
            replaces.append("poulsback-default-mode>=0")
        emit(f"PB_{tag}_DEPS", " ".join(deps))
        emit(f"PB_{tag}_CONFLICTS", " ".join(conflicts))
        emit(f"PB_{tag}_REPLACES", " ".join(replaces))
        emit(f"PB_{tag}_PROVIDES", f"{mode_virt}-{version}")

    # The default provider of poulsback-session-mode: it sorts before poulsback-wayland, so a
    # plain `xbps-install poulsback` lands on poulsback-xorg, while a poulsback-wayland or
    # poulsback-xlibre install provides the selection itself and replaces it.
    emit("PB_META_DEFAULT_DEPS", f"poulsback-xorg-{version}")
    emit("PB_META_DEFAULT_CONFLICTS", "poulsback-xlibre>=0")
    emit("PB_META_DEFAULT_PROVIDES", f"{mode_virt}-{version}")

    return "\n".join(lines) + "\n"


def render_apk_vars(spec, *, version, kernel_release):
    servers = spec["servers"]
    pkgs = spec["packages"]
    ctx = {"version": version, "kernel_release": kernel_release}
    pb = pkgs["poulsback"]
    # The common part needs one selection; the selections provide one versioned name (so apk
    # swaps them in one transaction), poulsback-xorg at the highest priority, the default.
    mode_virt = pb["mode_virtual"]
    common_deps = [subst(d, **ctx) for d in pb["common_components"]["apk"]]
    common_deps.append(mode_virt)

    xorg_srv = servers["xorg"]
    xl_srv = servers["xlibre"]
    ddx_xorg = pkgs["poulsback-ddx-xorg"]
    ddx_xl = pkgs["poulsback-ddx-xlibre"]
    mesa_apk = pkgs["poulsback-mesa"]["apk"]

    return {
        "@VERSION@": version,
        "@RELEASE@": kernel_release,
        "@COMMON_DEPENDS@": " ".join(common_deps),
        "@KERNEL_CONFLICTS@": " ".join(
            f"!{name}<{since}" for name, since in older_userspace(spec, "apk")
        ),
        "@MESA_DEPENDS@": " ".join(pkgs["poulsback-mesa"]["depends"]["apk"]),
        "@MESA_DESCRIPTION@": mesa_apk["description"],
        # Versioned provides make apk swap the system Mesa set for this package.
        "@MESA_PROVIDES@": " ".join(
            [f"{name}=$_mesaver-r0" for name in mesa_apk["replaces_mesa"]] + mesa_apk["provides_so"]
        ),
        "@MESA_REPLACES@": " ".join(mesa_apk["replaces_mesa"]),
        "@VAAPI_DEPENDS@": " ".join(pkgs["poulsback-vaapi"]["depends"]["apk"]),
        "@DDX_XORG_DEPENDS@": " ".join(
            [
                *xorg_srv["apk"]["server_depends"],
                *xorg_srv["apk"]["server_conflicts"],
                f"!{xl_srv['apk']['ddx_name']}",
                *ddx_xorg["extra_depends"]["apk"],
            ]
        ),
        "@DDX_XORG_PATH@": xorg_srv["module_path"],
        "@DDX_XORG_REPLACES@": xl_srv["apk"]["ddx_name"],
        "@DDX_XLIBRE_DEPENDS@": " ".join(
            [
                *(
                    xl_srv["apk"]["server_depends"]
                    if xl_srv["apk"].get("ddx_depends_server", True)
                    else []
                ),
                *xl_srv["apk"]["server_conflicts"],
                f"!{xorg_srv['apk']['ddx_name']}",
                *ddx_xl["extra_depends"]["apk"],
            ]
        ),
        "@DDX_XLIBRE_PATH@": xl_srv["module_path"],
        "@DDX_XLIBRE_REPLACES@": xorg_srv["apk"]["ddx_name"],
        "@DDX_XLIBRE_PROVIDES@": f"{ddx_xl['virtual']}=$pkgver-r$pkgrel",
        "@META_XORG_DEPENDS@": " ".join(
            [
                "poulsback=$pkgver-r$pkgrel",
                f"{xorg_srv['apk']['ddx_name']}=$pkgver-r$pkgrel",
                *xorg_srv["apk"]["server_depends"],
                *xorg_srv["apk"]["server_conflicts"],
                *xorg_srv["apk"]["input_depends"],
                *xorg_srv["apk"]["fallback_depends"],
                f"!{xl_srv['apk']['ddx_name']}",
                "!poulsback-xlibre",
            ]
        ),
        "@META_XORG_PROVIDES@": f"{mode_virt}=$pkgver-r$pkgrel",
        "@META_XORG_PRIO@": str(pkgs["poulsback-xorg"]["provides_mode_priority"]),
        "@META_XLIBRE_DEPENDS@": " ".join(
            [
                "poulsback=$pkgver-r$pkgrel",
                f"{xl_srv['apk']['ddx_name']}=$pkgver-r$pkgrel",
                *xl_srv["apk"]["server_depends"],
                *xl_srv["apk"]["server_conflicts"],
                *xl_srv["apk"]["input_depends"],
                "!poulsback-xorg",
            ]
        ),
        "@META_XLIBRE_PROVIDES@": f"{mode_virt}=$pkgver-r$pkgrel",
        "@META_XLIBRE_PRIO@": str(pkgs["poulsback-xlibre"]["provides_mode_priority"]),
        "@META_WAYLAND_DEPENDS@": "poulsback=$pkgver-r$pkgrel",
        "@META_WAYLAND_PROVIDES@": f"{mode_virt}=$pkgver-r$pkgrel",
        "@META_WAYLAND_PRIO@": str(pkgs["poulsback-wayland"]["provides_mode_priority"]),
    }


def ebuild_body(name):
    """A shared script (files/NAME) as an ebuild function's tab-indented body."""
    return "".join(
        f"\t{line}" if line.strip() else line
        for line in (PACKAGING_DIR / "files" / name)
        .read_text(encoding="utf-8")
        .splitlines(keepends=True)
        if not line.startswith("# SPDX-")
    ).rstrip("\n")


def render_gentoo_vars(spec, *, kernel_release, kernel_version, release_id):
    g = spec["gentoo"]
    xorg = spec["servers"]["xorg"]["gentoo"]
    xlibre = spec["servers"]["xlibre"]["gentoo"]
    rdepend_parts = [
        *g["common_rdepend"],
        f"~sys-kernel/poulsback-kernel-bin-{kernel_version}",
        f"{xorg['use_flag']}? ( {' '.join(xorg['rdepend'])} )",
        f"{xlibre['use_flag']}? ( {' '.join(xlibre['rdepend'])} )",
    ]
    return {
        "@RELEASE@": kernel_release,
        "@RELEASE_ID@": release_id,
        "@KERNEL_BASE@": kernel_release.split("-", 1)[0],
        "@KERNEL_CONFLICTS@": " ".join(
            ["!x11-drivers/poulsback"]  # the November 2026 release's name
            + [f"!<{name}-{since}" for name, since in older_userspace(spec, "gentoo")]
        ),
        "@CPU_CHECK@": ebuild_body("cpu-preinst.sh"),
        "@IUSE@": g["iuse"],
        "@REQUIRED_USE@": g["required_use"],
        "@RDEPEND@": " ".join(rdepend_parts),
        "@XORG_MODULE_PATH@": spec["servers"]["xorg"]["module_path"],
        "@XLIBRE_MODULE_PATH@": spec["servers"]["xlibre"]["module_path"],
        # poulsback-bin's pkg_postinst body: the shared refresh of the initramfs images that
        # predate its dracut module (the Debian and Void packages run it from their own scripts).
        "@INITRAMFS_REFRESH@": ebuild_body("initramfs/refresh.sh"),
        # Its pkg_postrm body: the same images again once the module is unmerged.
        "@INITRAMFS_DROP@": ebuild_body("initramfs/drop.sh"),
    }


def gentoo_app_version(version, stack_version):
    """A replacement application's Gentoo version: its upstream VERSION with the release's
    _p suffix (versions() gentoo_app_suffix), above the distribution's own revisions."""
    _, day, seconds = stack_version.split(".")
    return f"{version}_p{day}{int(seconds):05d}"


# packages.json licenses (SPDX) by their Gentoo license names.
GENTOO_LICENSE = {"GPL-2.0-or-later": "GPL-2+", "GPL-2.0-only": "GPL-2"}


def render_gentoo_app(spec, key, *, version, stack_version, release_id, rdepend=""):
    app = spec["packages"][key]
    atom = app["gentoo_atom"]
    iuse = app["gentoo_iuse"]
    return {
        "PB_APP_ATOM": atom,
        "PB_APP_P": f"{atom.split('/')[1]}-{gentoo_app_version(version, stack_version)}",
        "@DESCRIPTION@": app["description"],
        "@LICENSE@": GENTOO_LICENSE[app["license"]],
        "@RELEASE_ID@": release_id,
        # The distribution's slot: mpv's subslot is its libmpv soname, which this build
        # does not ship, so it keeps slot 0 only.
        "@SLOT@": "0",
        "@IUSE@": iuse,
        "@REQUIRED_USE@": " ".join(flag.lstrip("+") for flag in iuse.split()),
        "@RDEPEND@": rdepend.strip(),
    }


def stage_files(spec, package, root, *, libdir, graphics, driver):
    """Copy a package's declared files from the build output into a staging root.

    Sources under src/ come from the driver tree, the rest from the graphics build
    output; a source ending in "/" copies that directory's files.
    """
    meta = spec["packages"][package]
    root = Path(root)
    for source, destination in meta.get("files", ()):
        origin = Path(driver if source.startswith("src/") else graphics) / source
        target = root / destination.replace("@LIBDIR@", libdir)
        if source.endswith("/"):
            files = [f for f in sorted(origin.iterdir()) if f.is_file()]
            if not files:
                raise FileNotFoundError(f"No files in {origin}")
            target.mkdir(parents=True, exist_ok=True)
            for item in files:
                shutil.copy2(item, target / item.name)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(origin, target)
    for destination, link in meta.get("symlinks", ()):
        target = root / destination.replace("@LIBDIR@", libdir)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.symlink_to(link)


# Packages whose apk depends are listed by hand (APKBUILD.in sets !tracedeps) and the payload
# directory of their ELF files; deb (${shlibs:Depends}) and xbps (void/shlibs.sh) derive theirs.
APK_ELF_PAYLOADS = {"poulsback-mesa": "graphics/mesa", "poulsback-vaapi": "graphics/va"}
# Always installed on Alpine: its C library.
APK_IMPLICIT = ("musl",)


def elf_needed(tree):
    """External NEEDED sonames of the ELF files under TREE, its own SONAMEs excluded (as
    void/shlibs.sh reads them)."""
    own, needed = set(), set()
    for path in sorted(Path(tree).rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        with path.open("rb") as stream:
            if stream.read(4) != b"\x7fELF":
                continue
        dynamic = subprocess.run(
            ["readelf", "-d", str(path)], check=True, capture_output=True, text=True
        ).stdout
        for kind, name in re.findall(r"\((NEEDED|SONAME)\)[^[]*\[([^\]]+)\]", dynamic):
            (needed if kind == "NEEDED" else own).add(name)
    return needed - own


def apk_owner(soname):
    """The installed apk package that owns SONAME in /usr/lib or /lib, or None."""
    for libdir in ("/usr/lib", "/lib"):
        path = Path(libdir) / soname
        if path.exists():
            said = subprocess.run(
                ["apk", "info", "-W", str(path)], check=True, capture_output=True, text=True
            ).stdout
            match = re.search(r" is owned by (\S+)-[^-\s]+-r\d+\s*$", said)
            return match.group(1) if match else None
    return None


def missing_depends(needed, depends, owner, implicit=APK_IMPLICIT):
    """NEEDED sonames whose owning package is not in DEPENDS, as "soname (package)"."""
    named = {re.split(r"[<>=~]", dep, maxsplit=1)[0] for dep in depends if not dep.startswith("!")}
    missing = []
    for soname in sorted(needed):
        package = owner(soname)
        if package not in named and package not in implicit:
            missing.append(f"{soname} ({package or 'no installed package'})")
    return missing


def check_apk_depends(spec, payload, owner=apk_owner):
    """Each hand-listed apk package's missing depends, from its payload's NEEDED entries."""
    report = {}
    for package, directory in APK_ELF_PAYLOADS.items():
        depends = spec["packages"][package]["depends"]["apk"]
        missing = missing_depends(elf_needed(Path(payload) / directory), depends, owner)
        if missing:
            report[package] = missing
    return report


def render_template(template, output, values):
    text = Path(template).read_text(encoding="utf-8")
    for key, value in values.items():
        text = text.replace(key, value)
    Path(output).write_text(text, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_ver = sub.add_parser("versions")
    p_ver.add_argument("--created-at", required=True)
    p_ver.add_argument("--commit", required=True)
    p_ver.add_argument("--kernel-base", required=True)

    p_deb = sub.add_parser("deb-json")
    p_deb.add_argument("--version", required=True)
    p_deb.add_argument("--kernel-release", required=True)
    p_deb.add_argument("--kernel-version", required=True)

    p_xbps = sub.add_parser("xbps-env")
    p_xbps.add_argument("--version", required=True)
    p_xbps.add_argument("--kernel-release", required=True)
    p_xbps.add_argument("--kernel-version", required=True)

    p_apk = sub.add_parser("render-apkbuild")
    p_apk.add_argument("--template", required=True, type=Path)
    p_apk.add_argument("--output", required=True, type=Path)
    p_apk.add_argument("--version", required=True)
    p_apk.add_argument("--kernel-release", required=True)

    p_gen = sub.add_parser("render-ebuild")
    p_gen.add_argument("--template", required=True, type=Path)
    p_gen.add_argument("--output", required=True, type=Path)
    p_gen.add_argument("--kernel-release", required=True)
    p_gen.add_argument("--kernel-version", required=True)
    p_gen.add_argument("--release-id", required=True)

    p_stage = sub.add_parser("stage")
    p_stage.add_argument("package")
    p_stage.add_argument("--root", required=True, type=Path)
    p_stage.add_argument("--libdir", required=True, help="Library directory, without /")
    p_stage.add_argument("--graphics", required=True, type=Path, help="Graphics build output")
    p_stage.add_argument("--driver", required=True, type=Path, help="Driver source tree")

    for name in ("gentoo-app", "render-app-ebuild"):
        p_app = sub.add_parser(name)
        p_app.add_argument("package", choices=APPS)
        p_app.add_argument("--version", required=True, help="Upstream version of the build")
        p_app.add_argument("--stack-version", required=True, help="The release's Gentoo version")
        p_app.add_argument("--release-id", required=True)
        if name == "render-app-ebuild":
            p_app.add_argument("--template", required=True, type=Path)
            p_app.add_argument("--output", required=True, type=Path)
            p_app.add_argument("--rdepend", required=True)

    sub.add_parser("deb-kernel-breaks")
    p_needed = sub.add_parser("check-apk-depends")
    p_needed.add_argument("--payload", required=True, type=Path, help="APKBUILD payload directory")

    args = parser.parse_args()
    spec = load_spec()

    if args.cmd == "versions":
        print(json.dumps(versions(args.created_at, args.commit, args.kernel_base), indent=2))
    elif args.cmd == "deb-json":
        rendered = render_deb(
            spec,
            version=args.version,
            kernel_release=args.kernel_release,
            kernel_version=args.kernel_version,
        )
        print(json.dumps(rendered, indent=2))
    elif args.cmd == "deb-kernel-breaks":
        print(deb_kernel_breaks(spec))
    elif args.cmd == "xbps-env":
        rendered = render_xbps_env(
            spec,
            version=args.version,
            kernel_release=args.kernel_release,
            kernel_version=args.kernel_version,
        )
        print(rendered, end="")
    elif args.cmd == "render-apkbuild":
        values = render_apk_vars(spec, version=args.version, kernel_release=args.kernel_release)
        render_template(args.template, args.output, values)
    elif args.cmd == "stage":
        stage_files(
            spec,
            args.package,
            args.root,
            libdir=args.libdir,
            graphics=args.graphics,
            driver=args.driver,
        )
    elif args.cmd == "render-ebuild":
        values = render_gentoo_vars(
            spec,
            kernel_release=args.kernel_release,
            kernel_version=args.kernel_version,
            release_id=args.release_id,
        )
        render_template(args.template, args.output, values)
    elif args.cmd in ("gentoo-app", "render-app-ebuild"):
        values = render_gentoo_app(
            spec,
            args.package,
            version=args.version,
            stack_version=args.stack_version,
            release_id=args.release_id,
            rdepend=getattr(args, "rdepend", ""),
        )
        if args.cmd == "gentoo-app":
            for var in ("PB_APP_ATOM", "PB_APP_P"):
                print(f"{var}={shlex.quote(values[var])}")
        else:
            render_template(args.template, args.output, values)
    elif args.cmd == "check-apk-depends":
        report = check_apk_depends(spec, args.payload)
        for package, missing in report.items():
            print(f"{package}: apk depends lack {', '.join(missing)}", file=sys.stderr)
        if report:
            sys.exit(1)


if __name__ == "__main__":
    main()
