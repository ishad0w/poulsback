# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Check the signed Linux inputs and shared Kbuild recipe."""

import ast
import importlib.util
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]

sys.path.insert(0, str(ROOT / "tools"))
import kernel_config  # noqa: E402
import kernel_source  # noqa: E402


class KernelSource(unittest.TestCase):
    def test_a_series_directory_locks_one_release_of_the_series(self):
        """kernel/linux/SERIES/ holds a series' inputs; its source lock alone names the exact
        release (building.md), so a point-release bump changes no path."""
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            with self.assertRaisesRegex(ValueError, "input directory"):
                kernel_source.series_directory("6.1", root)
            lock = root / "kernel/linux/6.1/sources.lock.json"
            lock.parent.mkdir(parents=True)
            for version in (None, "6.18.2", "6.1", "6.10.1"):
                lock.write_text(json.dumps({} if version is None else {"version": version}))
                with self.assertRaisesRegex(ValueError, "not a 6.1 release"):
                    kernel_source.series_directory("6.1", root)
            lock.write_text(json.dumps({"version": "6.1.193"}))
            self.assertEqual(kernel_source.series_directory("6.1", root), root / "kernel/linux/6.1")

    def test_every_series_locks_inputs_that_exist_from_the_oldest_on(self):
        series = kernel_source.all_series()
        self.assertIn(kernel_source.SERIES, series)
        self.assertEqual(series, sorted(series, key=lambda s: [int(n) for n in s.split(".")]))
        for name in series:
            directory = kernel_source.series_directory(name)
            lock = kernel_source.load_lock(directory)
            files = [lock[key] for key in kernel_source.CONFIG_INPUTS]
            files += [lock["signature"]["key"], *(patch["file"] for patch in lock["patches"])]
            for file in files:
                with self.subTest(series=name, file=file):
                    self.assertTrue((directory / file).is_file())

    def test_the_workflow_checks_every_series_that_is_not_packaged(self):
        workflow = (ROOT / ".github/workflows/kernel-series.yml").read_text()
        matrix = json.loads(re.search(r"^ +series: (\[.*\])$", workflow, re.M).group(1))
        self.assertEqual([kernel_source.SERIES, *matrix], kernel_source.all_series())

    def test_locked_digest_rejects_same_size_replacement(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            archive = directory / "source"
            archive.write_bytes(b"original")
            pin = {"name": archive.name, "bytes": 8, "sha256": kernel_source.digest(archive)}
            self.assertEqual(kernel_source.checked_input(directory, pin), archive)
            archive.write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "different SHA-256"):
                kernel_source.checked_input(directory, pin)
            archive.write_bytes(b"short")
            with self.assertRaisesRegex(ValueError, "different size"):
                kernel_source.checked_input(directory, pin)

    def test_patch_application_refuses_an_offset_before_writing(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            source = directory / "source"
            patch = directory / "integration.patch"
            log = directory / "patch.log"
            patch.write_text(
                "--- a/source\n+++ b/source\n@@ -1,3 +1,3 @@\n first\n-old\n+new\n last\n"
            )
            original = "insertion\nfirst\nold\nlast\n"
            source.write_text(original)
            with self.assertRaisesRegex(ValueError, "Patch requires review"):
                kernel_source.apply_patch(patch, directory, log)
            self.assertIn("offset", log.read_text())
            self.assertEqual(source.read_text(), original)
            source.write_text("first\nold\nlast\n")
            kernel_source.apply_patch(patch, directory, log)
            self.assertEqual(source.read_text(), "first\nnew\nlast\n")


class KernelBuild(unittest.TestCase):
    def test_every_work_and_timer_callback_is_a_stack_root(self):
        """A work or timer callback starts on a stack of its own: build-kernel.py bounds it only
        as a STACK_ROOTS entry, so each one the module defines (its own sources and the lines
        the gma500 patch adds) is there."""
        source = ast.parse((ROOT / "tools/build-kernel.py").read_text())
        roots = next(
            ast.literal_eval(node.value)
            for node in source.body
            if isinstance(node, ast.Assign) and node.targets[0].id == "STACK_ROOTS"
        )
        callback = re.compile(
            r"^(\+?)(?:static\s+)?void\s+(\w+)\s*\(\s*struct\s+(?:work_struct|timer_list)"
            r"\s*\*\s*\w*\s*\)\s*$",
            re.M,
        )
        found = set()
        for path in sorted((ROOT / "kernel").rglob("*")):
            if path.suffix in (".c", ".patch"):
                for match in callback.finditer(path.read_text()):
                    if path.suffix == ".c" or match.group(1):
                        found.add(match.group(2))
        self.assertIn("engine_start_work", found)
        self.assertIn("psb_intel_commit_work", found)
        self.assertEqual(sorted(found - set(roots)), [])

    def test_nested_gcc_clones_match_the_stack_usage_name(self):
        symbol = runpy.run_path(str(ROOT / "tools/build-kernel.py"))["kernel_stack_symbol"]
        stack_name = "llist_add.constprop.isra"
        self.assertEqual(symbol("llist_add.constprop.0.isra.0"), stack_name)
        self.assertEqual(symbol(stack_name), stack_name)
        self.assertNotEqual(symbol("llist_add.isra.0.constprop.0"), stack_name)

    def test_stack_roots_replace_the_default_entry_points(self):
        # Object parsing is stubbed: two leaf functions in one object, one given as the root.
        spec = importlib.util.spec_from_file_location(
            "build_kernel_roots", ROOT / "tools/build-kernel.py"
        )
        tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool)
        with tempfile.TemporaryDirectory() as work:
            stage = Path(work)
            (stage / "a.c").write_text("")
            (stage / "a.o").write_bytes(b"object")
            graph = {"entry_one": {"edges": []}, "entry_two": {"edges": []}}
            receipt = {"object": "a.o", **tool.identity(stage / "a.o")}
            symbols = [{"name": name, "binding": 1} for name in graph]
            frames = [
                {
                    "report": "a.su",
                    "location": f"a.c:1:{name}",
                    "qualifier": "static",
                    "bytes": size,
                }
                for name, size in (("entry_one", 96), ("entry_two", 160))
            ]
            policy = {"architecture": "x86_32", "thread_size_bytes": 8192}
            with (
                mock.patch.object(tool, "kernel_stack_calls", return_value=(graph, receipt)),
                mock.patch.object(tool, "kernel_object_function_symbols", return_value=symbols),
            ):
                given = tool.kernel_module_stack_usage(
                    stage, policy, frames, roots=[("a", "entry_two")]
                )
                default = tool.kernel_module_stack_usage(stage, policy, frames)
        self.assertEqual(given["errors"], [])
        self.assertEqual([path["name"] for path in given["paths"]], ["a:entry_two"])
        self.assertEqual(given["max_conservative_su_bytes"], 160)
        self.assertIn("Missing or ambiguous emitted function", default["errors"][0])

    def test_module_selfcheck_is_opt_in(self):
        # Only the argument asks for it; the environment never does.
        tool = runpy.run_path(str(ROOT / "tools/build-kernel.py"))
        with tempfile.TemporaryDirectory() as work:
            for asked, flag in ((None, "0"), (False, "0"), (True, "1")):
                stage = Path(work) / f"stage-{asked}"
                stage.mkdir()
                (stage / "Makefile").write_text("obj-m += poulsback.o\n")
                with mock.patch.dict(os.environ, {"POULSBACK_KERNEL_SELFCHECK": "1"}):
                    tool["stage_module"](stage, (), module_objects="", selfcheck=asked)
                makefile = (stage / "Makefile").read_text()
                self.assertIn(f"-DPOULSBACK_SELFCHECK={flag} ", makefile)
                self.assertEqual(makefile.count("POULSBACK_SELFCHECK"), 1)

    def test_release_builds_never_take_selfcheck_from_the_environment(self):
        # The release packaging and the quality gate stage the module with selfcheck=False, and
        # the release receipt records it.
        calls = {
            "packaging/build.py": ("prepare_sources", 1),
            "tools/quality.py": ("stage_module", 1),
        }
        for path, (name, count) in calls.items():
            tree = ast.parse((ROOT / path).read_text())
            found = [
                node
                for node in ast.walk(tree)
                if isinstance(node, ast.Call)
                and any(
                    isinstance(arg, ast.Attribute)
                    and arg.attr == name
                    and isinstance(arg.value, ast.Name)
                    and arg.value.id == "builder"
                    for arg in [node.func, *node.args]
                )
            ]
            self.assertEqual(len(found), count, path)
            for node in found:
                flags = {k.arg: k.value for k in node.keywords}
                self.assertIn("selfcheck", flags, path)
                self.assertIs(flags["selfcheck"].value, False, path)
        receipt = [
            node
            for node in ast.walk(ast.parse((ROOT / "packaging/build.py").read_text()))
            if isinstance(node, ast.Dict)
            and any(
                isinstance(k, ast.Constant) and k.value == "kernel_selfcheck" for k in node.keys
            )
        ]
        self.assertEqual(len(receipt), 1)

    def test_kbuild_uses_the_config_it_packages_with_an_inherited_override(self):
        release = "6.1.193-poulsback"
        with tempfile.TemporaryDirectory() as scratch:
            tree = Path(scratch)
            series = tree / "series"
            series.mkdir()
            (series / "sources.lock.json").write_text(
                '{"config": "pinned.config", "config_base": "base.config",'
                ' "config_common": "common.fragment", "config_fragment": "pinned.fragment"}'
            )
            base = "".join(
                f"CONFIG_{name}=y\n"
                for name in (
                    "X86_32",
                    "X86_PAE",
                    "HIGHMEM",
                    "BLK_DEV_INITRD",
                    "MODULES",
                    "MODVERSIONS",
                    "MODULE_SIG_ALL",
                )
            )
            (series / "base.config").write_text(base)
            fragment = "CONFIG_DRM_GMA500=m\n" + "".join(
                f"CONFIG_{name}=y\n" for name in kernel_config.KEPT_HARDENING
            )
            (series / "common.fragment").write_text(fragment)
            (series / "pinned.fragment").write_text("")
            # The merged result: kernel_config.py needs it equal to the checked-in one.
            config = series / "pinned.config"
            config.write_text(base + fragment)
            override = tree / "other.config"
            override.write_text("CONFIG_X86_64=y\n")
            stage = tree / "payload"
            for directory in ("arch/x86/boot", "include", "scripts/kconfig"):
                (tree / directory).mkdir(parents=True)
            # Like merge_config.sh -m: the merged files go to $KCONFIG_CONFIG, else .config.
            (tree / "scripts/kconfig/merge_config.sh").write_text(
                'out=${KCONFIG_CONFIG:-.config}\ntest "$1" = -m\ncat "$2" "$3" "$4" > "$out"\n'
            )
            module = stage / "lib/modules" / release / "kernel/drivers/gpu/drm/gma500/poulsback.ko"
            module.parent.mkdir(parents=True)
            for file in (
                tree / "arch/x86/boot/bzImage",
                tree / "System.map",
                tree / "Kconfig",
                tree / "Module.symvers",
                module,
            ):
                file.write_text("stub build output\n")
            config_editor = tree / "scripts/config"
            config_editor.write_text("#!/bin/sh\nexit 0\n")
            config_editor.chmod(0o700)
            (tree / "Makefile").write_text(
                "KCONFIG_CONFIG ?= .config\n"
                ".PHONY: check-config kernelversion olddefconfig kernelrelease bzImage modules modules_install\n"
                "kernelversion olddefconfig kernelrelease bzImage modules modules_install: check-config\n"
                "check-config:\n"
                '\t@test "$(KCONFIG_CONFIG)" = .config || '
                '{ echo "wrong Kconfig: $(KCONFIG_CONFIG)" >&2; exit 1; }\n'
                "kernelversion:\n\t@echo 6.1.193\n"
                f"kernelrelease:\n\t@echo {release}\n"
            )
            result = subprocess.run(
                [
                    "sh",
                    str(ROOT / "packaging/tools/build-kernel.sh"),
                    str(series),
                    release,
                    "1",
                    str(stage),
                    "2026-02-01 00:00:00 UTC",
                ],
                cwd=tree,
                env={
                    **os.environ,
                    "KCONFIG_CONFIG": str(override),
                    "MAKEFLAGS": f"KCONFIG_CONFIG={override}",
                },
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            for installed in (stage / "boot/config", stage / "headers/.config"):
                self.assertEqual(installed.read_bytes(), config.read_bytes())
            self.assertEqual(override.read_text(), "CONFIG_X86_64=y\n")


if __name__ == "__main__":
    unittest.main()
