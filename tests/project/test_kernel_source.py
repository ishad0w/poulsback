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
from build_targets import ARCHITECTURES  # noqa: E402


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
            for arch in ARCHITECTURES:
                lock = kernel_source.load_lock(directory, arch)
                files = [lock[key] for key in kernel_source.CONFIG_INPUTS if key in lock]
                files.append(lock["signature"]["key"])
                # Resolved configurations: i686's, and that of the series amd64 packages.
                packaged = arch == "i686" or name == kernel_source.SERIES
                self.assertEqual("config" in lock, packaged)
                self.assertEqual("linux_patch" in lock, arch == "x86_64")
                files += [lock["linux_patch"]] if arch == "x86_64" else []
                self.assertEqual(lock["stack_policy"]["architecture"], arch)
                for file in files:
                    with self.subTest(series=name, arch=arch, file=file):
                        self.assertTrue((directory / file).is_file())

    def test_the_workflow_checks_every_series_and_architecture_but_the_packaged_one(self):
        workflow = (ROOT / ".github/workflows/kernel-series.yml").read_text()
        for key, names in (("series", kernel_source.all_series()), ("arch", ARCHITECTURES)):
            matrix = json.loads(re.search(rf"^ +{key}: (\[.*\])$", workflow, re.M).group(1))
            self.assertEqual(matrix, list(names))
        excluded = re.findall(r"^ +exclude:\n((?: +- .*\n)+)", workflow, re.M)
        self.assertEqual(
            [entry.strip() for entry in excluded],
            [f'- {{arch: "i686", series: "{kernel_source.SERIES}"}}'],
        )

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


