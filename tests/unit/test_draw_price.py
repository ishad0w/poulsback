#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""tools/draw_price.py: which instructions of a callgrind dump count, how a kept number is judged and
when nothing is counted. The fixture itself runs in make check-gallium."""

import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("draw_price_test", ROOT / "tools/draw_price.py")
draw_price = importlib.util.module_from_spec(spec)
spec.loader.exec_module(draw_price)

# Callgrind's form: a function's own lines, and after calls= one line for all that the callee took.
DUMP = """version: 1
desc: Trigger: Client Request: plain
positions: line
events: Ir
summary: 1246

ob=/build/tests/poulsback-draw-price
fl=test_draw_price.c
fn=price_plain
10 5
cfn=_mesa_DrawArrays
calls=1 20
11 1241

ob=???
fl=???
fn=_mesa_DrawArrays
0 121
cob=/usr/lib/i386-linux-gnu/libc.so.6
cfn=memcpy
calls=2 1
0 300
cfn=draw
calls=1 5
0 820

fn=draw
0 800
cob=/usr/lib/i386-linux-gnu/libgcc_s.so.1
cfn=__divdi3
calls=1 0
0 20

ob=/usr/lib/i386-linux-gnu/libc.so.6
fl=memcpy.S
fn=memcpy
1 300

ob=/usr/lib/i386-linux-gnu/libgcc_s.so.1
fl=???
fn=__divdi3
0 20

totals: 1246
"""


class DrawPriceTests(unittest.TestCase):
    def test_a_dump_counts_everything_once_but_the_c_library(self):
        self.assertEqual(draw_price.KIND.search(DUMP)[1], "plain")
        self.assertEqual(draw_price.instructions(DUMP), 5 + 121 + 800 + 20)

    def test_a_number_holds_within_the_tolerance_both_ways(self):
        slack = draw_price.TOLERANCE
        for new, good in ((1000, True), (1000 + slack, True), (1000 - slack, True),
                          (1001 + slack, False), (999 - slack, False)):  # fmt: skip
            with self.subTest(new=new):
                lines, held = draw_price.judge({"plain": 1000}, {"plain": new})
                self.assertEqual(held, good)
                self.assertEqual(lines[-1] == f"plain {new}", not good)

    def test_a_kind_that_only_one_side_has_fails(self):
        self.assertFalse(draw_price.judge({"plain": 1000}, {})[1])
        self.assertFalse(draw_price.judge({"plain": 1000}, {"plain": 1000, "other": 900})[1])

    def test_nothing_is_counted_with_another_compiler_or_without_valgrind(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / draw_price.KEPT).parent.mkdir(parents=True)
        (root / draw_price.KEPT).write_text("# numbers\ngcc 12.2.0\nplain 1000\n")

        def report(compiler, valgrind, counts, wanted=""):
            with (
                mock.patch.dict(draw_price.os.environ, {"DRAW_PRICE": wanted}),
                mock.patch.object(draw_price.shutil, "which", return_value=valgrind),
                mock.patch.object(draw_price, "count", return_value=counts),
            ):
                lines, held = draw_price.check(root, None, None, compiler)
            return held, lines[0].startswith("not counted: ")

        high = {"plain": 2000}
        self.assertEqual(report("12.2.0", "/usr/bin/valgrind", high), (False, False))
        self.assertEqual(report("14.2.0", "/usr/bin/valgrind", high), (True, True))
        self.assertEqual(report("12.2.0", None, high), (True, True))
        self.assertEqual(report("12.2.0", "/usr/bin/valgrind", {}), (True, True))
        for compiler, valgrind, counts in (("14.2.0", "/usr/bin/valgrind", high),
                                           ("12.2.0", None, high),
                                           ("12.2.0", "/usr/bin/valgrind", {})):  # fmt: skip
            self.assertEqual(report(compiler, valgrind, counts, "required"), (False, True))

    def test_the_check_image_has_valgrind_and_wants_the_count(self):
        image = (ROOT / "tools/ci/check-image.sh").read_text()
        self.assertRegex(image, r"\bvalgrind\b.*\\?\n")
        self.assertIn("DRAW_PRICE=required", image)

    def test_the_kept_file_and_the_fixture_name_the_same_kinds(self):
        _, numbers = draw_price.kept((ROOT / draw_price.KEPT).read_text())
        fixture = ((ROOT / draw_price.KEPT).parent / "test_draw_price.c").read_text()
        self.assertEqual(set(numbers), set(draw_price.re.findall(r'price\("(\w+)"', fixture)))
        self.assertIn(f"COUNTED = {draw_price.COUNTED},", fixture)


if __name__ == "__main__":
    unittest.main()
