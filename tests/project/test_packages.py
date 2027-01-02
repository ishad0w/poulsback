# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Verify the shared package description and per-server DDX invariants."""

import base64
from datetime import datetime, timedelta, timezone
import gzip
import hashlib
import importlib.util
import io
import json
import lzma
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import unittest.mock


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/project"))
from script_root import ScriptRoot  # noqa: E402


def commands(text):
    """The command lines of a recipe: comment lines dropped, backslash continuations joined,
    indentation removed. A test compares whole lines, so a line commented out is missing."""
    code = "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))
    return [line.strip() for line in re.sub(r"\s*\\\n\s*", " ", code).splitlines()]


def load_renderer():
    path = ROOT / "packaging/tools/render-packages.py"
    spec = importlib.util.spec_from_file_location("poulsback_render_packages", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestPackages(unittest.TestCase):
    def setUp(self):
        self.renderer = load_renderer()
        self.spec = self.renderer.load_spec()

    def test_versions_share_one_release_identity(self):
        v = self.renderer.versions("2026-11-29T10:00:05+00:00", "1234567abcdef", "6.1.193")
        self.assertEqual(v["release_id"], "20261129-1234567-36005")
        self.assertEqual({v[key] for key in ("release", "gentoo", "apk")}, {"0.20261129.36005"})
        self.assertEqual(v["kernel_release"], "6.1.193-poulsback-20261129-1234567-36005")
        self.assertEqual(v["deb"], "0~utc20261129.36005+g1234567")
        self.assertEqual(v["deb_kernel"], "6.1.193-1~utc20261129.36005+g1234567")
        self.assertEqual(v["xbps"], "0.20261129.36005_1")
        self.assertEqual(v["xbps_kernel"], "6.1.193.20261129.36005_1")
        self.assertEqual(v["gentoo_kernel"], "6.1.193.20261129.36005")

    def test_deb_invariants(self):
        version = "0~utc20261129.0+g1234567"
        pkgs = self.renderer.render_deb(
            self.spec,
            version=version,
            kernel_release="6.1.193-poulsback",
            kernel_version="6.1.193-1",
        )
        xorg_ddx = pkgs["poulsback-ddx-xorg"]
        xl_ddx = pkgs["poulsback-ddx-xlibre"]
        # X keeps a screen when the Poulsback driver does not bind: VESA, recommended.
        self.assertEqual(pkgs["poulsback-xorg"]["recommends"], ["xserver-xorg-video-vesa"])
        self.assertEqual(pkgs["poulsback-xlibre"]["recommends"], [])
        self.assertEqual(xorg_ddx["name"], "xserver-xorg-video-poulsback")
        self.assertEqual(xl_ddx["name"], "xserver-xlibre-video-poulsback")
        # Native X ABI virtuals; the Xorg DDX also refuses XLibre servers that claim ABI 25.
        self.assertIn("xorg-video-abi-25", xorg_ddx["depends"])
        self.assertIn("xserver-xlibre-core", xorg_ddx["conflicts"])
        self.assertIn("xorg-video-abi-28", xl_ddx["depends"])
        self.assertIn("xserver-xlibre-video-poulsback", xorg_ddx["conflicts"])
        self.assertIn("xserver-xorg-video-poulsback", xl_ddx["conflicts"])
        # An upgrade leaves older kernels installed: no package refuses them.
        for key in (
            "poulsback-mesa",
            "poulsback-vaapi",
            "poulsback-ddx-xorg",
            "poulsback-ddx-xlibre",
        ):
            self.assertIn("${shlibs:Depends}", pkgs[key]["depends"])
            self.assertNotIn("poulsback-kernel-uapi", json.dumps(pkgs[key]))
        common = " ".join(pkgs["poulsback"]["depends"])
        self.assertNotIn("poulsback-boot", common)
        self.assertEqual(pkgs["poulsback-wayland"]["depends"], [f"poulsback (= {version})"])
        self.assertEqual(pkgs["poulsback-wayland"]["conflicts"], [])
        self.assertIn("xserver-xlibre-core (>= 25.2)", pkgs["poulsback-xlibre"]["depends"])
        self.assertIn("xserver-xlibre-input-libinput", pkgs["poulsback-xlibre"]["depends"])
        self.assertIn("poulsback-xlibre", pkgs["poulsback-xorg"]["conflicts"])
        self.assertIn("poulsback-xorg", pkgs["poulsback-xlibre"]["conflicts"])
        # Switching back to Xorg restores Debian's x11-common and xserver-common: antiX's
        # XLibre commons provide both names at versions Xorg accepts, so only a conflict
        # removes them. The XLibre selection keeps them.
        for common in ("xlibre-x11-common", "xserver-xlibre-common"):
            self.assertIn(common, pkgs["poulsback-xorg"]["conflicts"])
            self.assertNotIn(common, pkgs["poulsback-xlibre"]["conflicts"])
            self.assertNotIn(common, pkgs["poulsback-wayland"]["conflicts"])
        # The pinned XLibre server outranks antiX's 2:25.2.2-1.0antix1, whose commons replace
        # x11-common and leave an XLibre-only xorg.conf.d conffile behind.
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        server = lock["xlibre"]["debian_versions"]["server"]
        self.assertTrue(server.startswith("2:") and server > "2:25.2.2", server)
        # poulsback's apt preferences pin exactly the XLibre packages built here to this
        # repository's Release Origin, below 1000 so that nothing is downgraded.
        debian = ROOT / "packaging/targets/debian"
        built = re.findall(r"^Package: (\S+)$", (debian / "build-xlibre.sh").read_text(), re.M)
        origin = re.search(r"Release::Origin=(\S+?)\"", (debian / "index.sh").read_text())[1]
        fields = {}
        for line in (debian / "apt-preferences").read_text().splitlines():
            if line.startswith("#"):
                continue
            key, value = line.split(": ", 1)
            fields[key] = value
        self.assertEqual(sorted(fields["Package"].split()), sorted(built))
        self.assertEqual(fields["Pin"], f"release o={origin}")
        self.assertEqual(fields["Pin-Priority"], "990")
        # The staged poulsback package ships the pin and its lintian override.
        spec = importlib.util.spec_from_file_location(
            "poulsback_package_stack_common", debian / "package-stack.py"
        )
        stack = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(stack)
        staged = []
        desktop = {}
        build = stack.debpkg.build
        stack.debpkg.build = lambda root, *_, **__: staged.append(
            (
                (root / "etc/apt/preferences.d/poulsback").read_text(),
                (root / "usr/share/lintian/overrides/poulsback").read_text(),
            )
        )
        try:
            with tempfile.TemporaryDirectory() as work:
                stack.package_common(Path(work), pkgs["poulsback"], version)
                stack.debpkg.build = lambda root, *_, **__: desktop.update(
                    (str(path.relative_to(root)), path.read_text())
                    for path in root.rglob("*")
                    if path.is_file()
                )
                stack.package_desktop(Path(work), pkgs["poulsback-desktop"], version)
        finally:
            stack.debpkg.build = build
        self.assertEqual(len(staged), 1)
        prefs_text, override_text = staged[0]
        self.assertEqual(prefs_text, (debian / "apt-preferences").read_text())
        self.assertEqual(
            override_text,
            "poulsback: package-installs-apt-preferences [etc/apt/preferences.d/poulsback]\n",
        )
        # The November 2026 release's poulsback-desktop becomes empty on upgrade: each maintainer
        # script drops its library override, and nothing pulls the package.
        scripts = {f"DEBIAN/{name}" for name in ("preinst", "postinst", "postrm")}
        override = "usr/share/lintian/overrides/poulsback-desktop"
        self.assertEqual(set(desktop), {"DEBIAN/control", override, *scripts})
        for name in scripts:
            self.assertIn(
                "dpkg-maintscript-helper rm_conffile "
                f'/etc/ld.so.conf.d/00-poulsback-desktop.conf {version} -- "$@"\n',
                desktop[name],
            )
        self.assertIn("Section: oldlibs\n", desktop["DEBIAN/control"])
        for key, pkg in pkgs.items():
            self.assertNotIn("poulsback-desktop", " ".join(pkg["depends"]), key)
        self.assertEqual(pkgs["poulsback-desktop"]["depends"], [])
        # glvnd vendor layout: system libglvnd and libgbm.
        self.assertIn("libgbm1 (>= 22.3)", pkgs["poulsback-mesa"]["depends"])
        # -Dlegacy-wayland links libEGL_poulsback and poulsback_gbm to libwayland-server.
        self.assertIn("libwayland-server0", pkgs["poulsback-mesa"]["depends"])
        # The common part pulls one selection, poulsback-xorg by default (apt's first choice).
        version_pin = f"(= {version})"
        self.assertIn(
            f"poulsback-xorg {version_pin} | poulsback-xlibre {version_pin} | "
            f"poulsback-wayland {version_pin}",
            pkgs["poulsback"]["depends"],
        )
        exclusive = pkgs["poulsback-exclusive"]
        self.assertEqual(exclusive["depends"], [f"poulsback-mesa (= {version})"])
        self.assertEqual(exclusive["divert"], ["/usr/share/glvnd/egl_vendor.d/50_mesa.json"])
        # Opt-in only: no metapackage pulls the exclusive package.
        for meta in ("poulsback", "poulsback-xorg", "poulsback-xlibre", "poulsback-wayland"):
            self.assertNotIn("poulsback-exclusive", " ".join(pkgs[meta]["depends"]))
        # Debian extended descriptions (leading space in DEBIAN/control) stay within 80 columns.
        for key, pkg in pkgs.items():
            for lineno, line in enumerate(pkg["long_description"].splitlines(), 1):
                self.assertLessEqual(
                    len(line),
                    78,
                    f"{key} long_description line {lineno} exceeds 78 chars ({len(line)}): {line!r}",
                )

    def test_debian_synopses_fit(self):
        """Lintian warns of a synopsis over 80 characters, and a package set with a warning fails."""
        synopses = [p["description"] for p in self.spec["packages"].values()]
        for script in sorted((ROOT / "packaging/targets/debian").glob("*.sh")):
            for line in re.findall(r"^Description: (.+)$", script.read_text(), re.M):
                release = "6.12.123-poulsback-20270101-0123456-1234567"
                synopses.append(line.replace("$release", release))
        self.assertGreater(len(synopses), len(self.spec["packages"]) + 3)
        self.assertEqual([s for s in synopses if len(s) > 80], [])

    def test_va_alias_follows_the_dri2_driver_name(self):
        # libva < 2.20 loads <DRI2 driver name>_drv_video.so; the DDX names "poulsback_glx".
        self.assertIn(
            '.driverName = "poulsback_glx"', (ROOT / "src/xorg/poulsback_dri2.c").read_text()
        )
        links = self.spec["packages"]["poulsback-vaapi"]["symlinks"]
        self.assertEqual(
            links, [["@LIBDIR@/dri/poulsback_glx_drv_video.so", "poulsback_drv_video.so"]]
        )

    def test_xbps_abi_virtuals_and_uapi(self):
        xbps = self.renderer.render_xbps_env(
            self.spec,
            version="0.20261129.0_1",
            kernel_release="6.1.193-poulsback",
            kernel_version="6.1.193.20261129.0_1",
        )
        # The real server first: xlibre-void's xlibre-xserver also provides the ABI 25 virtual.
        self.assertIn("PB_DDX_XORG_DEPS='xorg-server>=21.1<22 xserver-abi-video-25_1'", xbps)
        self.assertIn("xlibre-xserver>=0", xbps)
        self.assertIn("xlibre-xf86-input-libinput>=0", xbps)
        self.assertIn("linux-poulsback-6.1.193.20261129.0_1 ", xbps)
        self.assertNotIn("poulsback-boot", xbps)
        # The November 2026 release's library override package goes on upgrade.
        self.assertIn("PB_MESA_REPLACES='poulsback-desktop>=0'", xbps)
        self.assertNotIn("poulsback-desktop-", xbps)
        self.assertIn(
            "PB_META_WAYLAND_REPLACES='poulsback-xorg>=0 poulsback-xlibre>=0 "
            "poulsback-default-mode>=0'",
            xbps,
        )
        self.assertIn(
            "PB_META_XORG_REPLACES='poulsback-xlibre>=0 poulsback-wayland>=0 "
            "xlibre-xserver>=0 xlibre-xf86-input-libinput>=0'",
            xbps,
        )
        self.assertIn("poulsback-session-mode>=0", xbps.split("PB_COMMON_DEPS=")[1].splitlines()[0])
        self.assertIn("PB_META_DEFAULT_DEPS=poulsback-xorg-0.20261129.0_1", xbps)
        self.assertIn("PB_EXCLUSIVE_REPLACES='mesa>=0 mesa-dri>=0 mesa-libgallium>=0'", xbps)
        self.assertNotIn("poulsback-exclusive", xbps.split("PB_COMMON_DEPS=")[1].splitlines()[0])
        self.assertIn(
            f"PB_KERNEL_PROVIDES=poulsback-kernel-uapi-{self.spec['kernel_uapi']}_1", xbps
        )

    def test_kernel_refuses_older_userspace(self):
        """Each target's kernel package refuses every older package that uses the kernel uAPI, and
        none of the releases since `kernel_uapi_since`."""
        since = self.spec["kernel_uapi_since"]
        users = [n for n, p in self.spec["packages"].items() if p.get("uses_kernel_uapi")]
        self.assertEqual(
            users,
            ["poulsback-mesa", "poulsback-vaapi", "poulsback-ddx-xorg", "poulsback-ddx-xlibre"],
        )
        breaks = self.renderer.deb_kernel_breaks(self.spec)
        self.assertEqual(
            [part.split(" ", 1)[0] for part in breaks.split(", ")],
            ["poulsback-mesa", "poulsback-vaapi", "xserver-xorg-video-poulsback",
             "xserver-xlibre-video-poulsback"],
        )  # fmt: skip
        bound = re.fullmatch(r"poulsback-mesa \(<< (\S+)\)", breaks.split(", ")[0])[1]
        day, seconds = since.split(".")
        first = datetime.strptime(day, "%Y%m%d").replace(tzinfo=timezone.utc) + timedelta(
            seconds=int(seconds)
        )
        # the last release whose Mesa maps shader code, the bound, and a build later that day
        beta = datetime(2026, 12, 22, 0, 30, 32, tzinfo=timezone.utc)
        own = datetime(2026, 12, 22, 22, 26, 19, tzinfo=timezone.utc)
        for stamp, older in (
            (beta, True),
            (first - timedelta(seconds=1), True),
            (first, False),
            (own, False),
        ):
            version = self.renderer.versions(stamp.isoformat(), "0" * 40, "6.1.193")
            if older:
                with self.assertRaisesRegex(ValueError, "refuse its own userspace"):
                    self.renderer.require_own_userspace(self.spec, stamp)
            else:
                self.renderer.require_own_userspace(self.spec, stamp)
            if shutil.which("dpkg"):
                self.assertEqual(
                    subprocess.run(["dpkg", "--compare-versions", version["deb"], "lt", bound])
                    .returncode == 0,
                    older,
                )  # fmt: skip
            for name in ("xbps", "apk", "gentoo"):
                built = [int(part) for part in version[name].split("_")[0].split(".")]
                self.assertEqual(built < [0, int(day), int(seconds)], older)
        xbps = self.renderer.render_xbps_env(
            self.spec, version="0.1_1", kernel_release="r", kernel_version="1_1"
        )
        self.assertIn(
            f"PB_KERNEL_CONFLICTS='poulsback-mesa<0.{since} poulsback-vaapi<0.{since} "
            f"poulsback-ddx<0.{since} poulsback-ddx-xlibre<0.{since}'",
            xbps,
        )
        apk = self.renderer.render_apk_vars(self.spec, version="0.1", kernel_release="r")
        self.assertEqual(
            apk["@KERNEL_CONFLICTS@"].split(),
            [f"!{name}<0.{since}" for name in
             ("poulsback-mesa", "poulsback-vaapi", "poulsback-ddx", "poulsback-ddx-xlibre")],
        )  # fmt: skip
        gentoo = self.renderer.render_gentoo_vars(
            self.spec, kernel_release="6.1.193-r", kernel_version="1", release_id="i"
        )
        self.assertEqual(
            gentoo["@KERNEL_CONFLICTS@"],
            f"!x11-drivers/poulsback !<x11-drivers/poulsback-bin-0.{since}",
        )
        targets = ROOT / "packaging/targets"
        for template in ("alpine/APKBUILD.in", "gentoo/poulsback-kernel-bin.ebuild.in"):
            self.assertEqual((targets / template).read_text().count("@KERNEL_CONFLICTS@"), 1)

    def test_apk_rendering_kept(self):
        apk = self.renderer.render_apk_vars(
            self.spec, version="0.20261129.0", kernel_release="6.1.193-poulsback"
        )
        self.assertIn("!xlibre-xserver", apk["@DDX_XORG_DEPENDS@"])
        self.assertIn("xlibre-xserver>=25.0", apk["@META_XLIBRE_DEPENDS@"])
        self.assertIn("xf86-video-vesa", apk["@META_XORG_DEPENDS@"].split())
        self.assertNotIn("xf86-video-vesa", apk["@META_XLIBRE_DEPENDS@"].split())
        # The kernel pulls poulsback-boot unversioned: no exact pin a kept older kernel defeats.
        self.assertNotIn("poulsback-boot", apk["@COMMON_DEPENDS@"])
        # The common stack needs one selection; each provides it, and Xorg is the default.
        self.assertIn("poulsback-session-mode", apk["@COMMON_DEPENDS@"].split())
        for name in ("XORG", "XLIBRE", "WAYLAND"):
            self.assertEqual(
                apk[f"@META_{name}_PROVIDES@"], "poulsback-session-mode=$pkgver-r$pkgrel"
            )
        priorities = {name: int(apk[f"@META_{name}_PRIO@"]) for name in ("XLIBRE", "WAYLAND")}
        self.assertGreater(int(apk["@META_XORG_PRIO@"]), max(priorities.values()))
        template = (ROOT / "packaging/targets/alpine/APKBUILD.in").read_text()
        self.assertIn('depends="poulsback-boot mkinitfs kmod @KERNEL_CONFLICTS@"', template)
        # !tracedeps: the libwayland-server link of -Dlegacy-wayland needs its package named.
        self.assertIn("wayland-libs-server", apk["@MESA_DEPENDS@"].split())
        # Alpine has no libglvnd: poulsback-mesa takes the place of the system Mesa set.
        provides = apk["@MESA_PROVIDES@"].split()
        for name in ("mesa", "mesa-dri-gallium", "mesa-egl", "mesa-gbm", "mesa-gl", "mesa-gles"):
            self.assertIn(f"{name}=$_mesaver-r0", provides)
            self.assertIn(name, apk["@MESA_REPLACES@"].split())
        for soname in (
            "libEGL.so.1",
            "libGL.so.1",
            "libGLESv1_CM.so.1",
            "libGLESv2.so.2",
            "libgbm.so.1",
        ):
            self.assertTrue(any(item.startswith(f"so:{soname}=") for item in provides), soname)

    def test_apk_depends_cover_the_needed_libraries(self):
        # !tracedeps: the apk depends are listed by hand, so the Alpine build checks them against
        # its payload's NEEDED entries (check-apk-depends). The external NEEDED of the
        # build (readelf -d; musl's libc for glibc's) and their Alpine 3.25 owners (apk info -W):
        xcb = ("", "-dri3", "-glx", "-present", "-randr", "-shm", "-sync", "-xfixes")
        owners = {f"libxcb{x}.so.{1 if x in ('', '-sync') else 0}": "libxcb" for x in xcb}
        owners.update(
            {
                "libc.musl-x86.so.1": "musl",
                "libdrm.so.2": "libdrm",
                "libexpat.so.1": "libexpat",
                "libgcc_s.so.1": "libgcc",
                "libstdc++.so.6": "libstdc++",
                "libunwind.so.8": "libunwind",
                "libwayland-client.so.0": "wayland-libs-client",
                "libwayland-server.so.0": "wayland-libs-server",
                "libX11.so.6": "libx11",
                "libX11-xcb.so.1": "libx11",
                "libXext.so.6": "libxext",
                "libXxf86vm.so.1": "libxxf86vm",
                "libxshmfence.so.1": "libxshmfence",
                "libz.so.1": "zlib",
                "libzstd.so.1": "zstd-libs",
            }
        )
        needed = {
            "poulsback-mesa": set(owners),
            "poulsback-vaapi": {
                "libc.musl-x86.so.1",
                "libdrm.so.2",
                "libX11-xcb.so.1",
                "libxcb.so.1",
                "libxcb-dri3.so.0",
                "libxcb-present.so.0",
                "libxcb-xfixes.so.0",
            },
        }
        payloads = {f"/payload/{d}": p for p, d in self.renderer.APK_ELF_PAYLOADS.items()}
        original = self.renderer.elf_needed
        self.renderer.elf_needed = lambda tree: needed[payloads[str(tree)]]

        def check(spec):
            return self.renderer.check_apk_depends(spec, "/payload", owners.get)

        try:
            self.assertEqual(check(self.spec), {})
            # The wayland-server link without its package; an unknown soname
            spec = json.loads(json.dumps(self.spec))
            spec["packages"]["poulsback-mesa"]["depends"]["apk"].remove("wayland-libs-server")
            needed["poulsback-vaapi"].add("libfoo.so.1")
            self.assertEqual(
                check(spec),
                {
                    "poulsback-mesa": ["libwayland-server.so.0 (wayland-libs-server)"],
                    "poulsback-vaapi": ["libfoo.so.1 (no installed package)"],
                },
            )
        finally:
            self.renderer.elf_needed = original

    def test_gentoo_slot_operators(self):
        g = self.renderer.render_gentoo_vars(
            self.spec,
            kernel_release="6.1.193-poulsback",
            kernel_version="6.1.193.20261129.0",
            release_id="20261129-1234567-00000",
        )
        self.assertEqual(g["@IUSE@"], "+xorg xlibre")
        self.assertIn("xorg? ( x11-base/xorg-server:=[-minimal] )", g["@RDEPEND@"])
        self.assertIn("xlibre? ( x11-base/xlibre-server:=", g["@RDEPEND@"])
        self.assertIn("~sys-kernel/poulsback-kernel-bin-6.1.193.20261129.0", g["@RDEPEND@"])
        for hard in ("sys-boot/grub", "sys-kernel/dracut", "sys-apps/openrc"):
            self.assertNotIn(hard, g["@RDEPEND@"])
        # The all-in-one package of the November 2026 release holds a library override: blocked.
        ebuild = (ROOT / "packaging/targets/gentoo/poulsback-bin.ebuild.in").read_text()
        self.assertIn('\nRDEPEND="@RDEPEND@ !x11-drivers/poulsback"\n', ebuild)

    def test_no_server_ifdefs_outside_compat(self):
        self.assertIn(
            '#include "server/compat.h"',
            (ROOT / "src/xorg/poulsback_drv.h").read_text(encoding="utf-8"),
        )
        pat = re.compile(
            r"^\s*#\s*(if|ifdef|ifndef|elif)\b.*(XLIBRE|ABI_VIDEODRV|XORG_VERSION)", re.I
        )
        for path in sorted((ROOT / "src/xorg").glob("*.[ch]")):
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                self.assertIsNone(
                    pat.search(line),
                    f"Server #ifdef found outside src/xorg/server/: {path.name}:{lineno}: {line}",
                )


@unittest.skipUnless(shutil.which("dpkg-deb"), "dpkg-deb is not installed")
class TestNoShippedSource(unittest.TestCase):
    def setUp(self):
        path = ROOT / "packaging/tests/check-candidate.py"
        spec = importlib.util.spec_from_file_location("poulsback_check_candidate", path)
        self.check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.check)

    def scan(self, files):
        with tempfile.TemporaryDirectory() as work:
            work = Path(work)
            root = work / "pkg"
            for name in files:
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("x\n")
            (root / "DEBIAN").mkdir()
            (root / "DEBIAN/control").write_text(
                "Package: t\nVersion: 1\nArchitecture: all\nMaintainer: t <t@t>\nDescription: t\n"
            )
            deb = work / "t.deb"
            subprocess.run(["dpkg-deb", "-b", "-Zgzip", root, deb], check=True, capture_output=True)
            (work / "scan").mkdir()
            return self.check.check_no_source("deb", work, {deb: {}}, "6.1-x", None, work / "scan")

    def test_binaries_pass(self):
        self.assertGreater(self.scan(["usr/lib/xorg/modules/drivers/poulsback_drv.so"]), 0)
        self.scan(["usr/include/xorg/xf86.h"])  # the XLibre server SDK

    def test_source_patches_archives_and_dkms_fail(self):
        for name in (
            "usr/share/poulsback/poulsback_drv.c",
            "usr/share/doc/poulsback/gma500.patch",
            "usr/share/poulsback/packaging.tar.xz",
            "usr/src/poulsback-1/dkms.conf",
        ):
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.scan([name])

    def test_the_headers_objtool_is_a_built_program(self):
        self.assertTrue(self.check.GENERATED.match("tools/objtool/objtool"))
        self.assertFalse(self.check.GENERATED.match("tools/objtool/check.c"))


