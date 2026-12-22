# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The VC-1 VLC generator accepts the checked-in codebooks and refuses broken ones."""

import contextlib
import importlib.util
import io
import shutil
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("vc1_vlc_gen", ROOT / "tools/vc1-vlc-gen.py")
gen = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gen)


class GeneratorTest(unittest.TestCase):
    def test_checked_in_output_is_current(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(gen.main(["--check"]), 0)
        self.assertIn("82 codebooks", out.getvalue())

    def test_codebook_properties(self):
        books = gen.load(gen.DATA)
        self.assertEqual(len(books), 82)
        for book in books:
            codes = book["codes"]
            self.assertTrue(codes, book["name"])
            self.assertTrue(all(0 < n <= gen.MAX_LEN for _, n, _ in codes), book["name"])
            # Every codebook but the two incomplete mid rate AC tables is complete.
            if not book["name"].startswith("ac_mid_rate"):
                self.assertEqual(book["kraft"], 1, book["name"])
        names = [b["name"] for b in books]
        self.assertEqual(len(set(names)), len(names))

    def edited(self, name, edit):
        """Loads the data with one file changed by edit(text) -> text."""
        with tempfile.TemporaryDirectory() as tmp:
            data = Path(tmp)
            for path in gen.DATA.glob("*.vlc"):
                shutil.copy(path, data / path.name)
            path = data / f"{name}.vlc"
            path.write_text(edit(path.read_text()))
            gen.load(data)

    def refused(self, name, edit, message):
        with self.assertRaises(gen.DataError) as caught:
            self.edited(name, edit)
        self.assertIn(message, str(caught.exception))

    def test_prefix_violation(self):
        # TTMB high rate: 8x8 block is "11"; a codeword starting with it collides.
        self.refused(
            "transform",
            lambda t: t.replace("8x4 block both 00\n", "8x4 block both 110\n", 1),
            "prefix",
        )

    def test_wrong_count(self):
        self.refused(
            "transform",
            lambda t: t.replace(
                "ttmb_high ttmb 54 7.1.3.10 16 1", "ttmb_high ttmb 54 7.1.3.10 17 1"
            ),
            "header says 17",
        )

    def test_missing_codeword(self):
        def drop(t):
            t = t.replace("ttmb_high ttmb 54 7.1.3.10 16 1", "ttmb_high ttmb 54 7.1.3.10 15 1")
            return t.replace("8x8 block - 11\n", "", 1)

        self.refused("transform", drop, "keys differ")

    def test_wrong_kraft(self):
        # Lengthening one codeword keeps the code prefix-free but incomplete.
        self.refused(
            "transform",
            lambda t: t.replace("8x4 block both 00\n", "8x4 block both 000\n", 1),
            "Kraft sum",
        )

    def test_bad_line(self):
        self.refused("dc", lambda t: t + "0 0102\n", "expected a codeword line")


if __name__ == "__main__":
    unittest.main()
