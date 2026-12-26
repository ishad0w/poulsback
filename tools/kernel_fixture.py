# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""What the host fixtures of patched Linux bodies share (check-display-gtt.py,
check-display-modeset.py, check-gem-policy.py): file pins, their JSON records, a bounded
child command, the locked and patched gma500 stage and one C item extractor."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import kernel_source  # noqa: E402

GMA500 = "drivers/gpu/drm/gma500"
# Comments, string and character literals: their braces are not the code's.
UNCODE = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)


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
    """Run ARGV in DIRECTORY within 120 s, its output in NAME.stdout (or STDOUT_PATH) and
    NAME.stderr and its record in NAME.json; any failure or timeout raises."""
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
            code = child.wait(timeout=120)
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
    if code or timeout:
        raise RuntimeError("Failed source check: " + name)
    return row


def source_series(source):
    """The kernel series of the Linux tree SOURCE, as its Makefile names it."""
    makefile = (source / "Makefile").read_text()
    return ".".join(re.findall(r"(?m)^(?:VERSION|PATCHLEVEL) = (\d+)$", makefile))


def series_number(series):
    """SERIES as a fixture's LINUX_SERIES: 6.12 is 612."""
    major, minor = map(int, series.split("."))
    return major * 100 + minor


def series_inputs(series):
    """The source lock and the gma500 patch of SERIES."""
    directory = kernel_source.series_directory(series)
    return directory / "sources.lock.json", directory / "gma500.patch"


def stage_sources(source, output, series):
    """The Linux files of SOURCE that SERIES locks ({relative: identity}), each checked against the lock,
    the gma500 ones copied to OUTPUT/linux and the integration patch applied there."""
    lock, integration = series_inputs(series)
    selected = {}
    for relative, expected in json.loads(lock.read_bytes())["linux_source_files"].items():
        path = source / relative
        if path.resolve(strict=True) != path:
            raise ValueError("Symlinked Linux input: " + relative)
        actual = identity(path)
        if {key: actual[key] for key in ("bytes", "sha256")} != expected:
            raise ValueError("Linux input differs from lock: " + relative)
        selected[relative] = actual
    stage = output / "linux"
    stage.mkdir()
    for relative in selected:
        path = Path(relative)
        if str(path.parent) == GMA500:
            shutil.copyfile(source / relative, stage / path.name)
    patch = ["/usr/bin/patch", "--batch", "--fuzz=0", "--no-backup-if-mismatch", "-p1"]
    return selected, stage, command([*patch, "-i", str(integration)], stage, "patch")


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