class TestAptCandidate(unittest.TestCase):
    """check-candidate.py and package-check.py on the architecture of the target."""

    PLATFORMS = {"i386": "linux/386", "amd64": "linux/amd64"}

    @staticmethod
    def load(name):
        spec = importlib.util.spec_from_file_location("poulsback_apt_check", ROOT / name)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def test_the_signed_index_is_the_architectures(self):
        check = self.load("packaging/tests/check-candidate.py")
        for arch in self.PLATFORMS:
            with self.subTest(arch), tempfile.TemporaryDirectory() as work:
                candidate = Path(work)
                deb = candidate / "pool/main/t.deb"
                deb.parent.mkdir(parents=True)
                deb.write_bytes(b"deb")
                name = f"main/binary-{arch}/Packages"
                index = candidate / "dists/bookworm" / name
                index.parent.mkdir(parents=True)
                index.write_text(
                    f"Package: t\nFilename: pool/main/t.deb\nSHA256: {check.digest(deb)}\n"
                )
                (candidate / "dists/bookworm/InRelease").write_text(
                    f"SHA256:\n {check.digest(index)} {index.stat().st_size} {name}\n"
                )
                with unittest.mock.patch.object(check.subprocess, "run"):  # gpgv
                    found = check.deb_packages(candidate, "bookworm", arch, "key")
                    self.assertEqual([deb], list(found))
                    index.write_text(index.read_text() + "\n")
                    with self.assertRaisesRegex(ValueError, "differs from the signed Release"):
                        check.deb_packages(candidate, "bookworm", arch, "key")

    def test_the_containers_have_the_platform_of_the_target(self):
        check = self.load("packaging/tests/package-check.py")
        for arch, platform in self.PLATFORMS.items():
            with self.subTest(arch), tempfile.TemporaryDirectory() as work:
                cell = Path(work, "cell")
                cell.mkdir()
                (cell / "manifest.json").write_text(
                    json.dumps({"target": f"debian-12-{arch}", "kernel_release": "6.1-x"})
                )
                output = str(Path(work, "out"))

                def docker(command, **_):  # every file is there, no module is unsigned
                    found = "" if "Module signature" in command[-1] else "found"
                    return subprocess.CompletedProcess(command, 0, found, "")

                arguments = ["", str(cell), output, "--test-image", "t", "--relations"]
                with (
                    unittest.mock.patch.object(check.subprocess, "run", side_effect=docker) as run,
                    unittest.mock.patch.object(check.sys, "argv", arguments),
                    unittest.mock.patch("builtins.print"),
                    self.assertRaises(SystemExit) as ended,
                ):
                    check.main()
                self.assertEqual(ended.exception.code, 0)
                started = [c.args[0] for c in run.call_args_list if c.args[0][1:2] == ["run"]]
                # The install and the two cases of the relations.
                self.assertEqual(
                    [command[command.index("--platform") + 1] for command in started],
                    [platform] * 3,
                )


