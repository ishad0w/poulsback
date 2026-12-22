# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The one release string: constant from include/poulsback_release.h outside packaging, the
release id only in the package build, and the module's MODULE_VERSION
(docs/development/building.md#release-string)."""

import ast
from datetime import datetime, timezone
import importlib.util
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ReleaseString(unittest.TestCase):
    def setUp(self):
        self.tool = load("poulsback_release_under_test", ROOT / "tools/poulsback_release.py")

    def c_release(self, *flags):
        """POULSBACK_RELEASE as C sees it, through the preprocessor."""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "release.c"
            source.write_text('#include "poulsback_release.h"\nrelease POULSBACK_RELEASE\n')
            done = subprocess.run(
                ["cc", "-E", "-P", "-I", str(ROOT / "include"), *flags, str(source)],
                capture_output=True,
                text=True,
                check=True,
            )
        line = done.stdout.split("release ", 1)[1].splitlines()[0]
        return "".join(re.findall(r'"([^"]*)"', line))

    def test_plain_builds_get_the_constant_version_string(self):
        local = self.tool.version() + "+local"
        self.assertRegex(self.tool.version(), r"\A[0-9]+\.[0-9]+\.[0-9]+\Z")
        self.assertEqual(self.tool.release(), local)
        self.assertEqual(self.c_release(), local)
        printed = subprocess.run(
            [sys.executable, "-I", "-B", str(ROOT / "tools/poulsback_release.py")],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        self.assertEqual(printed, local + "\n")

    def test_the_string_follows_only_the_version_line(self):
        header = (ROOT / "include/poulsback_release.h").read_text()
        current = f'#define POULSBACK_VERSION "{self.tool.version()}"'
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "include").mkdir()
            for line, expected in (
                ('#define POULSBACK_VERSION "1.2.3"', "1.2.3+local"),
                ('#define POULSBACK_VERSION "0.10.0"', "0.10.0+local"),
            ):
                (root / "include/poulsback_release.h").write_text(header.replace(current, line))
                self.assertEqual(self.tool.release(root=root), expected)
            for line in (
                '#define POULSBACK_VERSION "1.2"',
                '#define POULSBACK_VERSION "1.2.3-dirty"',
                '#define POULSBACK_VERSION "01.2.3"',
                current + "\n" + current,
            ):
                (root / "include/poulsback_release.h").write_text(header.replace(current, line))
                with self.assertRaises(ValueError):
                    self.tool.release(root=root)

    def test_the_package_build_substitutes_its_release_id(self):
        renderer = load("poulsback_render_under_test", ROOT / "packaging/tools/render-packages.py")
        stamp = datetime(2026, 12, 20, 1, 2, 3, tzinfo=timezone.utc)
        release_id = renderer.versions(stamp, "f2028578" + "0" * 32, "6.1.193")["release_id"]
        packaged = self.tool.version() + "+20261220-f202857-03723"
        self.assertEqual(self.tool.release(release_id), packaged)
        self.assertEqual(self.c_release(f"-DPOULSBACK_BUILD=\"{release_id}\""), packaged)
        for bad in ("", "dirty", "20261220-f202857", "20261220-F202857-03723", "x'y"):
            with self.assertRaises(ValueError):
                self.tool.release(bad)

    def test_staging_adds_the_release_id_only_when_given(self):
        builder = runpy.run_path(str(ROOT / "tools/build-kernel.py"))
        self.assertIn(
            ROOT / "include/poulsback_release.h", list(builder["project_sources"](root=ROOT))
        )
        with tempfile.TemporaryDirectory() as scratch:
            makefiles = []
            for name, build in (("a", None), ("b", None), ("c", "20261220-f202857-03723")):
                stage = Path(scratch) / name
                stage.mkdir()
                (stage / "Makefile").write_text("obj-m += poulsback.o\n")
                builder["stage_module"](
                    stage, (), module_objects="", selfcheck=False, release_build=build
                )
                makefiles.append((stage / "Makefile").read_bytes())
            self.assertEqual(makefiles[0], makefiles[1])
            self.assertNotIn(b"POULSBACK_BUILD", makefiles[0])
            self.assertIn(
                b"ccflags-y += -DPOULSBACK_BUILD='\"20261220-f202857-03723\"'\n", makefiles[2]
            )
            stage = Path(scratch) / "bad"
            stage.mkdir()
            with self.assertRaises(ValueError):
                builder["stage_module"](stage, (), module_objects="", release_build="x '$(y)'")

    def test_the_module_declares_its_version_once(self):
        declared = [
            path.relative_to(ROOT).as_posix()
            for path in sorted((ROOT / "kernel").rglob("*.c"))
            if path.relative_to(ROOT / "kernel").parts[0] != "linux"
            and re.search(r"^MODULE_VERSION\(POULSBACK_RELEASE\);$", path.read_text(), re.M)
        ]
        self.assertEqual(declared, ["kernel/debug/sgx535_debug.c"])
        builder = runpy.run_path(str(ROOT / "tools/build-kernel.py"))
        self.assertIn("sgx535_debug.o", builder["MODULE_OBJECTS"].split())

    def test_only_the_package_build_passes_a_release_id(self):
        tree = ast.parse((ROOT / "packaging/build.py").read_text())
        calls = [
            node
            for node in ast.walk(tree)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr == "prepare_sources"
        ]
        self.assertEqual(len(calls), 1)
        flags = {k.arg: ast.unparse(k.value) for k in calls[0].keywords}
        self.assertEqual(flags.get("release_build"), "release_tool.build(versions['release_id'])")
        text = (ROOT / "tools/quality.py").read_text()
        self.assertNotIn("release_build", text)


if __name__ == "__main__":
    unittest.main()
