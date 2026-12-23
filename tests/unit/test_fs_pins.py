#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""tools/fs_pins.py: which shaders are pins, their vertex shaders, the fixture's staging and
how a run's exit becomes a hit. The fixture itself runs in make check (gate fs-pins)."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("poulsback_fs_pins_test", ROOT / "tools/fs_pins.py")
fs_pins = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fs_pins)

# A stand-in fixture: exit 1 with a SHADER line for a shader that says "over", else 0.
FIXTURE = """#!/bin/sh
for last; do :; done
if grep -q over "$last"; then echo "SHADER $last: 20 instructions, stated at most 16"; exit 1; fi
echo "SHADER $last: OK"
"""


class FsPinsTests(unittest.TestCase):
    def tree(self, shaders):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "tests/compiler").mkdir(parents=True)
        for name, text in shaders.items():
            (root / "tests/compiler" / name).write_text(text)
        return root

    def test_pins_are_the_shaders_that_state_a_count(self):
        root = self.tree({
            "a.frag": "// instructions-at-most 16\nvoid main() {}\n",
            "b.frag": "// waits-at-most 0\n",
            "c.frag": "// compare-marks 3 5\n",
            "d.frag": "// instructions-at-least 32\n",
            "e.frag": "// 25 instructions before, 14 after\n",
            "f.vert": "// instructions-at-most 1\n",
            "g.vert": "// vertex-instructions-at-most 9\n",
            "g.frag": "void main() {}\n",
        })  # fmt: skip
        self.assertEqual(
            fs_pins.pins(root),
            [f"tests/compiler/{n}" for n in ("a.frag", "b.frag", "c.frag", "d.frag", "g.vert")],
        )

    def test_the_repository_holds_the_pins_its_docs_name(self):
        pinned = fs_pins.pins(ROOT)
        for name in ("fs-fmad-fusion", "fs-fmad-precise", "fs-colour-matrix", "fs-reads-in-flight"):
            self.assertIn(f"tests/compiler/{name}.frag", pinned)
        for name in ("vs-lights", "vs-skin", "vs-skin-limit", "vs-lights-registers"):
            self.assertIn(f"tests/compiler/{name}.vert", pinned)

    def test_vertex_shader_writes_what_the_fragment_reads(self):
        vs = fs_pins.vertex_for(
            "#version 120\nvarying vec4 t;\nvarying vec2 uv[2];\n"
            "void main() { gl_FragColor = gl_TexCoord[1] + t; }\n"
        )
        self.assertTrue(vs.startswith("#version 120\nattribute vec4 p;\n"))
        for line in ("varying vec4 t;", "varying vec2 uv[2];", "t = p;", "uv[0] = vec2(p.x);",
                     "uv[1] = vec2(p.x);", "gl_TexCoord[1] = p * 2.0;", "gl_Position = p;"):  # fmt: skip
            self.assertIn(line, vs)
        self.assertNotIn("gl_TexCoord[0]", vs)

    def test_a_failing_run_is_a_hit_with_its_shader_line(self):
        root = self.tree({
            "ok.frag": "// instructions-at-most 16\n",
            "over.frag": "// instructions-at-most 16 over\n",
            "plain.frag": "over, but no pin\n",
        })  # fmt: skip
        binary = root / "fixture"
        binary.write_text(FIXTURE)
        binary.chmod(0o755)
        hits = fs_pins.run(binary, root, root / "scratch", 2)
        self.assertEqual(
            hits,
            {"tests/compiler/over.frag": "exit 1: SHADER tests/compiler/over.frag: 20 instructions, "
                                         "stated at most 16"},
        )  # fmt: skip
        self.assertIn("attribute vec4 p;", (root / "scratch/ok.vert").read_text())

    def test_a_vertex_pin_runs_itself_with_the_fragment_shader_beside_it(self):
        root = self.tree({
            "v.vert": "// vertex-instructions-at-most 16\n",
            "v.frag": "void main() {}\n",
        })  # fmt: skip
        binary = root / "fixture"
        binary.write_text('#!/bin/sh\necho "VERTEX $4: $*"\nexit 1\n')
        binary.chmod(0o755)
        pair = (
            f"--vertex --rounds {fs_pins.ROUNDS} tests/compiler/v.vert {root}/tests/compiler/v.frag"
        )
        self.assertEqual(
            fs_pins.run(binary, root, root / "scratch", 1),
            {"tests/compiler/v.vert": f"exit 1: VERTEX tests/compiler/v.vert: {pair}"},
        )
        self.assertEqual(list((root / "scratch").iterdir()), [])


if __name__ == "__main__":
    unittest.main()