class TestPackageOwners(unittest.TestCase):
    """check_owners on one synthetic archive of each format."""

    def setUp(self):
        path = ROOT / "packaging/tests/check-candidate.py"
        spec = importlib.util.spec_from_file_location("poulsback_check_candidate", path)
        self.check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.check)

    def package(self, form, work, tar):
        if form == "gentoo":
            path = work / "distfiles/1/t.tar.xz"
            path.parent.mkdir(parents=True)
            path.write_bytes(lzma.compress(tar))
        elif form == "apk":
            path = work / "t.apk"
            path.write_bytes(
                gzip.compress(b"signature") + gzip.compress(b"control") + gzip.compress(tar)
            )
        elif form == "xbps":
            path = work / "t.xbps"
            packed = subprocess.run(["zstd", "-cq"], input=tar, capture_output=True, check=True)
            path.write_bytes(packed.stdout)
        else:
            path = work / "t.deb"
            (work / "debian-binary").write_text("2.0\n")
            (work / "control.tar.gz").write_bytes(gzip.compress(b""))
            (work / "data.tar.gz").write_bytes(gzip.compress(tar))
            names = ["debian-binary", "control.tar.gz", "data.tar.gz"]
            subprocess.run(["ar", "rc", path, *names], cwd=work, check=True, capture_output=True)
        return path

    def run_check(self, form, name="usr/lib/x.so", **changes):
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w") as tar:
            for entry, kind, mode in (
                ("usr", tarfile.DIRTYPE, 0o755),
                ("usr/lib/link.so", tarfile.SYMTYPE, 0o777),
                (name, changes.pop("type", tarfile.REGTYPE), 0o644),
            ):
                info = tarfile.TarInfo(entry)
                info.type, info.mode = kind, mode
                if entry == name:
                    for field, value in changes.items():
                        setattr(info, field, value)
                tar.addfile(info)
        with tempfile.TemporaryDirectory() as work:
            package = self.package(form, Path(work), buffer.getvalue())
            return self.check.check_owners(form, Path(work), {package: {}})

    def test_every_format(self):
        tools = {"deb": ("dpkg-deb", "ar"), "xbps": ("zstd",), "apk": (), "gentoo": ()}
        for form, needed in tools.items():
            if not all(map(shutil.which, needed)):
                continue
            with self.subTest(form=form):
                self.assertEqual(self.run_check(form), 3)
                with self.assertRaisesRegex(ValueError, "usr/lib/x.so: owner 1000:0"):
                    self.run_check(form, uid=1000)

    def test_groups_directories_links_and_modes(self):
        for changes, message in (
            ({"gid": 1000}, "owner 0:1000"),
            ({"type": tarfile.DIRTYPE, "uid": 1000, "mode": 0o755}, "owner 1000:0"),
            ({"type": tarfile.SYMTYPE, "uid": 1000}, "owner 1000:0"),
            ({"mode": 0o664}, "mode 664"),
            ({"mode": 0o646}, "mode 646"),
            ({"mode": 0o4755}, "setuid or setgid"),
        ):
            with self.subTest(changes=changes), self.assertRaisesRegex(ValueError, message):
                self.run_check("apk", **changes)
        self.assertEqual(self.run_check("apk", "usr/libexec/Xorg.wrap", mode=0o4755), 3)


