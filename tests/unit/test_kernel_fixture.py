# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402


import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "kernel_fixture", Path(__file__).resolve().parents[2] / "tools/kernel_fixture.py"
)
FIXTURE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(FIXTURE)

SOURCE = """/* int f(void) { in a comment */
static int f(void)
{
\tconst char *s = "}{";
\tif (s[0] == '}')
\t\treturn 1; // }
\treturn 0;
}
static const int table[2] = {
\t1, 2,
};
"""


class Item(unittest.TestCase):
    """item takes the one match, its braces counted outside comments and strings."""

    def test_function_and_initializer(self):
        self.assertEqual(
            FIXTURE.item(SOURCE, r"static int f\(", "s"),
            SOURCE[SOURCE.index("static int") : SOURCE.index("static const")],
        )
        self.assertTrue(FIXTURE.item(SOURCE, r"static const int table", "s").endswith("};\n"))

    def test_missing_ambiguous_and_unclosed_items_are_refused(self):
        for text in ("", "int f(void)\n{\n}\nint f(void)\n{\n}\n", "int f(void)\n{\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                FIXTURE.item(text, r"int f\(", "s")


class Includes(unittest.TestCase):
    def test_only_the_include_lines_are_emptied(self):
        text = '#include <linux/io.h>\n#ifdef A\n#  include "a.h"\n#endif\n/* #include */ int a;\n'
        self.assertEqual(
            FIXTURE.without_includes(text), "\n#ifdef A\n\n#endif\n/* #include */ int a;\n"
        )


class Command(unittest.TestCase):
    """command names a time limit and a failure apart, and the limit follows the host's scale."""

    def run_command(self, script, seconds, scale):
        with (
            tempfile.TemporaryDirectory(prefix="poulsback-fixture-") as directory,
            mock.patch.object(FIXTURE, "COMMAND_SECONDS", seconds),
            mock.patch.dict(os.environ, {"POULSBACK_CPU_TIME_SCALE": scale}),
        ):
            path = Path(directory)
            try:
                FIXTURE.command([sys.executable, "-I", "-c", script], path, "step")
            except RuntimeError as error:
                return str(error), json.loads((path / "step.json").read_text())
            return "", json.loads((path / "step.json").read_text())

    def test_a_slow_command_times_out_by_name(self):
        message, row = self.run_command("import time; time.sleep(60)", 0.25, "2")
        self.assertEqual(message, "Source check timed out after 0.5 s: step")
        self.assertTrue(row["timeout"])

    def test_the_limit_follows_the_scale(self):
        message, row = self.run_command("import time; time.sleep(0.2)", 0.01, "6000")
        self.assertEqual(message, "")
        self.assertFalse(row["timeout"])

    def test_a_failure_is_no_time_limit(self):
        message, row = self.run_command("raise SystemExit(3)", 60, "1")
        self.assertEqual(message, "Failed source check: step")
        self.assertEqual((row["returncode"], row["timeout"]), (3, False))


if __name__ == "__main__":
    unittest.main()
