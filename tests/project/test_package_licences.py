# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Every package each target recipe creates installs its licence files, and the copyright
files carry the third-party notices the packaged sources' headers name.
check-candidate.py opens the built packages for the same files."""

import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest

from test_packages import commands


ROOT = Path(__file__).resolve().parents[2]
PACKAGING = ROOT / "packaging"
TARGETS = PACKAGING / "targets"
FILES = PACKAGING / "files"
SPEC = json.loads((PACKAGING / "packages.json").read_text())
APPS = {key: spec for key, spec in SPEC["packages"].items() if "app" in spec}
# A copyright file that points at Debian's GPL copy needs the full text beside it elsewhere.
DEBIAN_GPL = "/usr/share/common-licenses/GPL-2"
NOTICE = re.compile(
    r"(?:Copyright (?:(?:Â?©|\?|\([Cc]\))\s+|(?=\d{4}))|SPDX-FileCopyrightText:\s+)(.+?)\s*$"
)
PERMISSION = re.compile(r"Permission is hereby granted.*?IN THE\s+SOFTWARE\.", re.S)


def function_body(text, name):
    name = re.escape(name)
    match = re.search(r"^%s\(\) \{\n(.*?)^\}$" % name, text, re.M | re.S) or re.search(
        r"^%s\(\) \{ (.*) \}$" % name, text, re.M
    )
    if not match:
        raise AssertionError(f"no function {name}")
    return match.group(1)


def gpl_copyrights():
    return {p.name for p in FILES.glob("copyright-*") if DEBIAN_GPL in p.read_text()}


def installs(text):
    """(source, destination) of every `install` in a shell recipe, outer quotes removed."""
    found = []
    for line in commands(text):
        match = re.match(r'install(?: -m \d+| -[A-Za-z0-9]+)* (.+) ("[^"]+"|\S+)$', line)
        if match:
            sources = match.group(1).strip().strip('"').split('" "')
            found.extend((source, match.group(2).strip('"')) for source in sources)
    return found


def stanzas(path):
    """The DEP-5 paragraphs of a copyright file as {field: value} dicts."""
    result = []
    for paragraph in path.read_text().strip().split("\n\n"):
        fields, key = {}, None
        for line in paragraph.splitlines():
            if line.startswith((" ", "\t")):
                fields[key] += "\n" + line.strip()
            else:
                key, _, value = line.partition(":")
                fields[key] = value.strip()
        result.append(fields)
    return result


def own_stanzas(path):
    """The stanzas for repository sources: `sources` are the names of the stanza's Files, a pattern's
    without those that a stanza names itself."""
    found = [s for s in stanzas(path) if s.get("Files", "*") != "*"]
    named = {name for s in found for name in s["Files"].split() if "*" not in name}
    for stanza in found:
        stanza["sources"] = {
            path.relative_to(ROOT).as_posix()
            for pattern in stanza["Files"].split()
            for path in ROOT.glob(pattern)
            if "*" not in pattern or path.relative_to(ROOT).as_posix() not in named
        }
    return found


def words(text):
    return " ".join(text.split())


def source_notices(path):
    """The copyright holders and permission text of a source file's leading comments."""
    comment = ("#",) if path.suffix in (".py", ".sh") else ("/*", "*", "//")
    head = []
    for line in path.read_text().splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith(comment):
            break
        head.append(re.sub(r"^\s*(?:/\*+|\*/|\*|//|#)\s?", "", line))
    text = "\n".join(head)
    holders = {m.group(1) for line in head if (m := NOTICE.search(line))}
    permission = PERMISSION.search(text)
    return holders, words(permission.group(0)) if permission else None


def third_party_sources():
    """Packaged sources (src/, kernel/) whose header carries a notice other than ours, with the
    copyright file of the package they are built into."""
    found = {}
    for top, copyright_file in (("src", "copyright-poulsback"), ("kernel", "copyright-kernel")):
        for path in sorted((ROOT / top).rglob("*")):
            if not path.is_file() or path.suffix not in (".c", ".h", ".cpp", ".py", ".sh"):
                continue
            holders, _ = source_notices(path)
            if any("poulsback contributors" not in holder for holder in holders):
                found[path.relative_to(ROOT).as_posix()] = copyright_file
    return found