@unittest.skipUnless(shutil.which("openssl"), "openssl is not installed")
class TestApkCandidate(unittest.TestCase):
    """apk_packages: the signed APKINDEX -> control checksum -> .apk chain, on a synthetic repository."""

    KEY = "test-6b1e3124.rsa.pub"

    def setUp(self):
        path = ROOT / "packaging/tests/check-candidate.py"
        spec = importlib.util.spec_from_file_location("poulsback_check_candidate", path)
        self.check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.check)
        self.work = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.work)
        for name in ("private.pem", "stranger.pem"):
            subprocess.run(
                ["openssl", "genrsa", "-out", self.work / name, "2048"],
                check=True,
                capture_output=True,
            )
        self.key = self.work / self.KEY
        subprocess.run(
            ["openssl", "rsa", "-in", self.work / "private.pem", "-pubout", "-out", self.key],
            check=True,
            capture_output=True,
        )
        self.repo = self.work / "alpine/x86"
        self.repo.mkdir(parents=True)

    def gz_tar(self, members):
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w") as tar:
            for name, data in members.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        # A tar stream ends in zero blocks that apk omits from non-final streams; gzip as is.
        return gzip.compress(buffer.getvalue(), mtime=0)

    def sign(self, stream, key=None, private="private.pem"):
        """STREAM's signature stream: made with PRIVATE, filed under the public key's name KEY."""
        done = subprocess.run(
            ["openssl", "dgst", "-sha1", "-sign", self.work / private],
            input=stream,
            capture_output=True,
            check=True,
        )
        return self.gz_tar({f".SIGN.RSA.{key or self.KEY}": done.stdout})

    def package(self, name, version="1-r0", pkgname=None, **signature):
        info = f"pkgname = {pkgname or name}\npkgver = {version}\narch = x86\n".encode()
        control = self.gz_tar({".PKGINFO": info})
        data = self.gz_tar({"usr/lib/x.so": b"x"})
        (self.repo / f"{name}-{version}.apk").write_bytes(
            self.sign(control, **signature) + control + data
        )
        checksum = base64.b64encode(hashlib.sha1(control).digest()).decode()
        return f"C:Q1{checksum}\nP:{name}\nV:{version}\nA:x86\n"

    def index(self, stanzas, **signature):
        control = self.gz_tar({"APKINDEX": "\n".join(stanzas).encode()})
        (self.repo / "APKINDEX.tar.gz").write_bytes(self.sign(control, **signature) + control)

    def packages(self):
        return self.check.apk_packages(self.work, "x86", self.key)

    def test_signed_repository_passes(self):
        self.index([self.package("a"), self.package("b")])
        found = self.packages()
        self.assertEqual(sorted(f["Package"] for f in found.values()), ["a", "b"])
        self.assertEqual({f["Version"] for f in found.values()}, {"1-r0"})

    def test_tampered_or_unlisted_or_wrongly_signed_fails(self):
        stanza = self.package("a")
        self.index([stanza])
        apk = self.repo / "a-1-r0.apk"
        good = apk.read_bytes()
        # A control stream that no longer matches the signed index.
        control = self.gz_tar({".PKGINFO": b"pkgname = a\npkgver = 1-r0\narch = x86\nx = 1\n"})
        apk.write_bytes(self.sign(control) + control)
        with self.assertRaises(ValueError):
            self.packages()
        apk.write_bytes(good)
        self.package("extra")  # a package the index does not list
        with self.assertRaisesRegex(ValueError, "outside the signed index"):
            self.packages()
        (self.repo / "extra-1-r0.apk").unlink()
        self.index([self.package("a", key="other.rsa.pub")])  # package filed under another key
        with self.assertRaisesRegex(ValueError, "pinned key"):
            self.packages()
        self.index([self.package("a")], key="other.rsa.pub")  # index filed under another key
        with self.assertRaisesRegex(ValueError, "pinned key"):
            self.packages()

    def test_a_signature_of_a_stranger_under_the_pinned_name_fails(self):
        self.index([self.package("a", private="stranger.pem")])
        with self.assertRaises(subprocess.CalledProcessError):
            self.packages()
        self.index([self.package("a")], private="stranger.pem")
        with self.assertRaises(subprocess.CalledProcessError):
            self.packages()

    def test_versions_follow_the_release_identity(self):
        self.index([self.package("a")])
        manifest = {
            "versions": {
                "apk": "1",
                "deb": "",
                "deb_kernel": "",
                "xbps": "",
                "xbps_kernel": "",
                "gentoo": "",
                "gentoo_kernel": "",
            }
        }
        self.check.check_versions("apk", self.packages(), manifest)
        manifest["versions"]["apk"] = "2"
        with self.assertRaises(ValueError):
            self.check.check_versions("apk", self.packages(), manifest)

    def test_ddx_packages_ship_the_outputclass(self):
        conf = (ROOT / "src/xorg/10-poulsback.conf").read_bytes()
        module = {"usr/lib/xorg/modules/drivers/poulsback_drv.so": b"x"}
        packages = {}
        for name in ("poulsback-ddx", "poulsback-ddx-xlibre", "poulsback-mesa"):
            path = self.work / f"{name}.apk"
            members = dict(module)
            if name != "poulsback-mesa":
                members["usr/share/X11/xorg.conf.d/10-poulsback.conf"] = conf
            path.write_bytes(self.gz_tar(members))
            packages[path] = {"Package": name, "Version": "1-r0"}
        (self.work / "ok").mkdir()
        checked = self.check.check_ddx_config("apk", packages, self.work / "ok")
        self.assertEqual(checked, ["poulsback-ddx", "poulsback-ddx-xlibre"])
        # A DDX package with the driver only (no OutputClass file) fails.
        (self.work / "poulsback-ddx.apk").write_bytes(self.gz_tar(module))
        (self.work / "bare").mkdir()
        with self.assertRaisesRegex(ValueError, "poulsback-ddx.apk lacks"):
            self.check.check_ddx_config("apk", packages, self.work / "bare")


class TestVoidShlibs(unittest.TestCase):
    """The Void run_depends derived from a staged tree's NEEDED sonames."""

    def depends(self, needed):
        with tempfile.TemporaryDirectory() as work:
            work = Path(work)
            (work / "tree").mkdir()
            (work / "tree/tool").write_text("x\n")
            bin_dir = work / "bin"
            bin_dir.mkdir()
            dynamic = "".join(f" 0x1 (NEEDED) Shared library: [{n}]\\n" for n in needed)
            stubs = {
                "readelf": f"#!/bin/sh\nprintf '{dynamic}'\n",
                # The SDK has the newer releases installed.
                "xbps-query": "#!/bin/sh\ncase $2 in\n"
                "*libc.so.6) echo 'glibc-2.41_1: /usr/lib/libc.so.6' ;;\n"
                "*libcrypto.so.3) echo 'libcrypto3-3.6.5_1: /usr/lib/libcrypto.so.3' ;;\n"
                "*libssl.so.3) echo 'libssl3-3.6.5_1: /usr/lib/libssl.so.3' ;;\nesac\n",
            }
            for name, text in stubs.items():
                (bin_dir / name).write_text(text)
                (bin_dir / name).chmod(0o755)
            env = {"PATH": f"{bin_dir}:/usr/bin:/bin"}
            out = subprocess.run(
                ["sh", ROOT / "packaging/targets/void/shlibs.sh", "depends", work / "tree"],
                check=True,
                capture_output=True,
                text=True,
                env=env,
            )
            return out.stdout.split()

    def test_installed_version_bounds_ordinary_libraries(self):
        self.assertEqual(self.depends(["libc.so.6"]), ["glibc>=2.41_1"])

    def test_revertible_libraries_take_their_first_version(self):
        # Void can revert such a library (it once took OpenSSL 3.6.5_1 back to 3.5.9_1): a bound
        # from the SDK's installed 3.6.5_1 would leave linux-poulsback-headers uninstallable.
        self.assertEqual(
            self.depends(["libc.so.6", "libcrypto.so.3", "libssl.so.3"]),
            ["glibc>=2.41_1", "libcrypto3>=3.0.0_1", "libssl3>=3.0.0_1"],
        )


