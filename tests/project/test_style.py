# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Explicit and staged style selection must dispatch every supported source."""

import contextlib
import errno
import importlib.util
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("poulsback_style", ROOT / "tools/style.py")
STYLE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(STYLE)
PASSED = subprocess.CompletedProcess([], 0)


class SourceStyle(unittest.TestCase):
    def setUp(self):
        self.storage = tempfile.TemporaryDirectory(prefix="poulsback-style-")
        self.addCleanup(self.storage.cleanup)
        self.root = Path(self.storage.name).resolve()
        self.patch = mock.patch.object(STYLE, "ROOT", self.root)
        self.patch.start()
        self.addCleanup(self.patch.stop)

    def source(self, name, raw=b"template<typename T>struct Box{T value;};\n"):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
        return path

    def test_explicit_cpp_suffixes_reach_shared_selection(self):
        paths = [self.source("source" + suffix) for suffix in STYLE.CPP_SUFFIXES]
        paths += [self.source("input" + suffix) for suffix in (".py", ".c", ".h", ".inc")]
        ignored = self.source("README.md", b"# prose\n")
        self.assertEqual(
            STYLE.selected_paths([str(p) for p in paths] + [str(ignored)]), sorted(paths)
        )

    def test_staged_cpp_selection_does_not_discover_unselected_sources(self):
        selected = self.source("src/selected.cpp")
        self.source("src/unselected.cpp")
        vendored = self.source("benchmark/OpenGL/vendor/source.cpp")
        with mock.patch.object(
            STYLE.subprocess,
            "check_output",
            return_value=b"benchmark/OpenGL/vendor/source.cpp\0src/selected.cpp\0",
        ) as git:
            self.assertEqual(STYLE.selected_paths([]), [selected])
        git.assert_called_once_with(
            ["git", "diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z"], cwd=self.root
        )
        with self.assertRaisesRegex(ValueError, "Third-party source keeps its upstream style"):
            STYLE.selected_paths([str(vendored)])

    def test_every_third_party_entry_names_existing_sources(self):
        for entry in STYLE.THIRD_PARTY:
            path = ROOT / entry
            self.assertTrue(path.is_dir() if entry.endswith("/") else path.is_file(), entry)

    def test_tree_selection_takes_every_source_but_the_vendored_ones(self):
        ours = [self.source(name) for name in ("kernel/a.h", "src/b.cc", "tests/c.inc")]
        ours.append(self.source("tools/d.py", b"pass\n"))
        self.source("benchmark/3D/metrics/glxgears.c")
        self.source("benchmark/2D/x11perf/x11perf.c")
        ours.append(self.source("benchmark/3D/metrics/frame_stats.c"))
        self.source("build/generated.c")
        self.source("README.md", b"# prose\n")
        shutil.copyfile(ROOT / "tools/check-project.py", self.root / "tools/check-project.py")
        ours.append(self.root / "tools/check-project.py")
        self.assertEqual(sorted(STYLE.tree_paths()), sorted(ours))

    def test_shell_selection_takes_scripts_by_suffix_shebang_or_directive(self):
        ours = [
            self.source("packaging/a.sh", b"set -e\n"),
            self.source("packaging/hook", b"#!/bin/sh\nset -e\n"),
            self.source("packaging/module", b"#!/usr/bin/env bash\n"),
            self.source("packaging/xsession", b"# A notice.\n# shellcheck shell=sh\n"),
        ]
        self.source("packaging/program", b"#!/usr/bin/env python3\n")
        self.source("packaging/guide.md", b"#!/bin/sh\n")
        self.source("packaging/COPYING", b"The shell, sh, is not a shebang.\n")
        self.source("benchmark/OpenGL/glmark2/run.sh", b"exit\n")
        shutil.copytree(ROOT / "tools", self.root / "tools", ignore=lambda *_: {"pre-commit"})
        ours += [self.root / "tools/ci/check-image.sh"]
        ours.append(self.root / "tools/ci/free-disk.sh")
        self.assertEqual(sorted(STYLE.tree_paths(STYLE.shell_script)), sorted(ours))

    def shellcheck(self, tool):
        output = io.StringIO()
        with (
            mock.patch.object(sys, "argv", ["style.py", "shellcheck", "run.sh"]),
            mock.patch.object(STYLE, "tool", **tool),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(output),
        ):
            STYLE.main()
        return output.getvalue()

    def test_shellcheck_reports_a_planted_finding(self):
        self.source("run.sh", b"#!/bin/sh\ncd $1\n")
        try:
            tool = STYLE.tool("SHELLCHECK")
        except OSError as error:
            self.skipTest(f"this kernel cannot run the pinned ShellCheck: {error}")
        with self.assertRaisesRegex(ValueError, "Style check failed"):
            self.shellcheck({"return_value": tool})

    def test_a_kernel_that_cannot_run_shellcheck_skips_it_by_name(self):
        self.source("run.sh", b"#!/bin/sh\n")
        refused = OSError(errno.ENOEXEC, "Exec format error")
        with mock.patch.object(STYLE.platform, "machine", return_value="i686"):
            self.assertIn("ShellCheck skipped", self.shellcheck({"side_effect": refused}))
        with mock.patch.object(STYLE.platform, "machine", return_value="x86_64"):
            with self.assertRaises(OSError):  # a damaged program, not an old kernel
                self.shellcheck({"side_effect": refused})
        with self.assertRaises(PermissionError):
            self.shellcheck({"side_effect": PermissionError(errno.EACCES, "denied")})

    def actionlint(self, tools, argv=()):
        output = io.StringIO()
        with (
            mock.patch.object(sys, "argv", ["style.py", "actionlint", *argv]),
            mock.patch.object(STYLE, "tool", side_effect=lambda key: tools[key]),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(output),
        ):
            STYLE.main()
        return output.getvalue()

    def test_actionlint_reports_an_old_action_and_a_run_block(self):
        self.source(
            ".github/workflows/w.yml",
            b"on: push\njobs:\n  a:\n    runs-on: ubuntu-latest\n    steps:\n"
            b"      - uses: actions/checkout@v2\n      - run: cd $HOME/x\n",
        )
        try:
            tools = {key: STYLE.tool(key) for key in ("ACTIONLINT", "SHELLCHECK")}
        except (OSError, ValueError) as error:
            self.skipTest(f"no pinned actionlint and ShellCheck here: {error}")
        with self.assertRaisesRegex(ValueError, "Workflow check failed"):
            self.actionlint(tools)
        self.source(
            ".github/workflows/w.yml",
            b"on: push\njobs:\n  a:\n    runs-on: ubuntu-latest\n"
            b"    steps:\n      - run: echo ok\n",
        )
        self.actionlint(tools)

    def test_actionlint_takes_every_workflow_and_skips_run_blocks_without_shellcheck(self):
        workflows = [
            self.source(f".github/workflows/{n}", b"on: push\n") for n in ("b.yaml", "a.yml")
        ]
        self.source(".github/workflows/notes.md", b"# not a workflow\n")
        with mock.patch.object(STYLE.subprocess, "run", return_value=PASSED) as run:
            self.actionlint({"ACTIONLINT": "actionlint", "SHELLCHECK": "sc"})
            tools = {"ACTIONLINT": "actionlint"}
            with mock.patch.object(STYLE, "shellcheck_or_none", return_value=None):
                printed = self.actionlint(tools)
        self.assertEqual(
            run.call_args_list[0].args[0],
            ["actionlint", "-shellcheck", "sc", "-pyflakes", "", *map(str, sorted(workflows))],
        )
        self.assertEqual(run.call_args_list[1].args[0][1:3], ["-shellcheck", ""])
        self.assertIn("run: blocks not checked", printed)
        with self.assertRaises(SystemExit):
            self.actionlint({}, argv=["--all"])

    def test_batches_share_a_directory_and_a_language(self):
        names = ["a/x.c", "a/y.h", "a/z.cpp", "b/w.inc"] + [f"c/{n:02}.c" for n in range(9)]
        paths = [self.root / name for name in names]
        commands = STYLE.clang_format_commands("cf", paths, ["-i"])
        batches = [
            (command[1].rpartition("/")[0], [Path(name).name for name in command[3:]])
            for command in commands
        ]
        prefix = f"--assume-filename={self.root}"
        self.assertEqual(
            batches,
            [
                (f"{prefix}/a", ["x.c", "y.h"]),
                (f"{prefix}/a", ["z.cpp"]),
                (f"{prefix}/b", ["w.inc"]),
                (f"{prefix}/c", [f"{n:02}.c" for n in range(8)]),
                (f"{prefix}/c", ["08.c"]),
            ],
        )

    def test_explicit_cpp_dispatch_keeps_cpp_language_and_check_is_readonly(self):
        selected = self.source("src/requested.cpp")
        original = selected.read_bytes()
        with (
            mock.patch.object(sys, "argv", ["style.py", "format-check", str(selected)]),
            mock.patch.object(STYLE, "tool", return_value="/clang-format") as tool,
            mock.patch.object(STYLE.subprocess, "run", return_value=PASSED) as run,
        ):
            STYLE.main()
        tool.assert_called_once_with("CLANG_FORMAT")
        run.assert_called_once_with(
            [
                "/clang-format",
                "--assume-filename=" + str(selected),
                "--dry-run",
                "--Werror",
                str(selected),
            ],
            cwd=self.root,
        )
        self.assertEqual(selected.read_bytes(), original)

    def test_cpp_headers_and_c_fragments_use_their_existing_language_route(self):
        cpp = self.source("types.hpp")
        fragment = self.source("fragment.inc", b"int value;\n")
        with (
            mock.patch.object(sys, "argv", ["style.py", "format", str(cpp), str(fragment)]),
            mock.patch.object(STYLE, "tool", return_value="/clang-format"),
            mock.patch.object(STYLE.subprocess, "run", return_value=PASSED) as run,
        ):
            STYLE.main()
        self.assertCountEqual(  # the commands run concurrently
            run.call_args_list,
            [
                mock.call(
                    [
                        "/clang-format",
                        "--assume-filename=" + str(fragment.with_suffix(".c")),
                        "-i",
                        str(fragment),
                    ],
                    cwd=self.root,
                ),
                mock.call(
                    ["/clang-format", "--assume-filename=" + str(cpp), "-i", str(cpp)],
                    cwd=self.root,
                ),
            ],
        )

    def test_cpp_lint_reports_strict_build_scope_instead_of_no_sources(self):
        cpp = self.source("input.cc")
        output = io.StringIO()
        with (
            mock.patch.object(sys, "argv", ["style.py", "lint", str(cpp)]),
            mock.patch.object(STYLE, "tool") as tool,
            mock.patch.object(STYLE.subprocess, "run", return_value=PASSED) as run,
            contextlib.redirect_stdout(output),
        ):
            STYLE.main()
        self.assertIn(
            "C/C++ diagnostics belong to the selected strict build/tests", output.getvalue()
        )
        self.assertNotIn("No selected source", output.getvalue())
        tool.assert_not_called()
        run.assert_not_called()

    def test_mixed_python_cpp_check_dispatches_both_tools(self):
        cpp, python = self.source("input.cxx"), self.source("helper.py", b"pass\n")
        with (
            mock.patch.object(sys, "argv", ["style.py", "format-check", str(cpp), str(python)]),
            mock.patch.object(STYLE, "tool", side_effect=["/ruff", "/clang-format"]),
            mock.patch.object(STYLE.subprocess, "run", return_value=PASSED) as run,
        ):
            STYLE.main()
        self.assertCountEqual(  # the commands run concurrently
            run.call_args_list,
            [
                mock.call(
                    ["/ruff", "format", "--no-cache", "--check", "--", str(python)],
                    cwd=self.root,
                ),
                mock.call(
                    ["/ruff", "check", "--no-fix", "--no-cache", "--", str(python)], cwd=self.root
                ),
                mock.call(
                    [
                        "/clang-format",
                        "--assume-filename=" + str(cpp),
                        "--dry-run",
                        "--Werror",
                        str(cpp),
                    ],
                    cwd=self.root,
                ),
            ],
        )

    def test_explicit_cpp_keeps_ordinary_checkout_file_guard(self):
        source = self.source("real.cpp")
        link = self.root / "alias.cpp"
        link.symlink_to(source)
        with self.assertRaisesRegex(ValueError, "ordinary file inside the checkout"):
            STYLE.selected_paths([str(link)])
        with tempfile.TemporaryDirectory() as outside:
            external = Path(outside) / "outside.cpp"
            external.write_text("int value;\n")
            with self.assertRaisesRegex(ValueError, "ordinary file inside the checkout"):
                STYLE.selected_paths([str(external)])

    def test_pinned_formatter_checks_actual_cpp_and_only_requested_file(self):
        selected = self.source("requested.cpp")
        unselected = self.source("benchmark/OpenGL/vendor/unselected.cpp")
        original = unselected.read_bytes()
        shutil.copyfile(ROOT / ".clang-format", self.root / ".clang-format")
        with (
            mock.patch.object(sys, "argv", ["style.py", "format-check", str(selected)]),
            self.assertRaisesRegex(ValueError, "Style check failed"),
        ):
            STYLE.main()
        with mock.patch.object(sys, "argv", ["style.py", "format", str(selected)]):
            STYLE.main()
        with mock.patch.object(sys, "argv", ["style.py", "format-check", str(selected)]):
            STYLE.main()
        self.assertEqual(unselected.read_bytes(), original)
        self.assertIn(b"template <typename T>", selected.read_bytes())