class TestCopyrightStanzas(unittest.TestCase):
    def test_third_party_notices_have_their_stanza(self):
        sources = third_party_sources()
        # The two adapted files this check was written for; others join by their headers.
        self.assertEqual(sources["src/xorg/poulsback_display.c"], "copyright-poulsback")
        self.assertEqual(sources["kernel/display/poulsback_hdmi.c"], "copyright-kernel")
        for name, copyright_file in sources.items():
            with self.subTest(source=name):
                files = [s for s in own_stanzas(FILES / copyright_file) if name in s["sources"]]
                self.assertEqual(len(files), 1, f"{copyright_file} has no stanza for {name}")

    def test_stanzas_match_the_source_headers(self):
        """Each Files stanza naming repository sources carries exactly their headers' holders
        and, when a header has one, its permission text word for word."""
        for copyright_file in FILES.glob("copyright-*"):
            for stanza in own_stanzas(copyright_file):
                with self.subTest(copyright=copyright_file.name, files=stanza["Files"]):
                    self.assertTrue(stanza["sources"], "no such file")
                    notices = [source_notices(ROOT / name) for name in stanza["sources"]]
                    holders = set().union(*(found for found, _ in notices))
                    self.assertEqual(set(stanza["Copyright"].splitlines()), holders)
                    short_name, _, body = stanza["License"].partition("\n")
                    self.assertTrue(short_name)
                    body = "\n".join(line for line in body.splitlines() if line != ".")
                    for permission in {text for _, text in notices if text}:
                        self.assertEqual(words(body), permission)

    def test_bundled_third_party_licences(self):
        """Licences of upstream files inside the binaries, besides the package's main one: each
        has a License paragraph with its text."""
        for copyright_file, names in (
            (
                "poulsback",
                ("SGI-B-2.0", "BSD-3-Clause", "BSD-2-Clause", "HPND-sell-variant", "ICU"),
            ),
            ("mpv", ("BSD-3-Clause", "ISC", "MIT")),
            ("labwc", ("MIT", "MIT-next-paragraph", "HPND-sell-variant", "LGPL-2+")),
        ):
            texts = {}
            for stanza in stanzas(FILES / f"copyright-{copyright_file}"):
                name, _, body = stanza.get("License", "").partition("\n")
                texts[name] = texts.get(name, "") + body
            for name in names:
                with self.subTest(copyright=copyright_file, licence=name):
                    self.assertIn("Copyright", texts.get(name, ""))
                    self.assertRegex(words(texts[name]), "[Pp]ermi(ssion|tted)|free software")