class TestDebianCpuCheck(unittest.TestCase):
    """The preinst of each package with our machine code refuses a CPU below the baseline."""

    ATOM = (
        "fpu vme de pse tsc msr pae mce cx8 apic sep mtrr pge mca cmov pat clflush dts acpi mmx"
        " fxsr sse sse2 ss ht tm pbe nx constant_tsc arch_perfmon pebs bts pni dtes64 monitor"
        " ds_cpl est tm2 ssse3 xtpr pdcm movbe lahf_lm dtherm"
    )
    SHARED = b"\x7fELF\x01\x01\x01" + bytes(9) + b"\x03\x00" + bytes(34)

    def setUp(self):
        path = ROOT / "packaging/targets/debian/package-stack.py"
        spec = importlib.util.spec_from_file_location("poulsback_package_stack", path)
        self.stack = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.stack)
        self.shipped = self.staged_preinst([("a.so", self.SHARED)])

    def preinst(self, flags, action="install"):
        """Run the preinst on two CPUs with these flags (a str), CPUs with one flags line each
        (a tuple) or without /proc/cpuinfo (None)."""
        with tempfile.TemporaryDirectory() as work:
            root = ScriptRoot(work, ("sh", "sed", "head"))
            root.write("/preinst", self.shipped, 0o755)
            if flags is not None:
                root.write(
                    "/proc/cpuinfo",
                    "".join(
                        f"processor\t: {n}\nvendor_id\t: GenuineIntel\nflags\t\t: {line}\n\n"
                        for n, line in enumerate((flags,) * 2 if isinstance(flags, str) else flags)
                    ),
                )
            return root.run("/preinst", action)

    def test_atom_installs_and_upgrades(self):
        for flags in (self.ATOM, "movbe fpu ssse3", "ssse3 fpu movbe"):
            for action in ("install", "upgrade"):
                with self.subTest(flags=flags, action=action):
                    done = self.preinst(flags, action)
                    self.assertEqual((done.returncode, done.stderr), (0, ""))

    def test_cpu_without_movbe_or_ssse3_is_refused(self):
        for flags, missing in (
            (self.ATOM.replace(" movbe", ""), "movbe"),
            (self.ATOM.replace(" ssse3", ""), "ssse3"),
            ("fpu xmovbe ssse3", "movbe"),
            ("movbe ssse3x fpu", "ssse3"),
            ("", "movbe"),
            # The first CPU's flags line decides.
            (("fpu", self.ATOM), "movbe"),
        ):
            for action in ("install", "upgrade"):
                with self.subTest(flags=flags, action=action):
                    done = self.preinst(flags, action)
                    self.assertEqual(done.returncode, 1)
                    self.assertIn(f"lacks {missing}", done.stderr)
                    self.assertIn("MOVBE and SSSE3", done.stderr)

    def test_unreadable_cpuinfo_is_refused_with_its_own_message(self):
        for action in ("install", "upgrade"):
            with self.subTest(action=action):
                done = self.preinst(None, action)
                self.assertEqual(done.returncode, 1)
                self.assertIn("cannot read", done.stderr)
                self.assertNotIn("lacks", done.stderr)

    def test_other_actions_do_not_check(self):
        self.assertEqual(self.preinst(None, "abort-upgrade").returncode, 0)

    def staged_preinst(self, files, scripts=None):
        seen = []
        meta = dict(
            name="t",
            description="t",
            long_description="t",
            **dict.fromkeys(("depends", "conflicts", "replaces", "provides"), []),
        )
        build = self.stack.debpkg.build
        self.stack.debpkg.build = lambda root, *_, **__: seen.append(
            (root / "DEBIAN/preinst").read_text() if (root / "DEBIAN/preinst").exists() else None
        )
        try:
            with tempfile.TemporaryDirectory() as work:
                sources = []
                for name, data in files:
                    (Path(work) / name).write_bytes(data)
                    sources.append((Path(work) / name, f"usr/lib/{name}"))
                self.stack.package(Path(work), meta, "1", sources, scripts=scripts)
        finally:
            self.stack.debpkg.build = build
        return seen[0]

    def test_the_check_is_the_shared_one(self):
        check = (ROOT / "packaging/files/cpu-preinst.sh").read_text()
        self.assertEqual(self.shipped, "#!/bin/sh\nset -e\n" + check)

    def test_only_packages_with_machine_code_get_the_check(self):
        self.assertIsNone(self.staged_preinst([("a.json", b"{}\n")]))
        self.assertIsNone(self.staged_preinst([]))
        # A package's own preinst (a diversion) runs after the check.
        own = "dpkg-divert --add /usr/bin/a\n"
        self.assertEqual(
            self.staged_preinst([("a.so", self.SHARED)], {"preinst": own}), self.shipped + own
        )


class TestDebianArchitecture(unittest.TestCase):
    """The fields that say for which systems a package is, for each architecture."""

    def fields(self, meta, **environment):
        """The control fields that package-stack.py writes for META under ENVIRONMENT."""
        written = []
        with (
            unittest.mock.patch.dict(os.environ, environment),
            tempfile.TemporaryDirectory() as work,
        ):
            path = ROOT / "packaging/targets/debian/package-stack.py"
            spec = importlib.util.spec_from_file_location("poulsback_package_stack_arch", path)
            stack = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(stack)
            with unittest.mock.patch.object(
                stack.debpkg,
                "build",
                lambda root, *_, **__: written.append((root / "DEBIAN/control").read_text()),
            ):
                stack.package(Path(work), meta, "1", [])
        return stack.debpkg.parse_control(written[0])

    def test_the_libraries_of_a_multi_arch_set_lie_beside_another_architectures(self):
        renderer = load_renderer()
        packages = renderer.render_deb(
            renderer.load_spec(),
            version="1",
            kernel_release="6.1.193-poulsback",
            kernel_version="1",
        )
        same = {"poulsback-mesa", "poulsback-vaapi"}
        for key, meta in packages.items():
            with self.subTest(package=key):
                i386 = self.fields(meta, POULSBACK_ARCH="i686", POULSBACK_MULTI_ARCH="")
                self.assertEqual(i386["Architecture"], "i386")
                self.assertNotIn("Multi-Arch", i386)
                amd64 = self.fields(meta, POULSBACK_ARCH="x86_64", POULSBACK_MULTI_ARCH="yes")
                self.assertEqual(amd64.pop("Multi-Arch", None), "same" if key in same else None)
                self.assertEqual(amd64, {**i386, "Architecture": "amd64"})


class TestDdxModuleCheck(unittest.TestCase):
    """check-ddx-module.py reads the module data of both pointer sizes."""

    # The layout of XF86ModuleData and XF86ModuleVersionInfo in the server's xf86Module.h.
    MODULE = """
typedef struct { const char *name, *vendor; unsigned info1, info2, server;
    unsigned char major, minor; unsigned short patch; const char *abiclass; unsigned abi;
    const char *moduleclass; unsigned checksum[4]; } version;
typedef struct { const version *vers; void *(*setup)(void); void (*teardown)(void *); } data;
static const version info = { "poulsback", "Poulsback", 1, 2, 3, 4, 5, 6,
    "X.Org Video Driver", %d << 16 | 2, "X.Org Video Driver", { 0 } };
static void *setup(void) { return 0; }
__attribute__((visibility("default"))) const data poulsbackModuleData = { &info, setup, 0 };
"""

    def test_both_pointer_sizes(self):
        for flag, arch, abi, expected in (
            ("-m32", "i686", 25, "abi=25.2"),
            ("-m64", "x86_64", 25, "abi=25.2"),
            ("-m64", "x86_64", 24, "expected 25.x"),
            ("-m64", "i686", 25, "not a little-endian ELF32 file"),
        ):
            with self.subTest(flag=flag, arch=arch, abi=abi), tempfile.TemporaryDirectory() as work:
                module = Path(work) / "poulsback_drv.so"
                subprocess.run(
                    [os.environ.get("CC", "cc"), flag, "-shared", "-fPIC", "-nostdlib"]
                    + ["-o", module, "-x", "c", "-"],
                    input=self.MODULE % abi,
                    text=True,
                    check=True,
                )
                done = subprocess.run(
                    [sys.executable, "-I", "-B", ROOT / "packaging/tools/check-ddx-module.py"]
                    + [module, "--server", "xorg", "--sdk-dir", work],
                    capture_output=True,
                    text=True,
                    env={**os.environ, "POULSBACK_ARCH": arch},
                )
                self.assertIn(expected, done.stdout + done.stderr)
                self.assertEqual(done.returncode == 0, expected == "abi=25.2")


@unittest.skipUnless(shutil.which("dpkg-deb"), "dpkg-deb is not installed")
class TestDebianKernelCpuCheck(unittest.TestCase):
    """The kernel image package (package-kernel.sh) refuses the same CPUs: it is built for
    Bonnell (MATOM) and would not boot there."""

    RELEASE = "6.1.193-poulsback-test"
    ATOM = TestDebianCpuCheck.ATOM

    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        work = Path(cls.work.name)
        payload = work / "payload"
        for name in ("boot/vmlinuz", "boot/config", "boot/System.map", "headers/Makefile"):
            (payload / name).parent.mkdir(parents=True, exist_ok=True)
            (payload / name).write_text("stub\n")
        (payload / "modules" / cls.RELEASE).mkdir(parents=True)
        (payload / "modules" / cls.RELEASE / "modules.order").write_text("")
        cls.controls = {}
        for arch, multi_arch in (("i386", ""), ("amd64", "yes")):
            debs = work / arch
            subprocess.run(
                ["sh", ROOT / "packaging/targets/debian/package-kernel.sh", cls.RELEASE, "1"]
                + [payload, debs, "1", arch],
                check=True,
                capture_output=True,
                env={
                    **os.environ,
                    "SOURCE_DATE_EPOCH": "0",
                    "POULSBACK_MULTI_ARCH": multi_arch,
                },
            )
            for name in ("image", "headers", "initramfs"):
                control = work / f"control-{arch}-{name}"
                (deb,) = debs.glob(f"*-{name}*.deb")
                subprocess.run(["dpkg-deb", "-e", deb, control], check=True)
                cls.controls[arch, name] = (control / "control").read_text()
        cls.preinst = (work / "control-i386-image/preinst").read_text()
        cls.control = cls.controls["i386", "image"]

    def test_amd64_differs_in_its_architecture_and_says_what_ran_it(self):
        for name in ("image", "headers"):
            with self.subTest(package=name):
                released, concept = (self.controls[arch, name] for arch in ("i386", "amd64"))
                self.assertIn("\nArchitecture: i386\n", released)
                common, _, note = concept.partition("\n .\n")
                self.assertEqual(
                    common.replace("\nArchitecture: amd64\n", "\nArchitecture: i386\n"),
                    released.rstrip("\n"),
                )
                self.assertIn("Only a Fujitsu STYLISTIC Q552", note)

    def test_the_initramfs_package_serves_another_architectures_kernel_in_a_multi_arch_set(self):
        i386, amd64 = (self.controls[arch, "initramfs"] for arch in ("i386", "amd64"))
        self.assertIn("\nArchitecture: all\n", i386)
        self.assertNotIn("Multi-Arch", i386)
        self.assertEqual(amd64.replace("Multi-Arch: foreign\n", ""), i386)
        self.assertNotEqual(amd64, i386)

    def test_breaks_older_userspace(self):
        renderer = load_renderer()
        self.assertIn(
            f"\nBreaks: {renderer.deb_kernel_breaks(renderer.load_spec())}\n", self.control
        )

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def test_the_check_is_the_shared_one_before_any_change(self):
        check = (ROOT / "packaging/files/cpu-preinst.sh").read_text()
        self.assertEqual(self.preinst.count(check), 1)
        self.assertLess(self.preinst.index(check), self.preinst.index("mkdir -p /lib/modules"))
        self.assertTrue(self.preinst.startswith("#!/bin/sh -e\n"))

    def run_preinst(self, flags, action="install"):
        """(exit status, stderr, whether the preinst made the fresh-install mark)."""
        with tempfile.TemporaryDirectory() as work:
            root = ScriptRoot(work, ("sh", "sed", "head", "mkdir", "touch"))
            root.write("/preinst", self.preinst, 0o755)
            if flags is not None:
                root.write("/proc/cpuinfo", f"processor\t: 0\nflags\t\t: {flags}\n\n")
            done = root.run("/preinst", action)
            mark = root.path(f"/lib/modules/{self.RELEASE}/.fresh-install")
            return done.returncode, done.stderr, mark.exists()

    def test_atom_installs(self):
        self.assertEqual(self.run_preinst(self.ATOM), (0, "", True))
        self.assertEqual(self.run_preinst(self.ATOM, "upgrade"), (0, "", False))

    def test_cpu_without_movbe_or_ssse3_is_refused_before_any_change(self):
        for flags, missing in (
            (self.ATOM.replace(" movbe", ""), "movbe"),
            (self.ATOM.replace(" ssse3", ""), "ssse3"),
        ):
            for action in ("install", "upgrade"):
                with self.subTest(missing=missing, action=action):
                    status, stderr, marked = self.run_preinst(flags, action)
                    self.assertEqual((status, marked), (1, False))
                    self.assertIn(f"lacks {missing}", stderr)

    def test_unreadable_cpuinfo_is_refused_and_abort_upgrade_is_not_checked(self):
        status, stderr, marked = self.run_preinst(None)
        self.assertEqual((status, marked), (1, False))
        self.assertIn("cannot read", stderr)
        self.assertEqual(self.run_preinst(None, "abort-upgrade"), (0, "", False))


