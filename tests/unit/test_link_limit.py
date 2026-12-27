#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""poulsback_link_limit (poulsback_nir.c) against the reasons a program's creation can refuse
with: the fragment adapter (fs_nir.c, poulsback_fragment.c's create path) and the vertex adapter
(vertex_nir_adapter.c, poulsback_vertex.c's create and link trial). Each reason is either a
resource limit, which fails a GLSL link, or a construct below, which links a program whose draws
are skipped. A new or renamed reason fails here until it is classified."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
LITERAL = re.compile(r'"((?:[^"\\]|\\.)*)"')
# A call of refuse() and its reason; a bracket in a string does not end it.
REFUSE = re.compile(r'\brefuse\(\s*&?\w+\s*,\s*((?:"(?:[^"\\]|\\.)*"|[^()"])*)\)')

# Every creation reason that is not a resource limit: the program links, its draws are skipped.
CONSTRUCTS = {
    "fragment": {
        "an input other than the colour and generic varyings",
        "constant array in a branch condition", "constant buffer word in a branch condition",
        "constant size", "continue construct",
        "control flow", "derivative size", "derivatives", "dynamic texture size query",
        "flat and smooth reads of one varying", "gradients of a rectangle texture",
        "indexed uniform in a branch condition",
        "indexed uniform in a per-pixel loop",
        "indexed uniform range", "indexed uniform: integer", "input form", "instruction type",
        "integer %s", "interpolation qualifier",
        "loop with a per-pixel exit (not yet qualified on the device)",
        "no array for scratch", "noperspective",
        "not 32-bit", "output form", "output other than COLOR0 and depth",
        "per-pixel branch (not yet qualified on the device)", "return",
        "sampler dimension", "scratch access", "scratch stride", "shadow texture form",
        "texture LOD", "texture form", "texture op", "texture size query", "texture source",
        "no reason from the compiler", "value not translated", "vector ALU",
    },
    "vertex": {
        "a texel in a branch condition", "bit size", "constant index", "constant size",
        "control flow", "indirect integer uniform", "indirect uniform offset", "input",
        "instruction type", "integer control operand", "jump", "loop continue construct",
        "loop exits", "memory index", "memory word in a branch condition", "no array for scratch",
        "output", "output component", "position not written", "register", "scratch access",
        "scratch stride", "shader", "source", "uniform buffer", "uniform offset",
        "uniform read as integer and float", "uniform size", "vector dot product",
        "vector operation", "vertex texture dimension", "vertex texture fetch",
        "vertex texture form", "vertex texture gather", "vertex texture gradients",
        "vertex texture op", "vertex texture query", "vertex texture shadow of a cube or a volume",
        "vertex texture source", "vertex texture unit", "window-space position",
    },
}  # fmt: skip


def read(path):
    return (ROOT / path).read_text()


def statics(text):
    return dict(re.findall(r'static const char (\w+)\[\] = "([^"]*)";', text))


def body(text, name):
    match = re.search(r"\n[^\n;]*\b" + name + r"\([^;{]*\)\n\{", text)
    if not match:
        raise AssertionError(f"no definition of {name}")
    return text[match.end() : text.index("\n}\n", match.end())]


def values(expression, names):
    found = set(LITERAL.findall(expression))
    for word in re.findall(r"\b[a-z_]\w*\b", LITERAL.sub("", expression)):
        if word in names:
            found.add(names[word])
    return found


def reasons(text, names, assigned):
    """The literals (or named constants) given to refuse(), assigned to ASSIGNED, or formatted
    into the reason by snprintf(name, size, ...)."""
    found = set()
    for match in REFUSE.finditer(text):
        found |= values(match.group(1), names)
    for match in re.finditer(r"(?:" + assigned + r")\s*=\s*([^;=]*);", text):
        found |= values(match.group(1), names)
    found |= set(re.findall(r'\bsnprintf\(\s*name\s*,\s*size\s*,\s*"([^"]*)"', text))
    return found - {"%s"}


def emitted():
    fs = read("src/compiler/fs_nir.c")
    fragment = reasons(fs, statics(fs), r"\*reason|out->reason")
    pf = read("src/gallium/mesa/poulsback/poulsback_fragment.c")
    for name in ("slots", "poulsback_fragment_create"):
        text = body(pf, name)
        fragment |= reasons(text, {}, r"\*refusal") | set(re.findall(r'return "([^"]*)";', text))
    va = read("src/compiler/vertex_nir_adapter.c")
    vertex = reasons(va, statics(va), r"out->refusal")
    pv = read("src/gallium/mesa/poulsback/poulsback_vertex.c")
    for name in ("poulsback_vertex_shader_create", "poulsback_vertex_shader_trial"):
        vertex |= reasons(body(pv, name), {}, r"\*refusal|\breason")
    return {"fragment": fragment, "vertex": vertex}


def limits():
    text = read("src/gallium/mesa/poulsback/poulsback_nir.c")
    table = text[text.index("limits[] = {") :]
    table = re.sub(r"/\*.*?\*/", "", table[: table.index("};")], flags=re.S)
    return set(LITERAL.findall(table))


def literals(text):
    """Every string of TEXT's code, its adjacent literals joined."""
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return [
        "".join(LITERAL.findall(m.group()))
        for m in re.finditer(r'(?:"(?:[^"\\\n]|\\.)*"\s*)+', code)
    ]


class LinkLimitTests(unittest.TestCase):
    def test_no_reason_is_cut_in_a_debug_message(self):
        """No string that may be a reason is longer than the skip message's buffer leaves it."""
        size = re.search(
            r"void poulsback_context_debug_skip\([^{]*\{\s*char text\[(\d+)\];",
            read("src/gallium/mesa/poulsback/poulsback_context.c"),
        )
        room = int(size.group(1)) - len("clear skipped: ") - 1
        mesa = ROOT / "src/gallium/mesa/poulsback"
        paths = [mesa / "poulsback_fragment.c", mesa / "poulsback_vertex.c"]
        paths += [*mesa.glob("poulsback_context*.c"), *(ROOT / "src/compiler").glob("*.c")]
        found = [s for path in paths for s in literals(path.read_text())]
        self.assertGreater(max(map(len, found)), 128)  # the scan joins the long ones
        self.assertEqual([s for s in found if len(s) > room], [])

    def test_every_creation_reason_is_classified(self):
        limit = limits()
        for stage, found in emitted().items():
            with self.subTest(stage=stage):
                self.assertEqual(found - limit - CONSTRUCTS[stage], set(), "unclassified")
                self.assertEqual(CONSTRUCTS[stage] - found, set(), "no longer emitted")

    def test_every_limit_is_a_reason_and_no_construct(self):
        found = emitted()
        limit = limits()
        self.assertEqual(limit - found["fragment"] - found["vertex"], set())
        for stage in found:
            self.assertEqual(limit & CONSTRUCTS[stage], set())
        # the sizes the GL specification names: each stage's instructions, memory for both
        for stage in found:
            self.assertTrue({"instructions", "memory"} <= found[stage] & limit, stage)
        self.assertIn("phis", found["fragment"] & limit)
        self.assertIn(
            "its instructions or temporaries do not fit one link", found["vertex"] & limit
        )

    def test_the_scan_reads_every_refusal(self):
        for path in ("src/compiler/fs_nir.c", "src/compiler/vertex_nir_adapter.c"):
            text = read(path)
            calls = len(re.findall(r"(?<!bool )\brefuse\(", text))
            self.assertEqual(len(REFUSE.findall(text)), calls, path)

    def test_the_scan_finds_each_form(self):
        sample = (
            'static const char named[] = "named reason";\n'
            'refuse(a, "plain");\nrefuse(&w,\n    named);\nrefuse(a, "a (b) c");\nout->refusal = x ? "one" : "two";\n'
            'snprintf(name, size, "integer %s", op);\nsnprintf(r, n, "%s", what);\n'
        )
        self.assertEqual(
            reasons(sample, statics(sample), r"out->refusal"),
            {"named reason", "plain", "a (b) c", "one", "two", "integer %s"},
        )


if __name__ == "__main__":
    unittest.main()
