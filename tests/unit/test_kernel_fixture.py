# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402


import importlib.util
from pathlib import Path
import unittest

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
DEFINE_SHOW_ATTRIBUTE(f);
"""


class Item(unittest.TestCase):
    """item takes the one match, its braces counted outside comments and strings."""

    def test_function_initializer_and_macro_line(self):
        self.assertEqual(
            FIXTURE.item(SOURCE, r"static int f\(", "s"),
            SOURCE[SOURCE.index("static int") : SOURCE.index("static const")],
        )
        self.assertTrue(FIXTURE.item(SOURCE, r"static const int table", "s").endswith("};\n"))
        self.assertEqual(
            FIXTURE.item(SOURCE, r"DEFINE_SHOW_ATTRIBUTE\(f\)", "s"), "DEFINE_SHOW_ATTRIBUTE(f);\n"
        )

    def test_missing_ambiguous_and_unclosed_items_are_refused(self):
        for text in ("", "int f(void)\n{\n}\nint f(void)\n{\n}\n", "int f(void)\n{\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                FIXTURE.item(text, r"int f\(", "s")


if __name__ == "__main__":
    unittest.main()