class TestGuestCpu(unittest.TestCase):
    def test_package_guests_run_the_baseline_cpu(self):
        """QEMU's n270 (Bonnell: MOVBE, SSSE3) runs the packages; never qemu32, host or a default."""
        path = ROOT / "packaging/tests/guest.py"
        spec = importlib.util.spec_from_file_location("poulsback_guest", path)
        guest = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(guest)
        self.assertEqual(set(guest.MACHINES), {"i686", "x86_64"})
        for model in guest.MACHINES["i686"][1:]:
            self.assertRegex(model, r"^n270(,|$)")
        # QEMU has no 64-bit Atom: a generic model with the two instructions by name.
        for model in guest.MACHINES["x86_64"][1:]:
            self.assertEqual(model, "qemu64,+ssse3,+movbe")
        for path in sorted((ROOT / "packaging/tests").rglob("*")):
            if not path.is_file():
                continue
            text = path.read_text()
            if "qemu-system-i386" not in text:
                continue
            models = re.findall(r'(?:"-cpu"|"qemu-system-i386"),\s*"([^-"][^"]*)"', text)
            with self.subTest(path=path.name):
                self.assertGreaterEqual(len(models), text.count("qemu-system-i386"))
                for model in models:
                    self.assertRegex(model, r"^n270(,|$)")


class TestReleasePath(unittest.TestCase):
    """The pieces of packaging/tests/release-path.py that need no guest."""

    GRUB = (
        "menuentry 'Alpine Linux v3.25, with Linux lts' --class gnu-linux $menuentry_id_option "
        "'gnulinux-lts-advanced-3e41' {\n}\n"
        "menuentry 'Alpine Linux v3.25, with Linux 6.1.193-poulsback-1' --class gnu-linux "
        "$menuentry_id_option 'gnulinux-6.1.193-poulsback-1-advanced-3e41' {\n}\n"
    )

    def setUp(self):
        path = ROOT / "packaging/tests/release-path.py"
        spec = importlib.util.spec_from_file_location("poulsback_release_path", path)
        self.tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.tool)
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = ScriptRoot(work.name, ("sh", "awk"))
        self.root.write("/boot/grub/grub.cfg", self.GRUB)

    def apk(self):
        root = self.root

        class Guest:
            """Runs the guest's commands in a root with a sample grub.cfg."""

            def run(self, script, *, data, check=True):
                # /dev/stdin would need /proc: the same bytes as a file. gawk never opens that
                # name and reads its input instead.
                root.write("/dev/stdin", data.decode())
                done = root.run("sh", "-c", script, check=check, input=data.decode())
                return done.stdout.strip()

        options = type("Options", (), {"stock": "7.3.8-0-lts"})()
        return self.tool.Apk(Guest(), options)

    def test_stock_entry_is_named_by_flavour_and_ours_by_release(self):
        apk = self.apk()
        self.assertEqual(apk.entry("7.3.8-0-lts"), "gnulinux-lts-advanced-3e41")
        self.assertEqual(
            apk.entry("6.1.193-poulsback-1"), "gnulinux-6.1.193-poulsback-1-advanced-3e41"
        )
        with self.assertRaises(AssertionError):
            apk.entry("6.1.193-poulsback-2")

    def test_purge_takes_every_poulsback_world_name(self):
        world = "alpine-base\n!poulsback-xlibre\nlinux-lts\npoulsback-wayland\npoulsback-mesa>=1\n"
        self.assertEqual(
            self.tool.Apk.world_names(world),
            ["poulsback-xlibre", "poulsback-wayland", "poulsback-mesa"],
        )

    def scripted(self, answers, distro="Apk"):
        """A DISTRO whose guest answers each command from ANSWERS (first matching key) and logs it."""
        commands = []

        class Guest:
            def run(self, script, *, data=None, timeout=None, check=True):
                commands.append(script)
                return next((reply for key, reply in answers.items() if key in script), "")

        options = type(
            "Options", (), {"cell": Path("/nonexistent"), "synthetic": None, "arch": "i686"}
        )()
        return getattr(self.tool, distro)(Guest(), options), commands

    def test_purge_names_poulsback_mesa(self):
        # poulsback-mesa provides mesa-gl=VER and friends: apk keeps it for a world that names
        # them (or for mpv's dependencies) unless the removal names it.
        apk, commands = self.scripted(
            {
                "cat /etc/apk/world": "mesa-gl\npoulsback-xorg\n",
                "apk info -e poulsback-mesa": "poulsback-mesa",
            }
        )
        apk.purge()
        self.assertIn("apk del -q poulsback-xorg poulsback-mesa", commands)
        apk, commands = self.scripted({"cat /etc/apk/world": "poulsback-wayland\n"})
        apk.purge()
        self.assertIn("apk del -q poulsback-wayland", commands)
        # Alpine's Mesa comes back although it is the older one.
        self.assertEqual(
            commands[-1],
            "apk update -q && apk add -q '!poulsback-mesa' && apk del -q poulsback-mesa",
        )

    def test_system_mesa_is_packages_and_file_owners(self):
        apk, _ = self.scripted(
            {
                "apk info -qW /usr/lib/libGL.so.1": "mesa-gl",
                "ls -dL /usr/lib/libGL.so.1 ": "1",
                "ls -dL": "0",
                "apk info -q": "mesa-gl\nmesa-egl\nmpv\npoulsback-vaapi\n",
            }
        )
        self.assertEqual(
            apk.mesa_state(), (["mesa-egl", "mesa-gl"], {"/usr/lib/libGL.so.1": "mesa-gl"})
        )

    def test_every_distro_reads_its_system_mesa(self):
        # Debian and Void: the glvnd Mesa vendor libraries; the installed package names per manager.
        apt, _ = self.scripted(
            {
                "dpkg-query -S /usr/lib/i386-linux-gnu/libEGL_mesa.so.0": "libegl-mesa0",
                "ls -dL /usr/lib/i386-linux-gnu/libEGL_mesa.so.0 ": "1",
                "ls -dL": "0",
                "dpkg-query -W": "ii  libegl-mesa0\nrc  libgbm1\nii  mpv\n",
            },
            "Apt",
        )
        self.assertEqual(
            apt.mesa_state(),
            (["libegl-mesa0"], {"/usr/lib/i386-linux-gnu/libEGL_mesa.so.0": "libegl-mesa0"}),
        )
        xbps, _ = self.scripted(
            {"xbps-query -l": "mesa-26.2.8_1\nmesa-dri-26.2.8_1\nlibgbm-26.2.8_1\nmpv-0.42.0_3\n"},
            "Xbps",
        )
        self.assertEqual(xbps.mesa_state(), (["libgbm", "mesa", "mesa-dri"], {}))

    def test_void_exclusive_undo_reinstalls_what_it_replaced(self):
        xbps, commands = self.scripted({}, "Xbps")
        xbps.restore_mesa()
        self.assertEqual(commands, ["xbps-install -y mesa mesa-dri mesa-libgallium"])

    def test_package_listings(self):
        files = "linux-lts-7.3.8-r0 contains:\nboot/vmlinuz-lts\nlib/modules/7.3.8-0-lts/modules.order\n"
        self.assertEqual(self.tool.Apk.module_release(files), "7.3.8-0-lts")

    def test_alpine_runs_fresh_and_upgrade_on_the_pinned_disk(self):
        self.assertEqual(set(self.tool.TARGET_SCENARIOS["alpine"]), {"fresh", "upgrade"})
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        disks = lock["targets"]["alpine-x86"]["qemu_inputs"]
        self.assertEqual(list(disks), ["disk.img"])
        self.assertRegex(disks["disk.img"], r"^[0-9a-f]{64}$")


