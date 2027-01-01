# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The kernel selection (hook and make check) includes exactly the kernel paths and fails closed."""

import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "poulsback_kernel_paths", ROOT / "tools/kernel_paths.py"
)
paths = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(paths)


class KernelSelection(unittest.TestCase):
    def test_kernel_sources_are_kernel_paths(self):
        for path in (
            "kernel/source/poulsback_drv.c",
            "kernel/linux/6.1/config",
            "kernel/gma500/gem.c",
            "kernel/Kbuild",
            "include/uapi/poulsback/poulsback_bo_uapi.h",
            "src/raster/sgx535_engine121.c",
            "tools/build-kernel.py",
            "tools/kernel_source.py",
            "tools/build_targets.py",
            "tools/kernel_config.py",
        ):
            with self.subTest(path=path):
                self.assertTrue(paths.needs_kernel(["docs/development/tests.md", path]))

    def test_documentation_and_userspace_exclude_it(self):
        for path in (
            "docs/development/tests.md",
            "MAP.md",
            "src/xorg/poulsback_dri3.c",
            "tests/unit/test_build_userspace.py",
            "Makefile",
            "quality-debts.txt",
            "tools/quality.py",
            "tools/kernel_paths.py",
            "tools/pre-commit",
            "tools/fetch-kernel.py",
            "packaging/targets/debian/package-kernel.sh",
            "packaging/release.lock.json",
        ):
            with self.subTest(path=path):
                self.assertFalse(paths.needs_kernel([path]))

    def test_unknown_selection_includes_it(self):
        self.assertTrue(paths.needs_kernel(None))
        self.assertTrue(paths.needs_kernel([]))
        with mock.patch.object(paths, "shared_sources", side_effect=OSError("no builder")):
            self.assertTrue(paths.needs_kernel(["docs/development/tests.md"]))

    def test_git_failure_is_unknown(self):
        failed = subprocess.CompletedProcess([], 128, b"", b"")
        with mock.patch.object(paths.subprocess, "run", return_value=failed):
            self.assertIsNone(paths.staged_paths())

    def test_the_list_is_the_decided_set(self):
        self.assertEqual(
            paths.KERNEL_PATHS,
            (
                "kernel/",
                "include/uapi/",
                "tools/build-kernel.py",
                "tools/kernel_source.py",
                "tools/build_targets.py",
                "tools/kernel_config.py",
            ),
        )

    def test_every_listed_path_exists(self):
        for entry in paths.KERNEL_PATHS:
            with self.subTest(entry=entry):
                self.assertTrue((ROOT / entry).exists())

    def test_cli_prints_a_verdict(self):
        done = subprocess.run(
            [sys.executable, "-I", "-B", str(ROOT / "tools/kernel_paths.py"), "staged"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertIn(done.stdout.strip(), ("yes", "no"))

    def test_changed_paths_follow_the_merge_base_with_main(self):
        with tempfile.TemporaryDirectory() as scratch:
            repo = Path(scratch)

            def git(*argv):
                subprocess.run(
                    ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t", *argv],
                    check=True,
                    capture_output=True,
                )

            self.assertIsNone(paths.changed_paths(repo))  # not a checkout
            git("init", "-q", "-b", "main")
            (repo / "docs").mkdir()
            (repo / "docs/a.md").write_text("a\n")
            git("add", ".")
            git("commit", "-q", "-m", "base")
            self.assertEqual(paths.changed_paths(repo), [])
            git("checkout", "-q", "-b", "topic")
            (repo / "docs/a.md").write_text("b\n")
            git("commit", "-q", "-am", "committed")
            (repo / "kernel").mkdir()
            (repo / "kernel/new.c").write_text("int n;\n")
            self.assertEqual(sorted(paths.changed_paths(repo)), ["docs/a.md", "kernel/new.c"])
            git("add", "kernel/new.c")
            (repo / "docs/b.md").write_text("b\n")
            self.assertEqual(
                sorted(paths.changed_paths(repo)), ["docs/a.md", "docs/b.md", "kernel/new.c"]
            )
            self.assertIsNone(paths.changed_paths(repo / "docs"))  # not the top of the checkout
            git("branch", "-q", "-m", "main", "old")
            self.assertIsNone(paths.changed_paths(repo))  # no main to measure against

    def test_make_check_passes_the_selection_and_its_overrides(self):
        def recipe(*argv):
            return subprocess.run(
                ["make", "-n", "--no-print-directory", "INPUTS=/nonexistent", *argv],
                cwd=ROOT,
                capture_output=True,
                text=True,
                env={k: v for k, v in os.environ.items() if not k.startswith("MAKE")},
                check=True,
            ).stdout

        self.assertIn("tools/kernel_paths.py changed", recipe("check-quality"))
        for value in ("yes", "no"):
            with self.subTest(KERNEL=value):
                self.assertIn(f"kernel='{value}'", recipe("check-quality", f"KERNEL={value}"))
        self.assertIn("--kernel full", recipe("check-kernel"))
        self.assertNotIn("--kernel", recipe("check-reach"))

    def test_gates_without_the_kernel_drop_only_its_files(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_quality", ROOT / "tools/quality.py"
        )
        quality = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(quality)
        debt = quality.Debt
        kernel = sorted(quality.BuildLists(ROOT).kernel_staged.values())[0]
        rows = {
            ("static", kernel + ":f"): debt("static", kernel + ":f", 1, "E", "r", 1),
            ("static", "src/xorg/b.c:g"): debt("static", "src/xorg/b.c:g", 1, "E", "r", 2),
        }
        hits = {"static": {kernel + ":f": (1, ""), "src/xorg/b.c:g": (1, "")}}
        hits, rows = quality.without_kernel(ROOT, hits, rows)
        self.assertEqual(list(hits["static"]), ["src/xorg/b.c:g"])
        self.assertEqual([d.subject for d in rows.values()], ["src/xorg/b.c:g"])


if __name__ == "__main__":
    unittest.main()
