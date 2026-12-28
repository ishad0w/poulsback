# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The shader corpus in make check (the quality gate `fs-pins`).

The quality gates' Mesa tree also builds the poulsback-fs-nir fixture, and each shader of
tests/compiler runs through it (run): a fragment shader with a generated vertex shader, a vertex
shader with the fragment shader beside it and the fixture's --vertex. A run passes when it exits 0
and its line says OK. So a shader fails on a difference from NIR, on GLSL that the fixture cannot
compile, link or lower, on a run that compares too little and on the count its comment may state:
`instructions-at-most N`, `instructions-at-least N`, `waits-at-most N`,
`alpha-dead-saves-at-least N`, `compare-marks MARKED PLAIN` or, of a vertex shader,
`vertex-instructions-at-most N` (tests/unit/test_fs_nir.cpp owns their meaning). With
`reserved-constants N` a fragment shader is compiled as for a draw that wants N more constant words.
A refusal is a hit too, but for a shader that states `refused-as REASON`, which has to be refused
so. A statement that is misspelt, incomplete, repeated or of the other stage would check nothing: it
is a hit (misstated).
"""

import concurrent.futures
import re
import subprocess

# The fixture's executable in the overlay's tests/meson.build (the quality gates' Mesa tree builds it).
TARGET = "poulsback-fs-nir"
REFUSED_AS = re.compile(r"\brefused-as (.+?)\s*$", re.M)
REFUSED = re.compile(r"^(?:SHADER|VERTEX) .*?: REFUSED (?:adapter: |backend at \d+: )?(.+)$", re.M)
OK = re.compile(r"^(?:SHADER|VERTEX) .*?: OK\b", re.M)
# What looks like a statement, and the forms the fixture and run() read, by the shader's suffix.
LOOKS_STATED = re.compile(
    r"[\w-]*(?:at[-_]?(?:most|least)|compare[-_]?marks?|refused?[-_]?as|"
    r"reserved?[-_]?constants?)\b[\w-]*",
    re.I,
)
NUMBER = r"\d+(?!\w|[.,]\d)"
STATEMENT = {
    ".frag": re.compile(
        r"(?:(?:instructions-at-(?:most|least)|waits-at-most|alpha-dead-saves-at-least|"
        r"reserved-constants) "
        rf"|compare-marks \d+ ){NUMBER}|refused-as \S"
    ),
    ".vert": re.compile(rf"vertex-instructions-at-most {NUMBER}|refused-as \S"),
}
ROUNDS = 64
VARYING = re.compile(r"^\s*varying\s+(\w+)\s+(\w+)\s*(\[\s*\d+\s*\])?\s*;", re.M)


def pins(root):
    """The shaders to run, repository-relative: the fragment ones, then the vertex ones."""
    shaders = root / "tests/compiler"
    return [
        path.relative_to(root).as_posix()
        for path in [*sorted(shaders.glob("*.frag")), *sorted(shaders.glob("*.vert"))]
    ]


def statements(path):
    """The names of what the shader PATH states, and those of its words that only look so."""
    text = path.read_text()
    names, wrong = [], []
    for match in LOOKS_STATED.finditer(text):
        good = STATEMENT[path.suffix].match(text, match.start()) and match.group() not in names
        (names if good else wrong).append(match.group())
    return names, wrong


def vertex_for(fs):
    """A vertex shader that writes what FS reads: gl_Position, both colours, the fog coordinate,
    each gl_TexCoord[] it reads and each varying it declares, all from the one attribute."""
    lines = ["#version 120" if fs.lstrip().startswith("#version 120") else "", "attribute vec4 p;"]
    units = sorted({int(k) for k in re.findall(r"gl_TexCoord\[\s*(\d+)\s*\]", fs)})
    body = [
        "gl_Position = p;",
        "gl_FrontColor = p;",
        "gl_BackColor = p.wzyx;",
        "gl_FrontSecondaryColor = p.yzwx;",
        "gl_BackSecondaryColor = p.zwxy;",
        "gl_FogFragCoord = p.x;",
    ]
    body += [f"gl_TexCoord[{k}] = p * {k + 1}.0;" for k in units]
    for kind, name, array in VARYING.findall(fs):
        lines.append(f"varying {kind} {name}{array};")
        count = int(array.strip("[] ")) if array else 0
        for target in [f"{name}[{k}]" for k in range(count)] if count else [name]:
            body.append(f"{target} = p;" if kind == "vec4" else f"{target} = {kind}(p.x);")
    return "\n".join([*lines, "void main() {", *("  " + b for b in body), "}"]) + "\n"


def run(binary, root, scratch, jobs, env=None):
    """{shader: why} for each shader whose fixture run fails; SCRATCH takes the generated vertex
    shaders."""
    scratch.mkdir(parents=True, exist_ok=True)

    def one(relative):
        pin = root / relative
        misstated = statements(pin)[1]
        if misstated:
            return relative, f"misstated: {', '.join(misstated)}"
        frag, vert, stage = pin.with_suffix(".frag"), pin, ["--vertex"]
        if pin == frag:
            vert, stage = scratch / f"{pin.stem}.vert", []
            vert.write_text(vertex_for(frag.read_text()))
        done = subprocess.run(
            [str(binary), *stage, "--rounds", str(ROUNDS), str(vert), str(frag)],
            env=env, capture_output=True, text=True, timeout=120,
        )  # fmt: skip
        stated = REFUSED_AS.search(pin.read_text())
        refused = REFUSED.search(done.stdout)
        if stated and (not refused or refused.group(1) != stated.group(1)):
            return relative, f"not refused as {stated.group(1)!r}"
        if stated or (done.returncode == 0 and OK.search(done.stdout)):
            return relative, None
        lines = (done.stdout + done.stderr).strip().splitlines() or ["no output"]
        why = next((line for line in reversed(lines) if line.startswith(("SHADER ", "VERTEX "))),
                   lines[-1])  # fmt: skip
        return relative, f"exit {done.returncode}: {why.replace(str(pin), relative)[:300]}"

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        return {relative: why for relative, why in pool.map(one, pins(root)) if why}
