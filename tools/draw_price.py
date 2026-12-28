# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The price of a plain draw, the last step of `make check-gallium`: its instructions against KEPT.

A test for a rare feature that runs in every draw slows every program down, and no picture shows it.
So the fixture poulsback-draw-price draws a few plain kinds through GL, and callgrind counts the
instructions of each draw in Mesa, the driver and the fixture around them. Those are the same in every
run of one build. The C library's are left out: its copies and compares take more or fewer by where
the memory lies.

A kind that leaves its number in KEPT by more than TOLERANCE fails, after a fall too: the number
follows it down, or the next rise would hide below it. The numbers hold for the compiler that KEPT
names. With another one, or without valgrind, nothing is compared, and the report says so. That fails
only in the check image, which has both and sets DRAW_PRICE=required (tools/ci/check-image.sh).
"""

import os
import re
import shutil
import subprocess

# The fixture's executable in the overlay's tests/meson.build.
TARGET = "poulsback-draw-price"
KEPT = "src/gallium/mesa/poulsback/tests/draw-price.txt"
TOLERANCE = 50
# The draws of one dump (the fixture's COUNTED).
COUNTED = 256
KIND = re.compile(r"^desc: Trigger: Client Request: (\w+)$", re.M)
COST = re.compile(r"\d+ (\d+)$")
C_LIBRARY = re.compile(r"ob=.*/lib[cm]\.so")


def kept(text):
    """KEPT's GCC version and its numbers by kind."""
    lines = [line.split() for line in text.splitlines() if line and not line.startswith("#")]
    values = dict(lines)
    return values.pop("gcc"), {kind: int(number) for kind, number in values.items()}


def instructions(dump):
    """What a dump of callgrind counts, without the C library's own."""
    total, library, inclusive = 0, False, False
    for line in dump.splitlines():
        if cost := COST.match(line):
            if not library and not inclusive:
                total += int(cost.group(1))
            inclusive = False
        elif line.startswith("ob="):
            library = bool(C_LIBRARY.match(line))
        elif line.startswith("calls="):
            inclusive = True  # the next line has what the callee and all below it took
    return total


def count(program, out):
    """PROGRAM under callgrind, its dumps kept in OUT by kind: the instructions of a draw by kind."""
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    done = subprocess.run(
        ["valgrind", "--tool=callgrind", "--instr-atstart=no", "--vgdb=no",
         "--compress-strings=no", "--compress-pos=no",
         f"--callgrind-out-file={out / 'callgrind'}", str(program)],
        capture_output=True, text=True,
    )  # fmt: skip
    if done.returncode:
        raise RuntimeError(f"{TARGET} failed under callgrind\n{done.stdout}{done.stderr[-3000:]}")
    counts = {}
    for path in out.glob("callgrind.*"):
        dump = path.read_text()
        if kind := KIND.search(dump):
            counts[kind[1]] = round(instructions(dump) / COUNTED)
            path.replace(out / kind[1])
    return counts


def judge(numbers, counts):
    """The report on COUNTS against NUMBERS, a line for each kind and then what to do, and whether all
    of them hold."""
    lines, off = [], []
    for kind in sorted(numbers.keys() | counts.keys()):
        old, new = numbers.get(kind, 0), counts.get(kind, 0)
        lines.append(f"{kind}: {new} instructions, kept {old} ({new - old:+d})")
        if abs(new - old) > TOLERANCE:
            off.append(f"{kind} {new}")
    if off:
        lines += [
            f"FAILED: more than {TOLERANCE} off. A rise: let the rare feature ask one flag that its own"
            " state sets, not its whole test in every draw. A fall, or a rise that every draw needs:"
            f" write into {KEPT}, with the reason in the commit message",
            *off,
        ]
    return lines, not off


def check(root, program, out, compiler):
    """The report on the fixture PROGRAM, built by GCC version COMPILER, and whether it passes."""
    optional = os.environ.get("DRAW_PRICE") != "required"
    wanted, numbers = kept((root / KEPT).read_text())
    if compiler != wanted:
        return [f"not counted: the numbers are GCC {wanted}'s, this is {compiler}"], optional
    if not shutil.which("valgrind"):
        return ["not counted: valgrind is not installed"], optional
    counts = count(program, out)
    if not counts:
        return [
            "not counted: the fixture was built without valgrind's headers; install them and remove"
            " its Mesa tree"
        ], optional
    return judge(numbers, counts)