class TestAlpineXlibre(unittest.TestCase):
    """Alpine and Void package no XLibre: build_xlibre builds the pinned server for them."""

    def setUp(self):
        self.lock = json.loads((ROOT / "packaging/release.lock.json").read_text())

    def test_build_compiles_the_server_in_the_target_sdk(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_build", ROOT / "packaging/build.py"
        )
        build = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(build)
        for name, wrapper in (("alpine-x86", "false"), ("void-i686", "true")):
            calls = []
            build.container = lambda output, image, jobs, workdir, command, log, **_: calls.append(
                (image, command)
            )
            target = self.lock["targets"][name]
            with tempfile.TemporaryDirectory() as work:
                (Path(work) / "input").write_text("x\n")
                build.checked_input = lambda inputs, item: Path(work) / "input"
                options = type("Options", (), {"inputs": Path(work), "jobs": 1})()
                receipt = {"created_at": "2026-12-13T00:00:00+00:00"}
                build.build_xlibre(options, target, self.lock, Path(work), receipt)
            # One server build, which also stages the SDK the DDX compiles against.
            command = [
                "sh", "/out/driver/packaging/tools/build-xlibre.sh", "/out/xlibre-sources",
                "/out/xlibre", "1", "--libexecdir=libexec", "-Dsystemd_logind=false",
                f"-Dsuid_wrapper={wrapper}",
            ]  # fmt: skip
            with self.subTest(target=name):
                self.assertEqual(calls, [(target["image"], command)])

    def test_debian_builds_the_server_with_its_own_options(self):
        text = (ROOT / "packaging/targets/debian/build-xlibre.sh").read_text()
        fonts = "/usr/share/fonts/X11"
        command = (
            'sh "$recipe/../../tools/build-xlibre.sh" "$sources" "$build" "$jobs"'
            " --libexecdir=lib/xorg -Dsystemd_logind=true -Dsuid_wrapper=false"
            f' -Ddefault_font_path="{fonts}/misc,{fonts}/100dpi/:unscaled,{fonts}/75dpi/:unscaled,'
            f'{fonts}/Type1,{fonts}/100dpi,{fonts}/75dpi,built-ins"'
        )
        calls = [line for line in commands(text) if "tools/build-xlibre.sh" in line]
        self.assertEqual(calls, [command])

    def test_package_version_is_the_locked_one(self):
        text = (ROOT / "packaging/targets/alpine/xlibre.APKBUILD").read_text()
        version = "{}-r{}".format(
            re.search(r"^pkgver=(\S+)$", text, re.M).group(1),
            re.search(r"^pkgrel=(\S+)$", text, re.M).group(1),
        )
        self.assertEqual(version, self.lock["xlibre"]["alpine_version"])
        self.assertIn("xlibre-xserver-25.2.3", self.lock["xlibre"]["server"]["name"])
        void = self.lock["xlibre"]["void_versions"]
        self.assertEqual(void["server"], "25.2.3_3")
        self.assertIn(
            void["input_libinput"].split("_")[0], self.lock["xlibre"]["input_libinput"]["name"]
        )

    def test_server_shares_protocol_txt_with_xwayland(self):
        # xorg-server-common owns protocol.txt and stays installed with Xwayland.
        text = (ROOT / "packaging/targets/alpine/xlibre.APKBUILD").read_text()
        depends = re.search(r'^depends="([^"]*)"$', text, re.M).group(1).split()
        self.assertIn("xorg-server-common", depends)
        self.assertNotIn("protocol.txt", text.split("package()", 1)[1])

    def test_candidate_check_accepts_the_xlibre_version_only(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_check_candidate", ROOT / "packaging/tests/check-candidate.py"
        )
        check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(check)
        manifest = {
            "versions": dict.fromkeys(("deb", "deb_kernel", "gentoo", "gentoo_kernel", "apk"), "0")
            | {"xbps": "0.1_1", "xbps_kernel": "6.1.1_1"},
            "xlibre_versions": {"server": "25.2.3-r0"},
        }
        packages = {"a": {"Package": "poulsback", "Version": "0.1_1"}}
        packages["b"] = {"Package": "xlibre-xserver", "Version": "25.2.3-r0"}
        check.check_versions("xbps", packages, manifest)
        packages["b"]["Version"] = "25.2.4-r0"
        with self.assertRaises(ValueError):
            check.check_versions("xbps", packages, manifest)