class TestRecipesInstallLicences(unittest.TestCase):
    """Static: every package a target recipe creates installs /usr/share/licenses/<name>
    (Debian: debpkg's /usr/share/doc/<name>/copyright), with the GPL text beside the GPL ones."""

    def test_debian_every_package_has_a_copyright(self):
        debpkg = (PACKAGING / "tools/debpkg.py").read_text()
        self.assertIn("def build(root, output, *, copyright_file,", debpkg)
        self.assertIn('"--copyright", required=True', debpkg)

    def test_app_builds_install_licences(self):
        """The replacement applications' roots, which every non-Debian target packages whole."""
        for key, spec in APPS.items():
            with self.subTest(app=spec["app"]):
                recipe = (PACKAGING / f"tools/build-{spec['app']}.sh").read_text()
                done = installs(recipe)
                licences = f"$out/root/usr/share/licenses/{key}"
                self.assertIn(f"{licences}/copyright", [d for _, d in done])
                if f"copyright-{spec['app']}" in gpl_copyrights():
                    gpl = [s for s, d in done if d == f"{licences}/GPL-2"]
                    self.assertEqual(len(gpl), 1)
                    self.assertTrue(gpl[0].endswith(f"/LICENSES/{spec['license']}.txt"))
                self.assertFalse(
                    any(p.startswith("usr/share/licenses") for p in spec.get("apk_drop", []))
                )

    def check_app_loop(self, text, root):
        """A recipe's application packages copy the app build's root whole."""
        self.assertIn("/apps/*; do", text)
        self.assertIn(root, "\n".join(commands(text)))

    def test_void(self):
        stack = (TARGETS / "void/package-stack.sh").read_text()
        body = function_body(stack, "create_package")
        self.assertIn(
            'install -Dm644 "$copyright" "$stage/$dir/usr/share/licenses/$name/copyright"', body
        )
        # Each create_package's notices: the XLibre ones its build combined, ours otherwise.
        copyright = None
        names = []
        for line in commands(stack):
            if line.startswith("copyright="):
                copyright = line.removeprefix("copyright=")
            elif line.startswith("create_package "):
                name = line.split()[1].strip('"')
                names.append(name)
                expected = (
                    f"/usr/share/licenses/{name}/copyright"
                    if name.startswith("xlibre-")
                    else "/files/copyright-poulsback"
                )
                self.assertTrue(copyright.endswith(expected), (name, copyright))
        self.assertGreaterEqual(len(names), 12)
        # The only other xbps-create is the applications loop over the app builds' roots.
        outside = stack.replace(body, "")
        self.assertEqual(outside.count("xbps-create"), 1)
        self.check_app_loop(stack, 'cp -a "$built/root" "$stage/app-$app"')

        kernel = (TARGETS / "void/package-kernel.sh").read_text()
        done = installs(kernel)
        created = [line for line in commands(kernel) if line.startswith("xbps-create ")]
        self.assertEqual(len(created), 3)
        gpl = gpl_copyrights()
        for line in created:
            name = re.search(r'-n "([^"$]+)-\$version"', line).group(1)
            root = line.split()[-1].strip('"')
            with self.subTest(package=name):
                licences = f"{root}/usr/share/licenses/{name}"
                sources = [s for s, d in done if d == f"{licences}/copyright"]
                self.assertEqual(len(sources), 1)
                if Path(sources[0]).name in gpl:
                    self.assertIn(f"{licences}/GPL-2", [d for _, d in done])

    def test_alpine(self):
        template = (TARGETS / "alpine/APKBUILD.in").read_text()
        helper = function_body(template, "_licence")
        self.assertIn('"$1/usr/share/licenses/$2/copyright"', helper)
        self.assertIn('"$1/usr/share/licenses/$2/GPL-2"', helper)
        payload = {
            Path(s).name
            for s, d in installs((TARGETS / "alpine/package-stack.sh").read_text())
            if d.startswith("$output/payload")
        }
        gpl = gpl_copyrights()
        subpackages = re.search(r'^subpackages="([^"]+)"', template, re.M).group(1).split()
        functions = {"package": ('"$pkgdir" "$pkgname"', None)}
        functions |= {p.split(":")[1]: ('"$subpkgdir" "$subpkgname"', p) for p in subpackages}
        self.assertGreaterEqual(len(functions), 11)
        for function, (arguments, subpackage) in functions.items():
            with self.subTest(package=subpackage or "poulsback"):
                call = re.search(
                    r"^\s*_licence %s ([^\s;]+)(?: ([^\s;]+))?;?$" % re.escape(arguments),
                    function_body(template, function),
                    re.M,
                )
                self.assertIsNotNone(call)
                self.assertIn(call.group(1), payload)
                if call.group(1) in gpl:
                    self.assertEqual(call.group(2), "GPL-2")
        stack = (TARGETS / "alpine/package-stack.sh").read_text()
        self.assertIn(
            'install -m644 "$recipe/../../../LICENSES/GPL-2.0-only.txt" "$output/payload/GPL-2"',
            commands(stack),
        )
        self.check_app_loop(stack, 'cp -a "$built/root/." "\\$pkgdir/"')

        xlibre = (TARGETS / "alpine/xlibre.APKBUILD").read_text()
        functions = {"package": ("$pkgdir", "$pkgname")}
        for subpackage in re.search(r'^subpackages="([^"]+)"', xlibre, re.M).group(1).split():
            functions[subpackage.split(":")[1]] = ("$subpkgdir", "$subpkgname")
        for function, (directory, name) in functions.items():
            with self.subTest(xlibre=function):
                destinations = [d for _, d in installs(function_body(xlibre, function))]
                self.assertIn(f"{directory}/usr/share/licenses/{name}/copyright", destinations)

    def test_xlibre_build_combines_the_notices(self):
        """build-xlibre.sh writes copyright-xlibre plus the upstream COPYING for both packages;
        Debian's packages take these files."""
        text = (PACKAGING / "tools/build-xlibre.sh").read_text()
        combine = "{ cat \"$files/copyright-xlibre\"; sed 's/^/ /; s/^ $/ ./'"
        self.assertIn(combine, text)
        for part in ("server:xlibre-xserver", "input:xlibre-xf86-input-libinput"):
            self.assertIn(part, text)
        debian = commands((TARGETS / "debian/build-xlibre.sh").read_text())
        licences = "usr/share/licenses"
        for line in (
            f"server_notices=$dest/{licences}/xlibre-xserver/copyright",
            f"input_notices=$build/input/{licences}/xlibre-xf86-input-libinput/copyright",
            '$debpkg "$root" "$out/debs" --copyright "$server_notices"',
            '$debpkg "$droot" "$out/debs" --copyright "$server_notices"',
            '$debpkg "$iroot" "$out/debs" --copyright "$input_notices"',
        ):
            self.assertIn(line, debian)

    def test_gentoo(self):
        stack = (TARGETS / "gentoo/package-stack.sh").read_text()
        done = installs(stack)
        gpl = gpl_copyrights()
        ebuilds = re.findall(r'--output "\$overlay/[^/]+/([^/]+)/\1-\$[a-z_]+\.ebuild"', stack)
        self.assertEqual(sorted(ebuilds), ["poulsback-bin", "poulsback-kernel-bin"])
        for name in ebuilds:
            with self.subTest(package=name):
                copyright = [
                    (s, d)
                    for s, d in done
                    if re.search(r"/usr/share/licenses/%s-\$[a-z_]+/copyright$" % name, d)
                ]
                self.assertEqual(len(copyright), 1)
                source, destination = copyright[0]
                if Path(source).name in gpl:
                    beside = destination.removesuffix("copyright") + "GPL-2"
                    self.assertIn(beside, [d for _, d in done])
        # The applications' distfiles are the app builds' roots.
        self.check_app_loop(stack, '-C "$built/root" -cJf')


