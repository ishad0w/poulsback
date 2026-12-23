# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The shader backends' count pins in make check (the quality gate `fs-pins`).

A tests/compiler/*.frag whose comment states `instructions-at-most N`,
`instructions-at-least N`, `waits-at-most N`, `alpha-dead-saves-at-least N` or
`compare-marks MARKED PLAIN`
(tests/unit/test_fs_nir.cpp owns their meaning) is a pin. The quality gates' Mesa
tree also builds the poulsback-fs-nir fixture, and each pin runs through it
with a generated vertex shader (run): any exit but 0 is a hit, so a pin fails on its
bound, on a difference from NIR and on a refusal. A tests/compiler/*.vert that states
`vertex-instructions-at-most N` is a pin of the vertex backend: it runs with the fragment shader
beside it and the fixture's --vertex.
"""

import concurrent.futures
import re
import subprocess

# The fixture's executable in the overlay's tests/meson.build (the quality gates' Mesa tree builds it).
TARGET = "poulsback-fs-nir"
STATED = re.compile(
    r"\b(?:(?:instructions-at-most|instructions-at-least|waits-at-most|alpha-dead-saves-at-least) \d"
    r"|compare-marks \d+ \d)"
)
VERTEX_STATED = re.compile(r"\bvertex-instructions-at-most \d")
ROUNDS = 64
VARYING = re.compile(r"^\s*varying\s+(\w+)\s+(\w+)\s*(\[\s*\d+\s*\])?\s*;", re.M)


def pins(root):
    """The pinned shaders, repository-relative: the fragment ones, then the vertex ones."""
    return [
        path.relative_to(root).as_posix()
        for suffix, stated in ((".frag", STATED), (".vert", VERTEX_STATED))
        for path in sorted((root / "tests/compiler").glob(f"*{suffix}"))
        if stated.search(path.read_text())
    ]


def vertex_for(fs):
    """A vertex shader that writes what FS reads: gl_Position, both colours, the fog coordinate,
    each gl_TexCoord[] it reads and each varying it declares, all from the one attribute."""
    lines = ["#version 120" if fs.lstrip().startswith("#version 120") else "", "attribute vec4 p;"]
    units = sorted({int(k) for k in re.findall(r"gl_TexCoord\[\s*(\d+)\s*\]", fs)})
    body = [
        "gl_Position = p;",
        "gl_FrontColor = p;",
        "gl_BackColor = p.wzyx;",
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
    """{pin: why} for each pin whose fixture run does not exit 0; SCRATCH takes the generated vertex
    shaders."""
    scratch.mkdir(parents=True, exist_ok=True)

    def one(relative):
        pin = root / relative
        frag, vert, stage = pin.with_suffix(".frag"), pin, ["--vertex"]
        if pin == frag:
            vert, stage = scratch / f"{pin.stem}.vert", []
            vert.write_text(vertex_for(frag.read_text()))
        done = subprocess.run(
            [str(binary), *stage, "--rounds", str(ROUNDS), str(vert), str(frag)],
            env=env, capture_output=True, text=True, timeout=120,
        )  # fmt: skip
        if done.returncode == 0:
            return relative, None
        lines = (done.stdout + done.stderr).strip().splitlines() or ["no output"]
        why = next((line for line in reversed(lines) if line.startswith(("SHADER ", "VERTEX "))),
                   lines[-1])  # fmt: skip
        return relative, f"exit {done.returncode}: {why.replace(str(pin), relative)[:300]}"

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        return {relative: why for relative, why in pool.map(one, pins(root)) if why}
