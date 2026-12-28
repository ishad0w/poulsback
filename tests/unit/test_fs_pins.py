#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""tools/fs_pins.py: which shaders run, their vertex shaders, the fixture's staging and
how a run's exit becomes a hit. The fixture itself runs in make check (gate fs-pins)."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("poulsback_fs_pins_test", ROOT / "tools/fs_pins.py")
fs_pins = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fs_pins)

# The stand-ins' answer to --checks.
OWN_CHECKS = '[ "$1" = --checks ] && { echo "CHECKS: OK"; exit 0; }\n'
# A stand-in fixture: exit 1 with a SHADER line for a shader that says "over", else 0, also for one it
# refuses.
FIXTURE = (
    f"#!/bin/sh\n{OWN_CHECKS}"
    + """\
for last; do :; done
if grep -q over "$last"; then echo "SHADER $last: 20 instructions, stated at most 16"; exit 1; fi
if grep -q "invalid$" "$last"; then echo "SHADER $last: GLSL compile failed: 0:1"; exit 0; fi
if grep -q "unnamed$" "$last"; then echo "SHADER $last: REFUSED adapter: "; exit 0; fi
if grep -q "refuse$" "$last"; then echo "SHADER $last: REFUSED adapter: control flow"; exit 0; fi
echo "SHADER $last: OK"
"""
)