class TestReplacementApps(unittest.TestCase):
    """poulsback-labwc, poulsback-mpv and poulsback-xfwm4: patched builds of a distribution
    application that take its place while installed (opt-in) and give it back on removal."""

    def setUp(self):
        self.renderer = load_renderer()
        self.spec = self.renderer.load_spec()
        self.lock = json.loads((ROOT / "packaging/release.lock.json").read_text())

    def load(self, name, path):
        spec = importlib.util.spec_from_file_location(name, ROOT / path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def test_targets_build_pinned_releases_with_documented_patches(self):
        apps = {self.spec["packages"][key]["app"] for key in self.renderer.APPS}
        self.assertEqual(set(self.lock["apps"]), apps)
        for name, target in self.lock["targets"].items():
            for app, version in target.get("apps", {}).items():
                with self.subTest(target=name, app=app):
                    self.assertRegex(target["apps_image"] or "sha256:", r"^sha256:")
                    archive = self.lock["apps"][app]["archives"][version]
                    self.assertEqual(archive["name"].split("-")[1].split(".tar")[0], version)
                    self.assertRegex(archive["sha256"], r"^[0-9a-f]{64}$")
                    patches = self.lock["apps"][app]["patches"][version]
                    self.assertTrue(patches)
                    for patch in patches:
                        text = (ROOT / "packaging" / patch).read_text()
                        # Upstream-ready: author, subject and an English rationale before the diff.
                        header = text.split("\n--- a/", 1)[0]
                        self.assertRegex(header, r"^From: .+ <\S+@\S+>\nSubject: \S")
                        # A backport names its upstream commit, that commit's author and, as
                        # another person, who brought it here.
                        if "\nOrigin: backport, " in header:
                            self.assertRegex(
                                header, r"\nOrigin: backport, \S+/commit/[0-9a-f]{40}\n"
                            )
                            brought = re.search(r"backported by [^<\n]+ <(\S+@\S+)>", header)
                            self.assertIsNotNone(brought)
                            author = re.match(r"From: .+ <(\S+)>\n", header)
                            self.assertNotEqual(author.group(1), brought.group(1))
                        self.assertGreater(len(header.split()), 60)
        # Debian 12 keeps its own mpv 0.35; mpv 0.42 has the ES 2.0 RG rows;
        # mpv 0.41 and later need the window geometry back (0.40 still sets it).
        self.assertNotIn("mpv", self.lock["targets"]["debian-12-i386"].get("apps", {}))
        mpv = self.lock["apps"]["mpv"]["patches"]
        self.assertNotIn("patches/mpv/es2-texture-rg-formats.patch", mpv["0.42.0"])
        self.assertFalse([patch for patch in mpv["0.40.0"] if "wayland-window-geometry" in patch])
        for version, name in (("0.41.0", "-0.41"), ("0.42.0", "")):
            geometry = [patch for patch in mpv[version] if "wayland-window-geometry" in patch]
            self.assertEqual(geometry, [f"patches/mpv/wayland-window-geometry{name}.patch"])

    def test_opt_in_only(self):
        version = "0~utc20261213.1+g1234567"
        deb = self.renderer.render_deb(
            self.spec, version=version, kernel_release="6.1.193-poulsback", kernel_version="1"
        )
        xbps = self.renderer.render_xbps_env(
            self.spec, version="0.1_1", kernel_release="r", kernel_version="1"
        )
        apk = self.renderer.render_apk_vars(self.spec, version="0.1", kernel_release="r")
        gentoo = self.renderer.render_gentoo_vars(
            self.spec, kernel_release="6.1.193-poulsback-x", kernel_version="1", release_id="x"
        )
        metas = ("poulsback", "poulsback-xorg", "poulsback-xlibre", "poulsback-wayland")
        pulled = " ".join(
            [
                *(" ".join(deb[m]["depends"]) for m in metas),
                xbps,
                *apk.values(),
                gentoo["@RDEPEND@"],
            ]
        )
        for key in self.renderer.APPS:
            self.assertNotIn(key, pulled)
            self.assertNotIn(self.spec["packages"][key]["app"] + " ", pulled)

    def test_debian_diverts_the_system_binary(self):
        deb = self.renderer.render_deb(
            self.spec, version="1", kernel_release="6.1.193-poulsback", kernel_version="1"
        )
        stack = self.load(
            "poulsback_package_stack_apps", "packaging/targets/debian/package-stack.py"
        )
        for key, app in (
            ("poulsback-labwc", "labwc"),
            ("poulsback-mpv", "mpv"),
            ("poulsback-xfwm4", "xfwm4"),
        ):
            with self.subTest(key=key):
                self.assertEqual(deb[key]["depends"], ["${shlibs:Depends}", app])
                self.assertEqual(deb[key]["divert"], [f"/usr/bin/{app}"])
                scripts = stack.divert_scripts(key, deb[key]["divert"])
                rename = f"--package {key} --rename --divert /usr/bin/{app}.{key}"
                self.assertIn(f"dpkg-divert {rename} --add /usr/bin/{app}", scripts["preinst"])
                self.assertIn(f"dpkg-divert {rename} --remove /usr/bin/{app}", scripts["postrm"])
                self.assertIn('"$1" = remove', scripts["postrm"])
                self.assertTrue((ROOT / f"packaging/files/copyright-{app}").is_file())
        # poulsback-exclusive keeps its diversion name.
        exclusive = stack.divert_scripts("poulsback-exclusive", ["/x"])["preinst"]
        self.assertIn("--divert /x.poulsback-exclusive --add /x", exclusive)

    def test_gentoo_version_sorts_above_the_distribution_build(self):
        v = self.renderer.versions("2026-12-13T00:00:07+00:00", "1234567abcdef", "6.1.193")
        self.assertEqual(v["gentoo_app_suffix"], "_p2026121300007")
        rendered = self.renderer.render_gentoo_app(
            self.spec,
            "poulsback-mpv",
            version="0.41.0",
            stack_version=v["gentoo"],
            release_id=v["release_id"],
            rdepend="media-video/ffmpeg:0/60.62.62 ",
        )
        self.assertEqual(rendered["PB_APP_ATOM"], "media-video/mpv")
        self.assertEqual(rendered["PB_APP_P"], "mpv-0.41.0" + v["gentoo_app_suffix"])
        self.assertEqual(rendered["@RDEPEND@"], "media-video/ffmpeg:0/60.62.62")
        # Dependents asking for mpv[cplayer] accept this build; mpv[libmpv] keeps Gentoo's.
        self.assertEqual((rendered["@IUSE@"], rendered["@REQUIRED_USE@"]), ("+cplayer", "cplayer"))
        # The license comes from packages.json, as apk and xbps take it (labwc: GPL-2.0-only).
        self.assertEqual(rendered["@LICENSE@"], "GPL-2+")
        for key, app in self.spec["packages"].items():
            if "gentoo_atom" in app:
                self.assertIn(app["license"], self.renderer.GENTOO_LICENSE, key)
        check = self.load("poulsback_check_candidate_apps", "packaging/tests/check-candidate.py")
        manifest = {"versions": v, "apps": {"mpv": {"version": "0.41.0"}}}
        ebuild = {"x.ebuild": {"Package": "mpv", "Version": "0.41.0" + v["gentoo_app_suffix"]}}
        check.check_versions("gentoo", ebuild, manifest)
        ebuild["x.ebuild"]["Version"] = "0.41.0"
        with self.assertRaises(ValueError):
            check.check_versions("gentoo", ebuild, manifest)
        # Repository profiles/package.mask rejects ::repo atoms; mask the exact =cat/P instead.
        stack = (ROOT / "packaging/targets/gentoo/package-stack.sh").read_text()
        mask_lines = [line for line in stack.splitlines() if "profiles/package.mask" in line]
        self.assertEqual(len(mask_lines), 1)
        self.assertIn("=%s/%s", mask_lines[0])
        self.assertNotIn("::", mask_lines[0])

    @unittest.skipUnless(shutil.which("cc") and shutil.which("readelf"), "needs cc and readelf")
    def test_apk_depends_are_the_needed_sonames(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work) / "root/usr/bin"
            root.mkdir(parents=True)
            source = Path(work) / "a.c"
            source.write_text(
                "#include <math.h>\nint main(int c, char **v) { return (int)cos(c); }\n"
            )
            subprocess.run(["cc", "-o", root / "a", source, "-lm"], check=True)
            # The repository's system package version, as `apk search -x NAME` prints it.
            out = Path(work) / "mpv"
            out.mkdir()
            fake = Path(work) / "bin/apk"
            fake.parent.mkdir()
            fake.write_text('#!/bin/sh\necho "$3-0.42.0-r1"\n')
            fake.chmod(0o755)
            subprocess.run(
                ["sh", ROOT / "packaging/tools/app-depends.sh", "apk", Path(work) / "root", out],
                check=True,
                env={**os.environ, "PATH": f"{fake.parent}:{os.environ['PATH']}"},
            )
            depends = (out / "depends").read_text().split()
            self.assertEqual((out / "system-version").read_text(), "0.42.0-r1\n")
        self.assertIn("so:libm.so.6", depends)
        self.assertTrue(all(name.startswith("so:") for name in depends))

    def test_release_path_checks_every_application(self):
        path = ROOT / "packaging/tests/release-path.py"
        # release-path.py puts its own directory on sys.path for guest.py.
        with unittest.mock.patch("sys.path", list(sys.path)):
            walk = self.load("poulsback_release_path_apps", "packaging/tests/release-path.py")
        self.assertEqual(set(walk.APPS), set(self.lock["apps"]))
        for name, (key, systems, binary) in walk.APPS.items():
            self.assertEqual(key, f"poulsback-{name}")
            self.assertEqual(binary, "/" + self.spec["packages"][key]["binary"])
            self.assertEqual(systems["gentoo"], self.spec["packages"][key]["gentoo_atom"])
        text = path.read_text()
        for scenario in ("def scenario_fresh", "def gentoo_fresh", "def alpine_fresh"):
            body = text.split(scenario, 1)[1].split("\ndef ", 1)[0]
            self.assertIn("apps_on_off(guest, distro, options)", body)

    def test_mpv_ships_its_vaapi_configuration(self):
        """poulsback-mpv owns /etc/mpv/mpv.conf: hwdec=vaapi with a comment on why and how
        to override it; built into every target's tree, a conffile on Debian."""
        config = self.spec["packages"]["poulsback-mpv"]["config"]
        self.assertEqual(config, "etc/mpv/mpv.conf")
        text = (ROOT / "packaging/files/mpv.conf").read_text()
        settings = [line for line in text.splitlines() if line and not line.startswith("#")]
        self.assertEqual(settings, ["hwdec=vaapi"])
        for words in ("~/.config/mpv/mpv.conf", "--hwdec=no", "apt purge poulsback-mpv"):
            self.assertIn(words, text)
        build = (ROOT / "packaging/tools/build-mpv.sh").read_text()
        self.assertIn('install -D -m 644 "$config" "$out/root/etc/mpv/mpv.conf"', build)
        stack = (ROOT / "packaging/targets/debian/package-stack.py").read_text()
        self.assertIn('spec["packages"][key]["config"]', stack)
        walk = (ROOT / "packaging/tests/release-path.py").read_text()
        self.assertIn(f'MPV_CONFIG = "/{config}"', walk)

    def test_xfwm4_unredirect_probe_is_built_and_run(self):
        """The xfwm4 patch's headless check is built with xfwm4 (never packaged) and run by
        the release-path walk on every target that has Xvfb."""
        probe = ROOT / "packaging/tests/xfwm4-unredirect-probe.c"
        source = probe.read_text()
        for step in ("fullscreen with the hint", "back to windowed", "hint set to 0", "withdrawn"):
            self.assertIn(step, source)
        build = (ROOT / "packaging/tools/build-xfwm4.sh").read_text()
        self.assertIn("/../tests\" && pwd)/xfwm4-unredirect-probe.c", build)
        self.assertIn('-o "$out/unredirect-probe"', build)
        self.assertNotIn("root/unredirect-probe", build)
        walk = (ROOT / "packaging/tests/release-path.py").read_text()
        self.assertIn('options.cell / "apps/xfwm4/unredirect-probe"', walk)
        self.assertIn('check("probe=0" in lines', walk)
        patch = ROOT / "packaging" / self.lock["apps"]["xfwm4"]["patches"]["4.20.0"][0]
        for function in ("redirect_win", "update_unredirect", "XCompositeRedirectWindow"):
            self.assertIn(function, patch.read_text())

    def test_dma_buf_format_query_skips_unimportable_float_formats(self):
        """EGL's dma-buf format list (dri_query_dma_buf_formats) leaves out a float format the
        screen neither renders nor shares: poulsback samples RGBA16F but its importer refuses
        a dma-buf of it."""
        patch = (ROOT / "src/gallium/mesa/patches/dma-buf-float-formats.patch").read_text()
        hunks = patch.split("--- a/src/gallium/frontends/dri/dri_helpers.c\n", 1)
        self.assertEqual(len(hunks), 2)
        hunk = hunks[1].split("\n--- a/", 1)[0]
        self.assertIn('+#include "util/format/u_format.h"', hunk)
        added = "\n".join(line[1:] for line in hunk.splitlines() if line.startswith("+"))
        skip = added.split("util_format_is_float(map->pipe_format) &&", 1)[1].split("continue;")[0]
        self.assertIn("PIPE_BIND_RENDER_TARGET", skip)
        self.assertIn("PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED", skip)
        self.assertEqual(skip.count("!pscreen->is_format_supported"), 2)
        self.assertIn("__DRI_IMAGE_FOURCC_SARGB8888", hunk)  # inside the format query's loop

    def test_mesa_patches_are_one_series_with_headers(self):
        """The Mesa patches are one mandatory series: packaging/tools/mesa.py applies exactly the
        patches src/gallium/mesa/patches/series lists, in its order, and refuses an unlisted or
        missing one. Each starts with a Description and a Forwarded line; "Forwarded: no" marks a
        driver-agnostic upstream candidate, and a backport also names its author and its Mesa
        commit (building.md#mesa)."""
        spec = importlib.util.spec_from_file_location(
            "poulsback_mesa_series", ROOT / "packaging/tools/mesa.py"
        )
        mesa = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mesa)
        patches = mesa.series(ROOT)
        self.assertEqual(patches[0].name, "poulsback-driver.patch")
        for patch in patches:
            description, forwarded, diff = patch.read_text().split("\n", 2)
            self.assertTrue(description.startswith("Description: "), patch.name)
            self.assertIn(forwarded, ("Forwarded: no", "Forwarded: not-needed"), patch.name)
            if description.startswith("Description: Backport "):
                author, origin, diff = diff.split("\n", 2)
                self.assertEqual(forwarded, "Forwarded: not-needed", patch.name)
                self.assertRegex(author, r"^From: \S", patch.name)
                self.assertRegex(
                    origin,
                    r"^Origin: backport, https://gitlab\.freedesktop\.org/mesa/mesa/-/commit/"
                    r"[0-9a-f]{40}$",
                    patch.name,
                )
            self.assertTrue(diff.startswith("--- "), patch.name)
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work) / "src/gallium/mesa/patches"
            directory.mkdir(parents=True)
            (directory / "series").write_text("a.patch\n")
            (directory / "a.patch").write_text("")
            self.assertEqual([path.name for path in mesa.series(Path(work))], ["a.patch"])
            (directory / "b.patch").write_text("")
            with self.assertRaises(ValueError):
                mesa.series(Path(work))

    def test_application_patches_carry_dep3_headers(self):
        """Every application patch (packaging/patches/APP/) opens with a DEP-3 header (From,
        Subject, Forwarded; a backport names its Origin), and release.lock.json applies only
        patches that exist."""
        patches = sorted((ROOT / "packaging/patches").glob("*/*.patch"))
        self.assertTrue(patches)
        for patch in patches:
            header = patch.read_text().split("\n\n", 1)[0].splitlines()
            fields = dict(line.split(": ", 1) for line in header)
            self.assertEqual(len(fields), len(header), patch.name)
            self.assertTrue(fields.get("From"), patch.name)
            self.assertTrue(fields.get("Subject"), patch.name)
            self.assertIn(fields.get("Forwarded"), ("no", "not-needed"), patch.name)
            if "Backport of" in patch.read_text():
                self.assertTrue(
                    fields.get("Origin", "").startswith("backport, https://"), patch.name
                )
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        named = {
            name
            for entry in lock.values()
            if isinstance(entry, dict)
            for app in entry.values()
            if isinstance(app, dict)
            for names in app.get("patches", {}).values()
            for name in names
        }
        self.assertTrue(named)
        self.assertEqual(
            {name for name in named if not (ROOT / "packaging" / name).is_file()}, set()
        )

    def test_labwc_top_layer_check_is_built_and_run(self):
        """The labwc patch's headless check (a panel, override-redirect windows, the pixel
        under the panel) is built with labwc (never packaged) and run by the release-path
        walk; labwc builds in its own image so the other applications' inputs stay put."""
        check = (ROOT / "packaging/tests/labwc-top-layer-check.sh").read_text()
        for step in ("root-sized", "emulated 640x480 mode", "300x200", "grown to the root"):
            self.assertIn(step, check)
        self.assertIn("echo \"probe=$failures\"", check)
        build = (ROOT / "packaging/tools/build-labwc.sh").read_text()
        for tool in ("labwc-layer-panel", "labwc-or-window", "labwc-top-layer-check"):
            self.assertIn(f'"$out/{tool}"', build)
            self.assertNotIn(f"root/{tool}", build)
        walk = (ROOT / "packaging/tests/release-path.py").read_text()
        self.assertIn('options.cell / "apps/labwc" / tool', walk)
        self.assertIn('elif name == "xfwm4" and family in XVFB:', walk)
        void = self.lock["targets"]["void-i686"]
        self.assertIn("labwc", void["apps"])
        self.assertNotEqual(void["apps_images"]["labwc"], void["apps_image"])
        for target in self.lock["targets"].values():
            for app, image in target.get("apps_images", {}).items():
                self.assertIn(app, target["apps"])
                self.assertRegex(image or "sha256:", r"^sha256:")
        patch = ROOT / "packaging" / self.lock["apps"]["labwc"]["patches"]["0.20.3"][0]
        for text in ("desktop_update_top_layer_visibility", "server.unmanaged_surfaces", "commit"):
            self.assertIn(text, patch.read_text())
        self.assertEqual(self.spec["packages"]["poulsback-labwc"]["license"], "GPL-2.0-only")


if __name__ == "__main__":
    unittest.main()
