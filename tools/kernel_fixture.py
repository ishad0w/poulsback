# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""What the host fixtures of the display bodies share (check-display-gtt.py,
check-display-modeset.py, check-gem-policy.py): file pins, their JSON records, a bounded
child command, kernel/gma500 as one kernel series compiles it and one C item extractor."""

import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
COMMAND_SECONDS = 120

# Comments, string and character literals: their braces are not the code's.
UNCODE = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)


def chip_data(text, *fields):
    """The initializers of FIELDS in TEXT's one psb_ops, one a line; a field it leaves out is zero."""
    ops = item(text, r"const struct psb_ops \w+_chip_ops = ", "psb_ops")
    lines = []
    for field in fields:
        found = re.findall(rf"(?m)^\t(\.{field} = [^\n]+?,)(?:\t/\*[^\n]*\*/)?$", ops)
        if len(found) != ops.count(f".{field} = ") or len(found) > 1:
            raise ValueError("Ambiguous chip data: " + field)
        lines += found
    return "\n".join(lines) + "\n"


def pin(path):
    raw = path.read_bytes()
    return {"bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}


def identity(path):
    return {"path": str(path), **pin(path)}


def write_json(path, value):
    with path.open("x") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def command(argv, directory, name, stdout_path=None):
    """Run ARGV in DIRECTORY within COMMAND_SECONDS (times the host's POULSBACK_CPU_TIME_SCALE), its
    output in NAME.stdout (or STDOUT_PATH) and NAME.stderr and its record in NAME.json; any failure
    or timeout raises."""
    limit = COMMAND_SECONDS * int(os.environ.get("POULSBACK_CPU_TIME_SCALE", "1"))
    start = time.monotonic_ns()
    timeout = False
    with (
        (stdout_path or directory / (name + ".stdout")).open("xb") as stdout,
        (directory / (name + ".stderr")).open("xb") as stderr,
    ):
        child = subprocess.Popen(
            argv, cwd=directory, stdout=stdout, stderr=stderr, start_new_session=True
        )
        try:
            code = child.wait(timeout=limit)
        except subprocess.TimeoutExpired:
            timeout = True
            os.killpg(child.pid, signal.SIGTERM)
            try:
                code = child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                code = child.wait(timeout=5)
    row = {
        "argv": argv,
        "pid": child.pid,
        "returncode": code,
        "timeout": timeout,
        "begin_ns": start,
        "end_ns": time.monotonic_ns(),
    }
    write_json(directory / (name + ".json"), row)
    if timeout:
        raise RuntimeError(f"Source check timed out after {limit} s: {name}")
    if code:
        raise RuntimeError("Failed source check: " + name)
    return row


def series_number(series):
    """SERIES as a fixture's LINUX_SERIES: 6.12 is 612."""
    major, minor = map(int, series.split("."))
    return major * 100 + minor


def for_series(text, series):
    """TEXT without the lines an #if on LINUX_VERSION_CODE leaves out for SERIES. Every such
    condition is one comparison with a KERNEL_VERSION; other conditions stay."""
    version = tuple(map(int, series.split(".")))
    test = re.compile(r"#if LINUX_VERSION_CODE (<|>=) KERNEL_VERSION\((\d+), (\d+), 0\)\n")
    lines, open_ifs = [], []  # None: another condition, else whether the lines after it are kept
    for line in text.splitlines(keepends=True):
        match = test.fullmatch(line)
        if match:
            newer = version >= (int(match[2]), int(match[3]))
            open_ifs.append(newer == (match[1] == ">="))
        elif "LINUX_VERSION_CODE" in line:
            raise ValueError("Unexpected kernel version condition: " + line)
        elif line.startswith("#if"):
            open_ifs.append(None)
            lines.append(line if False not in open_ifs else "")
        elif line.startswith(("#else", "#elif", "#endif")) and open_ifs[-1] is not None:
            if line.startswith("#else"):
                open_ifs[-1] = not open_ifs[-1]
            else:
                open_ifs.pop()
        else:
            if False not in open_ifs:
                lines.append(line)
            if line.startswith("#endif"):
                open_ifs.pop()
    return "".join(lines)


def stage_sources(output, series):
    """kernel/gma500 as SERIES compiles it, in OUTPUT/gma500, with the series' one console."""
    stage = output / "gma500"
    stage.mkdir()
    for path in sorted((ROOT / "kernel/gma500").iterdir()):
        if path.name != ("fbdev.c" if series == "6.1" else "fbdev_6_1.c"):
            (stage / path.name).write_text(for_series(path.read_text(), series))
    return stage


def without_includes(text):
    """A C source whose #include lines are empty, each other line at its number: a fixture's own
    models stand in for the headers."""
    return re.sub(r"(?m)^[ \t]*#[ \t]*include\b[^\n]*", "", text)


def item(text, pattern, name):
    """The one item of TEXT whose first line matches PATTERN outside comments and strings,
    through its balanced closing brace and an initializer's semicolon."""
    code = UNCODE.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), text)
    starts = [m.start() for m in re.finditer(r"(?m)^" + pattern, code)]
    if len(starts) != 1:
        raise ValueError(f"Missing or ambiguous source item in {name}: {pattern}")
    start = code.index("{", starts[0])
    depth, end = 1, start + 1
    while depth:
        if end == len(code):
            raise ValueError(f"Unclosed source item in {name}: {pattern}")
        depth += (code[end] == "{") - (code[end] == "}")
        end += 1
    if code[end : end + 1] == ";":
        end += 1
    return text[starts[0] : end] + "\n"