class FsPinsTests(unittest.TestCase):
    def tree(self, shaders):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "tests/compiler").mkdir(parents=True)
        for name, text in shaders.items():
            (root / "tests/compiler" / name).write_text(text)
        return root

    def test_every_shader_is_run(self):
        root = self.tree({
            "a.frag": "// instructions-at-most 16\nvoid main() {}\n",
            "b.frag": "void main() {}\n",
            "g.vert": "// vertex-instructions-at-most 9\n",
            "g.frag": "void main() {}\n",
            "h.vert": "// refused-as registers\n",
            "h.frag": "void main() {}\n",
        })  # fmt: skip
        self.assertEqual(
            fs_pins.pins(root),
            [
                f"tests/compiler/{n}"
                for n in ("a.frag", "b.frag", "g.frag", "h.frag", "g.vert", "h.vert")
            ],
        )

    def test_the_repository_runs_all_its_shaders(self):
        shaders = {p.name for p in (ROOT / "tests/compiler").iterdir()}
        self.assertEqual({Path(p).name for p in fs_pins.pins(ROOT)}, shaders)
        for name in sorted(n for n in shaders if n.endswith(".vert")):
            self.assertIn(name.replace(".vert", ".frag"), shaders)

    def test_the_repository_holds_the_counts_its_docs_name(self):
        for name, stated in {
            "fs-fmad-fusion.frag": ["instructions-at-most"],
            "fs-fmad-precise.frag": ["instructions-at-least"],
            "fs-colour-matrix.frag": ["instructions-at-most", "waits-at-most"],
            "fs-reads-in-flight.frag": ["waits-at-most"],
            "fs-uniforms-reserved.frag": ["reserved-constants"],
            "vs-lights.vert": ["vertex-instructions-at-most"],
            "vs-skin.vert": ["vertex-instructions-at-most"],
            "vs-skin-limit.vert": ["vertex-instructions-at-most"],
            "vs-lights-registers.vert": ["vertex-instructions-at-most"],
            "vs-texture-fetched.vert": ["vertex-fetches-at-least"],
        }.items():
            with self.subTest(name=name):
                self.assertEqual(fs_pins.statements(ROOT / "tests/compiler" / name)[0], stated)

    def test_the_repository_misstates_nothing(self):
        for name in fs_pins.pins(ROOT):
            self.assertEqual(fs_pins.statements(ROOT / name)[1], [], name)

    def test_what_only_looks_like_a_statement_is_a_hit(self):
        good = {
            "a.frag": "// instructions-at-most 16. waits-at-most 0, compare-marks 3 5\n"
            "// reserved-constants 32\n",
            "b.frag": "// a number of at most 2, refused as phis\n",
            "c.frag": "// refused-as more than 10 varyings\n",
            "d.vert": "// vertex-instructions-at-most 9\n// vertex-fetches-at-least 1\n",
        }
        bad = [
            "instruction-at-most 1", "instructions-at-most: 1", "instructions-at-most",
            "instructions-at-most  1", "instructions-at-most\n// 1", "instructions-at-most 1,000",
            "instructions-at-most 1x", "Instructions-at-most 1", "instructions_at_most 1",
            "wait-at-most 1", "compare-marks 3", "compare-mark 3 5", "refused-as: phis",
            "refuse-as phis", "vertex-instructions-at-most 1", "vertex-fetches-at-least 1",
            "waits-at-most 1 waits-at-most 0", "reserved-constant 32", "reserve-constants 32",
            "reserved_constants 32", "reserved-constants: 32", "reserved-constants",
        ]  # fmt: skip
        shaders = good | {f"x{k}.frag": f"// {text}\n" for k, text in enumerate(bad)}
        root = self.tree(shaders | {"y.vert": "// instructions-at-most 1\n"})
        wrong = {
            name
            for name in [*shaders, "y.vert"]
            if fs_pins.statements(root / "tests/compiler" / name)[1]
        }
        self.assertEqual(wrong, {f"x{k}.frag" for k in range(len(bad))} | {"y.vert"})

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
            "refused.frag": "// refuse\n",
            "stated.frag": "// refuse\n// refused-as control flow\n",
            "wrong.frag": "// refuse\n// refused-as phis\n",
            "admitted.frag": "// refused-as phis\n",
            "invalid.frag": "// invalid\n",
            "unnamed.frag": "// unnamed\n",
            "misstated.frag": "// instructions-at-most: 16\n",
        })  # fmt: skip
        binary = root / "fixture"
        binary.write_text(FIXTURE)
        binary.chmod(0o755)
        hits = fs_pins.run(binary, root, root / "scratch", 2, integers=0)
        self.assertEqual(
            hits,
            {"tests/compiler/over.frag": "exit 1: SHADER tests/compiler/over.frag: 20 instructions, "
                                         "stated at most 16",
             "tests/compiler/refused.frag": "exit 0: SHADER tests/compiler/refused.frag: REFUSED "
                                            "adapter: control flow",
             "tests/compiler/wrong.frag": "not refused as 'phis'",
             "tests/compiler/admitted.frag": "not refused as 'phis'",
             "tests/compiler/invalid.frag": "exit 0: SHADER tests/compiler/invalid.frag: GLSL "
                                            "compile failed: 0:1",
             "tests/compiler/unnamed.frag": "exit 0: SHADER tests/compiler/unnamed.frag: REFUSED "
                                            "adapter:",
             "tests/compiler/misstated.frag": "misstated: instructions-at-most"},
        )  # fmt: skip
        self.assertIn("attribute vec4 p;", (root / "scratch/ok.vert").read_text())

    def test_a_vertex_pin_runs_itself_with_the_fragment_shader_beside_it(self):
        root = self.tree({
            "v.vert": "// vertex-instructions-at-most 16\n",
            "v.frag": "void main() {}\n",
        })  # fmt: skip
        binary = root / "fixture"
        binary.write_text(
            f'#!/bin/sh\n{OWN_CHECKS}'
            '[ "$1" = --vertex ] || { echo "SHADER v: OK"; exit 0; }\necho "VERTEX $4: $*"\nexit 1\n'
        )
        binary.chmod(0o755)
        pair = (
            f"--vertex --rounds {fs_pins.ROUNDS} tests/compiler/v.vert {root}/tests/compiler/v.frag"
        )
        self.assertEqual(
            fs_pins.run(binary, root, root / "scratch", 1, integers=0),
            {"tests/compiler/v.vert": f"exit 1: VERTEX tests/compiler/v.vert: {pair}"},
        )
        self.assertEqual([p.name for p in (root / "scratch").iterdir()], ["v.vert"])

    def test_random_integers_run_through_both_stages(self):
        root = self.tree({})
        binary = root / "fixture"
        binary.write_text(
            f'#!/bin/sh\n{OWN_CHECKS}'
            '[ "$1" = --vertex ] && { echo "VERTEX $4: OK"; exit 0; }\n'
            'echo "SHADER $4: DIFF round 1"\nexit 1\n'
        )
        binary.chmod(0o755)
        hits = fs_pins.run(binary, root, root / "scratch", 2, integers=3)
        self.assertEqual(set(hits), {f"integers-{seed}.frag" for seed in range(3)})
        pair = tuple((root / f"scratch/integers-2{suffix}").read_text() for suffix in
                     (".vert", ".frag"))  # fmt: skip
        self.assertEqual(pair, fs_pins.integer_pair(2))
        self.assertNotEqual(pair, fs_pins.integer_pair(1))

    def test_the_fixtures_own_checks_run_once_for_the_whole_list(self):
        root = self.tree({f"{name}.frag": "void main() {}\n" for name in "abc"})
        binary, starts = root / "fixture", root / "starts"
        body = (
            f'echo "$1" >> {starts}\n[ "$1" = --checks ] || {{ echo "SHADER $4: OK"; exit 0; }}\n'
        )
        for last, hits in (
            ('echo "CHECKS: OK"', {}),
            ('echo "check_loop_exits: 2 loops" >&2\nexit 1',
             {fs_pins.CHECKS: "exit 1: check_loop_exits: 2 loops"}),
            ("exit 0", {fs_pins.CHECKS: "exit 0: no output"}),
        ):  # fmt: skip
            with self.subTest(last=last):
                starts.write_text("")
                binary.write_text(f"#!/bin/sh\n{body}{last}\n")
                binary.chmod(0o755)
                self.assertEqual(fs_pins.run(binary, root, root / "scratch", 2, integers=0), hits)
                self.assertEqual(starts.read_text().split().count("--checks"), 1)


if __name__ == "__main__":
    unittest.main()