@unittest.skipUnless(shutil.which("dpkg-deb"), "dpkg-deb is not installed")
class TestCandidateLicenceCheck(unittest.TestCase):
    """check-candidate.py check_licences on synthetic packages."""

    def setUp(self):
        path = PACKAGING / "tests/check-candidate.py"
        spec = importlib.util.spec_from_file_location("poulsback_check_candidate", path)
        self.check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.check)
        self.work = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.work)

    def deb(self, name, files):
        root = self.work / f"root-{name}"
        for path, data in files.items():
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text(data)
        (root / "DEBIAN").mkdir(parents=True)
        (root / "DEBIAN/control").write_text(
            f"Package: {name}\nVersion: 1\nArchitecture: all\nMaintainer: t <t@t>\nDescription: t\n"
        )
        deb = self.work / f"{name}.deb"
        subprocess.run(["dpkg-deb", "-b", "-Zgzip", root, deb], check=True, capture_output=True)
        return deb

    def run_check(self, form, packages):
        scan = self.work / "scan"
        shutil.rmtree(scan, ignore_errors=True)
        scan.mkdir()
        return self.check.check_licences(form, self.work, packages, scan)

    def test_debian(self):
        good = self.deb("good", {"usr/share/doc/good/copyright": "notices\n"})
        bad = self.deb("bad", {"usr/lib/x.so": "x"})
        self.assertEqual(self.run_check("deb", {good: {"Package": "good"}}), ["good"])
        with self.assertRaisesRegex(ValueError, "bad.deb: no usr/share/doc/bad/copyright"):
            self.run_check("deb", {good: {"Package": "good"}, bad: {"Package": "bad"}})

    def distfile(self, name, files):
        (self.work / "distfiles/1").mkdir(parents=True, exist_ok=True)
        with tarfile.open(self.work / f"distfiles/1/{name}", "w:xz") as tar:
            for path, data in files.items():
                source = self.work / "member"
                source.write_text(data)
                tar.add(source, arcname=path)

    def test_gentoo_needs_the_gpl_text_beside(self):
        gpl = (ROOT / "LICENSES/GPL-2.0-only.txt").read_text()
        kernel = self.work / "overlay/sys-kernel/poulsback-kernel-bin/poulsback-kernel-bin-1.ebuild"
        app = self.work / "overlay/media-video/mpv/mpv-0.40_p1.ebuild"
        stack = self.work / "overlay/x11-drivers/poulsback-bin/poulsback-bin-1.ebuild"
        packages = {
            kernel: {"Package": "poulsback-kernel-bin", "Version": "1"},
            app: {"Package": "mpv", "Version": "0.40_p1"},
            stack: {"Package": "poulsback-bin", "Version": "1"},
        }
        notice = f"copyright\n{DEBIAN_GPL}\n"
        self.distfile(
            "poulsback-kernel-bin-1.tar.xz",
            {
                "usr/share/licenses/poulsback-kernel-bin-1/copyright": notice,
                "usr/share/licenses/poulsback-kernel-bin-1/GPL-2": gpl,
            },
        )
        self.distfile(
            "mpv-0.40_p1-poulsback.tar.xz",
            {
                "usr/share/licenses/poulsback-mpv/copyright": notice,
                "usr/share/licenses/poulsback-mpv/GPL-2": gpl,
            },
        )
        self.distfile(
            "poulsback-bin-1.tar.xz",
            {
                "rootfs/usr/share/licenses/poulsback-bin-1/copyright": "MIT\n",
            },
        )
        names = ["mpv", "poulsback-bin", "poulsback-kernel-bin"]
        self.assertEqual(self.run_check("gentoo", packages), names)
        self.distfile(
            "mpv-0.40_p1-poulsback.tar.xz",
            {
                "usr/share/licenses/poulsback-mpv/copyright": notice,
            },
        )
        with self.assertRaisesRegex(ValueError, "no GPL-2 text beside"):
            self.run_check("gentoo", packages)


if __name__ == "__main__":
    unittest.main()
