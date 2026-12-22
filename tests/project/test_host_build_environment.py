# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Object reuse follows the variables the compiler reads."""

import importlib.util
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "host_environment_builder", ROOT / "tools/build-userspace.py"
)
BUILDER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILDER)


class CompilerEnvironment(unittest.TestCase):
    def test_real_object_reuse_ignores_only_variables_the_compiler_does_not_read(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "unit.c"
            source.write_text("#include <choice.h>\nint value(void) { return CHOICE; }\n")
            for name, value in (("first", 11), ("second", 22)):
                (root / name).mkdir()
                (root / name / "choice.h").write_text(f"#define CHOICE {value}\n")
            compiler = shutil.which("cc")
            self.assertIsNotNone(compiler, "A real C compiler is required")

            def build(index, **variables):
                run = root / f"run-{index}"
                run.mkdir()
                report = {
                    "commands": [],
                    "objects": [],
                    "phase_seconds": {},
                    "gcc_toolchain": {"files": []},
                }
                environment = {"PATH": os.defpath, "LANG": "C", "CPATH": str(root / "first")}
                environment.update(variables)
                with patch.dict(os.environ, environment, clear=True):
                    command = BUILDER.CommandRunner(run, report, lambda: None, cwd=ROOT)
                graph = BUILDER.ObjectGraph(root, run, [compiler], "test compiler", command, report)
                obj = graph.object(source, ["-O2"], "strict")
                return obj, report, command.environment

            first, a, env = build(
                1, INVOCATION_ID="a", SESSION_ID="session-a", SHLVL="1", _="shell-a"
            )
            second, b, _ = build(
                2, INVOCATION_ID="b", SESSION_ID="session-b", SHLVL="9", _="shell-b"
            )
            self.assertEqual(first, second)
            self.assertFalse(a["objects"][0]["reused"])
            self.assertTrue(b["objects"][0]["reused"])
            self.assertFalse(any(item["phase"] == "compile" for item in b["commands"]))
            self.assertEqual(env["CPATH"], str(root / "first"))

            # A real compiler search input must retain both its effect and its cache identity.
            third, c, changed = build(3, CPATH=str(root / "second"))
            self.assertNotEqual(changed["CPATH"], env["CPATH"])
            self.assertFalse(c["objects"][0]["reused"])
            self.assertNotEqual(first.read_bytes(), third.read_bytes())
            fourth, d, changed = build(4, SOURCE_DATE_EPOCH="123456789")
            self.assertNotEqual(first, fourth)
            self.assertFalse(d["objects"][0]["reused"])
            self.assertEqual(changed["SOURCE_DATE_EPOCH"], "123456789")
            self.assertNotEqual(
                a["object_toolchain"]["environment_sha256"],
                d["object_toolchain"]["environment_sha256"],
            )


if __name__ == "__main__":
    unittest.main()