class KernelBuild(unittest.TestCase):
    def test_nested_gcc_clones_match_the_stack_usage_name(self):
        symbol = runpy.run_path(str(ROOT / "tools/build-kernel.py"))["kernel_stack_symbol"]
        stack_name = "llist_add.constprop.isra"
        self.assertEqual(symbol("llist_add.constprop.0.isra.0"), stack_name)
        self.assertEqual(symbol(stack_name), stack_name)
        self.assertNotEqual(symbol("llist_add.isra.0.constprop.0"), stack_name)

    def test_the_stack_bound_covers_functions_that_nothing_calls(self):
        # Object parsing is stubbed: a callback that only a pointer names, over a helper, and
        # module_init's alias; a trampoline has no frame of its own, and a cold part's jump back
        # is no call. The padding x86_64 names before a function has none either.
        spec = importlib.util.spec_from_file_location(
            "build_kernel_stack", ROOT / "tools/build-kernel.py"
        )
        tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool)
        policy = {"architecture": "i686", "thread_size_bytes": 8192}
        call = {"target": "helper", "relocation": False}
        graph = {
            "callback": {"edges": [call]},
            "helper": {"edges": []},
            "helper.cold": {
                "edges": [{"target": "helper", "instruction": "jmp", "relocation": False}]
            },
            "init_module": {"edges": []},
            "__SCT__tp_func_event": {"edges": []},
            "__pfx_callback": {"edges": []},
        }
        symbols = [
            {"name": name, "binding": binding, "address": (1, address)}
            for name, binding, address in (
                ("callback", 0, 0),
                ("helper", 0, 16),
                ("psb_init", 0, 32),
                ("init_module", 1, 32),
                ("__SCT__tp_func_event", 1, 48),
                ("__pfx_callback", 0, 64),
            )
        ]

        def bound(**sizes):
            frames = [
                {
                    "report": "a.su",
                    "location": f"a.c:1:1:{name}",
                    "qualifier": "static",
                    "bytes": size,
                }
                for name, size in sizes.items()
            ]
            with tempfile.TemporaryDirectory() as work:
                stage = Path(work)
                (stage / "a.c").write_text("")
                (stage / "a.o").write_bytes(b"object")
                receipt = {"object": "a.o", **tool.identity(stage / "a.o")}
                with (
                    mock.patch.object(tool, "kernel_stack_calls", return_value=(graph, receipt)),
                    mock.patch.object(tool, "kernel_object_function_symbols", return_value=symbols),
                ):
                    return tool.kernel_module_stack_usage(stage, policy, frames)

        result = bound(callback=3000, helper=3144, psb_init=100)
        self.assertEqual(result["errors"], [])
        self.assertEqual((result["functions"], result["max_conservative_su_bytes"]), (3, 6144))
        for sizes, path in (
            ({"callback": 3001, "helper": 3144, "psb_init": 100}, "callback > helper"),
            ({"callback": 100, "helper": 100, "psb_init": 6145}, "init_module"),
        ):
            result = bound(**sizes)
            self.assertEqual(result["status"], "FAIL")
            self.assertIn(f"exceeds reserved budget: 6145 > 6144 in {path}", result["errors"][0])
        self.assertIn("Missing", bound(callback=100, helper=100)["errors"][0])

        # Padding holds no call: with one it is a function, whose frame is missing.
        graph["__pfx_callback"]["edges"].append(call)
        sizes = {"callback": 100, "helper": 100, "psb_init": 100}
        self.assertIn("a:__pfx_callback", bound(**sizes)["errors"][0])
        graph["__pfx_callback"]["edges"].clear()

        # A self-call: refused, unless the table bounds it; then each of its frames counts.
        graph["helper"]["edges"].append(
            {"target": "helper", "instruction": "call", "relocation": False}
        )
        sizes = {"callback": 1000, "helper": 1000, "psb_init": 100}
        self.assertIn("Recursive module call path: a:helper", bound(**sizes)["errors"][0])
        with mock.patch.dict(tool.STACK_RECURSION, {"helper": 2}):
            result = bound(**sizes)
        self.assertEqual((result["errors"], result["max_conservative_su_bytes"]), ([], 4000))

    def test_each_architecture_reads_its_own_objects(self):
        """A local call through the section's symbol, which only the relocation resolves, and the
        refusal of the other architecture's object."""
        tool = runpy.run_path(str(ROOT / "tools/build-kernel.py"))
        source = (
            '.section .text.a,"ax"\n.type leaf, @function\nleaf: ret\n.size leaf, .-leaf\n'
            '.section .text.b,"ax"\n.globl entry\n.type entry, @function\n'
            "entry: call .text.a\ncall outside\n{indirect}ret\n.size entry, .-entry\n"
        )
        # The tools of the compiler that builds i686 code, which on another host is a cross compiler.
        x86 = {
            name: subprocess.run(
                ["cc", "-m32", f"-print-prog-name={name}"], capture_output=True, text=True
            ).stdout.strip()
            or name
            for name in ("as", "objdump")
        }
        with tempfile.TemporaryDirectory() as work:
            # A prefixed call, and one through a pointer in memory.
            for arch, flag, pointer in (
                ("i686", "--32", "*pointer"),
                ("x86_64", "--64", "*pointer(%rip)"),
            ):
                text = source.format(indirect=f"cs call prefixed\ncall {pointer}\n")
                path = Path(work) / f"{arch}.o"
                made = subprocess.run(
                    [x86["as"], flag, "-o", str(path), "-"],
                    input=text.encode(),
                    capture_output=True,
                )
                self.assertEqual(
                    made.returncode,
                    0,
                    f"No assembler for {arch}: `cc -m32` names {x86['as']}, which refuses {flag}: "
                    + made.stderr.decode(errors="replace"),
                )
                other = next(name for name in ARCHITECTURES if name != arch)
                with self.subTest(arch=arch):
                    symbols = tool["kernel_object_function_symbols"](path, arch)
                    self.assertEqual(
                        [(symbol["name"], symbol["binding"]) for symbol in symbols],
                        [("leaf", 0), ("entry", 1)],
                    )
                    sections = [symbol["address"][0] for symbol in symbols]
                    self.assertNotEqual(*sections)
                    self.assertEqual([symbol["address"][1] for symbol in symbols], [0, 0])
                    calls, _ = tool["kernel_stack_calls"](
                        path, arch, {**os.environ, "OBJDUMP": x86["objdump"]}
                    )
                    self.assertEqual(
                        [edge["target"] for edge in calls["entry"]["edges"]],
                        ["leaf", "outside", "prefixed", "<unresolved-indirect>"],
                    )
                    with self.assertRaisesRegex(ValueError, f"ordinary {other} relocatable"):
                        tool["kernel_object_function_symbols"](path, other)

    def test_module_selfcheck_is_opt_in(self):
        # Only the argument asks for it; the environment never does.
        tool = runpy.run_path(str(ROOT / "tools/build-kernel.py"))
        with tempfile.TemporaryDirectory() as work:
            for asked, flag in ((None, "0"), (False, "0"), (True, "1")):
                stage = Path(work) / f"stage-{asked}"
                with mock.patch.dict(os.environ, {"POULSBACK_KERNEL_SELFCHECK": "1"}):
                    tool["stage_module"](stage, (), selfcheck=asked)
                makefile = (stage / "build.mk").read_text()
                self.assertEqual(makefile, f"ccflags-y += -DPOULSBACK_SELFCHECK={flag}\n")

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
        for arch, settings in (("i686", ("X86_32", "X86_PAE", "HIGHMEM")), ("x86_64", ("X86_64",))):
            with self.subTest(arch=arch):
                self.build_stub_kernel(arch, settings)

    def build_stub_kernel(self, arch, settings):
        release = "6.1.193-poulsback"
        with tempfile.TemporaryDirectory() as scratch:
            tree = Path(scratch)
            series = tree / "series"
            series.mkdir()
            (series / "sources.lock.json").write_text(
                '{"config": "pinned.config", "config_base": "base.config",'
                ' "config_common": "common.fragment", "config_fragment": "pinned.fragment", "x86_64": {}}'
            )
            base = "".join(
                f"CONFIG_{name}=y\n"
                for name in (
                    *settings,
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
            for directory in ("arch/x86/boot", "include", "scripts/kconfig", "tools/objtool"):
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
                *([tree / "tools/objtool/objtool"] if arch == "x86_64" else []),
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
                    arch,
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
            # What an external module's build runs from the headers.
            objtool = stage / "headers/tools/objtool/objtool"
            self.assertEqual(objtool.is_file(), arch == "x86_64")
            self.assertEqual(override.read_text(), "CONFIG_X86_64=y\n")


if __name__ == "__main__":
    unittest.main()