class PinnedTool(unittest.TestCase):
    """A PATH clang-format of another version (the host's 23.1.5) is passed over for the pinned install under
    PB_TOOLS (otherwise the pre-commit hook finds the pinned version only when it is put on PATH by hand)."""

    def setUp(self):
        self.storage = tempfile.TemporaryDirectory(prefix="poulsback-style-pin-")
        self.addCleanup(self.storage.cleanup)
        self.temp = Path(self.storage.name)
        self.path_dir = self.temp / "path"
        self.path_dir.mkdir()

    def fake(self, path, version):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"#!/bin/sh\necho 'clang-format version {version}'\n")
        path.chmod(0o755)
        return path

    def resolve(self, env):
        base = {"PATH": f"{self.path_dir}:/usr/bin:/bin", "PB_TOOLS": str(self.temp / "tools")}
        with mock.patch.dict(os.environ, {**base, **env}, clear=True):
            return STYLE.tool("CLANG_FORMAT")

    def test_a_path_tool_of_another_version_yields_to_the_pinned_install(self):
        self.fake(self.path_dir / "clang-format", "23.1.5")
        pin = self.fake(
            self.temp / "tools/clang-format-23.1.4/clang_format/data/bin/clang-format", "23.1.4"
        )
        self.assertEqual(self.resolve({}), str(pin))

    def test_a_matching_path_tool_is_kept(self):
        on_path = self.fake(self.path_dir / "clang-format", "23.1.4")
        self.fake(
            self.temp / "tools/clang-format-23.1.4/clang_format/data/bin/clang-format", "23.1.4"
        )
        self.assertEqual(self.resolve({}), str(on_path))

    def test_without_a_pinned_install_or_with_an_explicit_choice_the_mismatch_is_refused(self):
        self.fake(self.path_dir / "clang-format", "23.1.5")
        with self.assertRaisesRegex(ValueError, "Expected clang-format 23.1.4; received"):
            self.resolve({})
        self.fake(
            self.temp / "tools/clang-format-23.1.4/clang_format/data/bin/clang-format", "23.1.4"
        )
        with self.assertRaisesRegex(ValueError, "Expected clang-format 23.1.4; received"):
            self.resolve({"CLANG_FORMAT": str(self.path_dir / "clang-format")})


if __name__ == "__main__":
    unittest.main()
