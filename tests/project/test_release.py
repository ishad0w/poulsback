# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The module's version: the packages' in the package build, the commit in a build by hand, none
in any other (docs/development/building.md#module-version)."""

import ast
import contextlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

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
        for version in ("git-0123abcd", "git-0123abcd-changed"):
            self.assertIn(f"-DPOULSBACK_RELEASE='\"{version}\"'\n", self.makefile(version))
        for bad in ("git-0123abc", "git-0123abcd-dirty", "git-0123abcd\n"):
            with self.assertRaises(ValueError):
                self.makefile(bad)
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

    def test_a_checkout_names_its_commit_and_whether_the_sources_differ(self):
        version = self.builder["checkout_version"]
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve() / "tree"
            (root / "kernel").mkdir(parents=True)
            source, other = root / "kernel/a.c", root / "README.md"
            for path in (source, other):
                path.write_text("one\n")
            (root / ".gitignore").write_text("ignored.c\n")

            # Never the repository of an inherited GIT_DIR: `reset --hard` below.
            outside = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}

            def git(*arguments):
                identity = ("-c", "user.name=test", "-c", "user.email=test@example.invalid")
                return subprocess.run(
                    ["git", *identity, "-c", "commit.gpgsign=false", *arguments],
                    cwd=root,
                    env=outside,
                    check=True,
                    capture_output=True,
                    text=True,
                ).stdout.strip()

            self.assertIsNone(version([source], root=root))
            git("init", "--quiet")
            self.assertIsNone(version([source], root=root))  # no commit yet
            git("add", ".")
            git("commit", "--quiet", "--no-verify", "-m", "one")
            commit = "git-" + git("rev-parse", "HEAD")[:8]
            self.assertEqual(version([source], root=root), commit)
            other.write_text("two\n")
            self.assertEqual(version([source], root=root), commit)
            source.write_text("two\n")
            self.assertEqual(version([source], root=root), commit + "-changed")
            git("add", "kernel/a.c")
            self.assertEqual(version([source], root=root), commit + "-changed")
            git("reset", "--quiet", "--hard")
            for name in ("new.c", "ignored.c"):
                added = root / "kernel" / name
                added.write_text("one\n")
                self.assertEqual(version([source], root=root), commit)
                self.assertEqual(version([source, added], root=root), commit + "-changed")
            with mock.patch.dict(os.environ, GIT_DIR=str(root / "none")):
                self.assertEqual(version([source], root=root), commit)
            # Sources unpacked inside another repository do not take its commit.
            self.assertIsNone(version([source], root=root / "kernel"))
            with mock.patch.object(subprocess, "run", side_effect=FileNotFoundError):
                self.assertIsNone(version([source], root=root))

    def commit_tree(self, root):
        """A repository at ROOT with one committed source; its version and that source."""
        root.mkdir()
        source = root / "a.c"
        source.write_text("one\n")
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        for command in (
            ["init", "--quiet"],
            ["add", "."],
            ["-c", "commit.gpgsign=false", "commit", "--quiet", "--no-verify", "-m", "one"],
        ):
            identity = ("-c", "user.name=test", "-c", "user.email=test@example.invalid")
            subprocess.run(["git", *identity, *command], cwd=root, env=env, check=True)
        head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, env=env, text=True)
        return "git-" + head[:8], source

    def test_a_checkout_of_another_user_has_its_commit(self):
        """Root in a container over a mounted checkout. checkout_version drops GIT_*, so a git
        first in PATH sets git's own test variable for a foreign owner, without the machine's configuration."""
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve() / "tree"
            commit, source = self.commit_tree(root)
            wrapper = root.parent / "bin/git"
            wrapper.parent.mkdir()
            wrapper.write_text(
                "#!/bin/sh\nexport GIT_TEST_ASSUME_DIFFERENT_OWNER=1\n"
                "export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null\n"
                f"exec '{shutil.which('git')}' \"$@\"\n"
            )
            wrapper.chmod(0o755)
            path = f"{wrapper.parent}{os.pathsep}{os.environ['PATH']}"
            with mock.patch.dict(os.environ, PATH=path):
                refused = subprocess.run(["git", "status"], cwd=root, capture_output=True)
                self.assertNotEqual(refused.returncode, 0)
                self.assertEqual(self.builder["checkout_version"]([source], root=root), commit)

    def test_a_path_of_any_bytes_has_its_commit(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve() / os.fsdecode(b"tree-\xff")
            try:
                commit, source = self.commit_tree(root)
            except OSError:
                self.skipTest("this file system takes only UTF-8 names")
            self.assertEqual(self.builder["checkout_version"]([source], root=root), commit)

    def test_only_the_program_gives_the_commit(self):
        main = self.builder["main"]
        report = dict.fromkeys(
            ("status", "kernel_release", "module_version", "modules", "selfcheck")
        )
        for options, found, expected in (
            ([], "git-0123abcd", "git-0123abcd"),
            ([], None, None),
            (["--no-module-version"], "git-0123abcd", None),
        ):
            build = mock.Mock(return_value=report)
            version = mock.Mock(return_value=found)
            argv = ["build-kernel.py", "--inputs", "/in", "--output", "/out", *options]
            with (
                mock.patch.dict(main.__globals__, build_kernel=build, checkout_version=version),
                mock.patch.object(sys, "argv", argv),
                contextlib.redirect_stdout(io.StringIO()),
                contextlib.redirect_stderr(io.StringIO()) as errors,
            ):
                main()
            self.assertEqual(build.call_args.kwargs["module_version"], expected)
            self.assertEqual("has no version" in errors.getvalue(), found is None)
            if options:
                version.assert_not_called()
                continue
            judged = {path.relative_to(ROOT).as_posix() for path in version.call_args.args[0]}
            series = "kernel/linux/" + self.builder["kernel_source"].SERIES
            self.assertLessEqual(
                {
                    "kernel/debug/sgx535_debug.c",
                    f"{series}/gma500.patch",
                    f"{series}/config/i686-pae.config",
                    "tools/build-kernel.py",
                },
                judged,
            )
        for name in ("build_kernel", "prepare_sources", "stage_module"):
            defaults = self.builder[name].__kwdefaults__
            self.assertIsNone(defaults["module_version" if name == "build_kernel" else "release"])

    def test_the_build_stages_and_records_the_version(self):
        build = self.builder["build_kernel"]
        staging = mock.Mock(side_effect=ValueError("staged"))
        with tempfile.TemporaryDirectory() as scratch:
            inputs = Path(scratch).resolve()
            output = inputs.with_name(inputs.name + "-build")
            self.addCleanup(shutil.rmtree, output, ignore_errors=True)
            with (
                mock.patch.dict(
                    build.__globals__,
                    collect_toolchain=lambda *_: {"gcc_target": "i686-linux-gnu"},
                    prepare_sources=staging,
                ),
                self.assertRaisesRegex(ValueError, "staged"),
            ):
                build(inputs, output, 1, module_version="git-0123abcd")
            report = json.loads((output / "report.json").read_text())
        self.assertEqual(staging.call_args.kwargs["release"], "git-0123abcd")
        self.assertEqual(report["module_version"], "git-0123abcd")


if __name__ == "__main__":
    unittest.main()
