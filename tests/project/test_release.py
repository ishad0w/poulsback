# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The module's version: the packages' in the package build, none in any other
(docs/development/building.md#module-version)."""

import ast
from pathlib import Path
import re
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class ModuleVersion(unittest.TestCase):
    def setUp(self):
        self.builder = runpy.run_path(str(ROOT / "tools/build-kernel.py"))

    def makefile(self, release):
        with tempfile.TemporaryDirectory() as scratch:
            stage = Path(scratch)
            (stage / "Makefile").write_text("obj-m += poulsback.o\n")
            self.builder["stage_module"](
                stage, (), module_objects="", selfcheck=False, release=release
            )
            return (stage / "Makefile").read_text()

    def test_staging_adds_the_version_only_when_given(self):
        self.assertNotIn("POULSBACK_RELEASE", self.makefile(None))
        self.assertIn(
            "ccflags-y += -DPOULSBACK_RELEASE='\"0.20261220.3723\"'\n",
            self.makefile("0.20261220.3723"),
        )
        for bad in ("", "local", "0.20261220", "0.20261220.3723_1", "0.20261220.1 '$(y)'"):
            with self.assertRaises(ValueError):
                self.makefile(bad)

    def test_the_module_declares_its_version_once(self):
        declared = [
            path.relative_to(ROOT).as_posix()
            for path in sorted((ROOT / "kernel").rglob("*.c"))
            if path.relative_to(ROOT / "kernel").parts[0] != "linux"
            and re.search(r"^MODULE_VERSION\(POULSBACK_RELEASE\);$", path.read_text(), re.M)
        ]
        self.assertEqual(declared, ["kernel/debug/sgx535_debug.c"])
        self.assertIn("sgx535_debug.o", self.builder["MODULE_OBJECTS"].split())

    def test_the_package_build_passes_the_packages_version(self):
        calls = [
            node
            for node in ast.walk(ast.parse((ROOT / "packaging/build.py").read_text()))
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr == "prepare_sources"
        ]
        self.assertEqual(len(calls), 1)
        flags = {k.arg: ast.unparse(k.value) for k in calls[0].keywords}
        self.assertEqual(flags.get("release"), "versions['release']")

    def test_the_module_gate_builds_without_a_version(self):
        calls = [
            node
            for node in ast.walk(ast.parse((ROOT / "tools/quality.py").read_text()))
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr in ("prepare_sources", "stage_module")
        ]
        self.assertEqual(len(calls), 1)
        self.assertNotIn("release", {k.arg for k in calls[0].keywords})


if __name__ == "__main__":
    unittest.main()
