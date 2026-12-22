#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The coverage gate, per function: every live product function is executed by a host
suite (gcov), or it is a debt with a step, or a named exclusion (COVERAGE_EXCLUSIONS, each with its reason). An exclusion
that is no longer live, that a suite executes or that is also listed as a debt is itself
an error, so the table cannot rot. Line coverage is reported, never ratcheted. The run also checks the reach
gates (tools/quality.py reach), whose builds it shares. docs/development/tests.md#quality-gates
owns the rules.

usage: coverage.py check [--inputs DIR] [--linux-source DIR] [--report FILE] [--hits]

A live function is one a product link keeps and the LTO link does not drop
(the `dead` and `never-runs` gates of docs/development/tests.md#quality-gates).

--linux-source DIR (`make coverage LINUX_SOURCE=DIR`, the locked Linux source) also runs
the display modeset fixture (tools/check-display-modeset.py) under gcov; its log must
match the golden file. It compiles extracted bodies, so its executed functions count by
name: a project file's for that file, the patched gma500 files' for
kernel/linux/6.1.193/gma500.patch; its lines are not reported. Without it the fixture does
not count, so the list's entries assume a checkpoint that passes LINUX_SOURCE.
"""

import argparse
import collections
import concurrent.futures
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
PRODUCT = ("kernel", "src", "include")
# The strict host flags (tools/build-userspace.py) at -O0, so every line maps to code.
FLAGS = ["-std=c11", "-O0", "-g", "--coverage", "-Wall", "-Wextra", "-Wpedantic", "-Wshadow"]
TIMEOUT = 600
TRACEPOINT_GLUE = (
    "tracepoint glue (the event's inline call and its static-call trampoline): no host fixture reaches it"
    " and the project has no kernel gcov producer"
)
# Live functions the coverage gate does not count, each named with its reason. A key that is no longer
# live, or that a suite now executes, is itself a hit, so the table cannot outlive its functions.
COVERAGE_EXCLUSIONS = {
    "kernel/debug/sgx535_debug.c:__SCT__tp_func_sgx535_cached_lifecycle": TRACEPOINT_GLUE,
    "kernel/debug/sgx535_trace.h:trace_sgx535_cached_lifecycle": TRACEPOINT_GLUE,
}


def tool(root, name, relative):
    spec = importlib.util.spec_from_file_location(name, root / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def quality(root):
    return tool(root, "poulsback_quality", "tools/quality.py")


def suite_run(root, lists, name, directory):
    """Build one host suite with gcov in its own directory and run it."""
    relatives, options = lists.components[name]
    include = [f"-I{root}/src/{d}" for d in ("compiler", "raster", "video")]
    include += [
        f"-I{root}/kernel/{d}" for d in ("source", "integration", "debug", "memory", "engine")
    ]
    directory.mkdir()
    objects = []
    for index, relative in enumerate(relatives):
        obj = directory / f"{index}_{Path(relative).stem}.o"
        subprocess.run(["cc", *FLAGS, *include, *options, "-c", str(root / relative), "-o", str(obj)],
                       check=True, capture_output=True)  # fmt: skip
        objects.append((relative, obj))
    binary = directory / name
    subprocess.run(["cc", *FLAGS, *(str(o) for _, o in objects), *lists.userspace.component_link_options(name),
                    "-o", str(binary)], check=True, capture_output=True)  # fmt: skip
    argv = [str(binary)]
    if name == "depth-cube-mesh":
        (directory / "cases").mkdir()
        argv.append(str(directory / "cases"))
    done = subprocess.run(argv, cwd=root, capture_output=True, timeout=TIMEOUT)
    if done.returncode:
        raise RuntimeError(f"host suite {name} failed under gcov:\n{done.stderr.decode()[-2000:]}")
    return objects


def gcov_files(data):
    """gcov's per-source entries for one .gcda."""
    raw = subprocess.run(["gcov", "--json-format", "--stdout", str(data)], cwd=data.parent,
                         check=True, capture_output=True).stdout  # fmt: skip
    documents = [json.loads(document) for document in raw.decode().splitlines() if document.strip()]
    return [entry for document in documents for entry in document["files"]]


def gcov(root, objects):
    """{path: {"functions": {name: count}, "lines": {line: count}}} over all suites."""
    merged = collections.defaultdict(
        lambda: {"functions": collections.Counter(), "lines": collections.Counter()}
    )
    prefix = str(root) + "/"
    for _, obj in objects:
        data = obj.with_suffix(".gcda")
        if not data.is_file():
            continue
        for entry in gcov_files(data):
            path = entry["file"]
            if not path.startswith(prefix):
                continue
            relative = path[len(prefix) :]
            for function in entry["functions"]:
                merged[relative]["functions"][function["name"]] += function["execution_count"]
            for line in entry["lines"]:
                merged[relative]["lines"][line["line_number"]] += line["count"]
    return merged


def fixture_run(root, source, directory):
    """{(path, function)} the display modeset fixture executes on the locked Linux source.
    It stages, patches and extracts the sources as tools/check-display-modeset.py does, so
    gcov names each body's <file>.current.inc."""
    check = tool(root, "poulsback_display_modeset", "tools/check-display-modeset.py")
    directory.mkdir()
    _, stage, _ = check.stage_sources(source.resolve(strict=True), directory)
    check.extract(stage, directory)
    (directory / "test.c").write_bytes(check.FIXTURE.read_bytes())
    subprocess.run(["cc", "-std=gnu11", "-O0", "-g", "--coverage", "test.c", "-o", "fixture"], cwd=directory,
                   check=True, capture_output=True)  # fmt: skip
    done = subprocess.run(
        [str(directory / "fixture")], cwd=directory, capture_output=True, timeout=TIMEOUT
    )
    if done.returncode:
        raise RuntimeError(
            f"display modeset fixture failed under gcov:\n{done.stderr.decode()[-2000:]}"
        )
    # Its functions count only while it records the golden register log.
    if done.stdout != check.GOLDEN.read_bytes():
        raise RuntimeError(
            "display modeset fixture: the log under gcov differs from its golden file"
        )
    paths = {name: "kernel/linux/6.1.193/gma500.patch" for name in check.ITEMS}
    paths.update((name, name) for name in check.PROJECT_ITEMS)
    paths = {
        Path(name).name.replace(".", "-") + ".current.inc": path for name, path in paths.items()
    }
    if len(paths) != len(check.ITEMS) + len(check.PROJECT_ITEMS):
        raise ValueError("display modeset fixture: two extracted items share a file name")
    return {
        (paths[Path(entry["file"]).name], function["name"])
        for data in directory.glob("*.gcda")
        for entry in gcov_files(data)
        if Path(entry["file"]).name in paths
        for function in entry["functions"]
        if function["execution_count"]
    }


UNEXECUTED = "no host suite executes it"


def debts(live, hosted, exclusions=COVERAGE_EXCLUSIONS):
    """Live product functions no host suite executes, except the named exclusions; an
    exclusion that is not live or is executed is a hit."""
    hits = {}
    for relative, function in live:
        key = f"{relative}:{function}"
        executed = (relative, function) in hosted
        if key in exclusions:
            if executed:
                hits[key] = (1, "coverage exclusion no longer needed: a suite executes it")
        elif not executed:
            hits[key] = (1, UNEXECUTED)
    names = {f"{relative}:{function}" for relative, function in live}
    hits.update(
        {
            key: (1, "stale coverage exclusion: not a live function")
            for key in exclusions
            if key not in names
        }
    )
    return hits


def excluded_debts(listed, exclusions=COVERAGE_EXCLUSIONS):
    """A listed coverage debt may not name an exclusion: it would hide the exclusion's own hit."""
    return [
        f"coverage {subject}: a named coverage exclusion, so it cannot also be a debt"
        for gate, subject in sorted(listed)
        if gate == "coverage" and subject in exclusions
    ]


def lines(merged, tools):
    files = {r: d for r, d in merged.items() if tools.is_product(r)}
    report = {
        r: [sum(1 for c in d["lines"].values() if c), len(d["lines"])]
        for r, d in sorted(files.items())
    }
    return sum(h for h, _ in report.values()), sum(t for _, t in report.values()), report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("command", choices=("check",))
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument(
        "--inputs", type=Path, help="locked source archives (default: build/inputs)"
    )
    parser.add_argument(
        "--linux-source",
        type=Path,
        help="the locked Linux source (LINUX_SOURCE): count the display modeset fixture too",
    )
    parser.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
    parser.add_argument(
        "--report",
        type=Path,
        help="write per-file line coverage and the unexecuted functions as JSON",
    )
    parser.add_argument(
        "--hits", action="store_true", help="print the coverage and reach hits in the list's format"
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="scratch parent (relative to the root)",
    )
    args = parser.parse_args(argv)
    root = args.root.resolve()
    begin = time.monotonic()
    try:
        tools = quality(root)
        directory = tools.input_directory(root, args.inputs)
        lists = tools.BuildLists(root)
        (root / args.build_dir).mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix="coverage-", dir=root / args.build_dir))
        try:
            with concurrent.futures.ThreadPoolExecutor(2) as outer:
                product = outer.submit(
                    tools.build_gates, root, lists, directory, args.jobs, None, args.build_dir, True
                )
                with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
                    fixture = args.linux_source and pool.submit(
                        fixture_run, root, args.linux_source, scratch / "display-modeset-fixture"
                    )
                    futures = [
                        pool.submit(suite_run, root, lists, n, scratch / n)
                        for n in lists.components
                    ]
                    objects = [item for future in futures for item in future.result()]
                    executed = fixture.result() if fixture else set()
                merged = gcov(root, objects)
                hits, state = product.result()
        finally:
            shutil.rmtree(scratch, ignore_errors=True)
        live = sorted(key for key, kept in state.items() if kept)
        hosted = {
            (r, f) for r, d in merged.items() for f, c in d["functions"].items() if c
        } | executed
        hits["coverage"] = debts(live, hosted)
        gates = [*tools.REACH_GATES, "coverage"]
        listed, closed = tools.load_debts(root)
        hit, total, report = lines(merged, tools)
        unexecuted = sorted(
            key for key, (_, detail) in hits["coverage"].items() if detail == UNEXECUTED
        )
        if args.report:
            document = {"lines": report, "unexecuted": unexecuted}
            args.report.write_text(json.dumps(document, indent=1) + "\n")
        if args.hits:
            for gate in gates:
                print("\n".join(tools.debt_lines(gate, hits[gate], listed)))
            return 0
        errors = excluded_debts(listed) + tools.compare(gates, hits, listed, closed)
        summary = (f"live product functions {len(live)}, {len(unexecuted)} unexecuted; host lines {hit}/{total} "
                   "(reported, not ratcheted); "
                   + ", ".join(f"{g} {len(hits[g])}" for g in tools.REACH_GATES)
                   + (f"; display modeset fixture {len(executed)} functions" if args.linux_source else "")
                   + f"; {time.monotonic() - begin:.0f} s")  # fmt: skip
        if errors:
            print("\n".join(errors), file=sys.stderr)
            print("FAIL: coverage (" + summary + ")", file=sys.stderr)
            return 1
        print("PASS: coverage (" + summary + ")")
        return 0
    except (
        OSError,
        ValueError,
        RuntimeError,
        subprocess.CalledProcessError,
        subprocess.TimeoutExpired,
    ) as error:
        print(f"coverage: {error}\n{getattr(error, 'stderr', '') or ''}"[-6000:], file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
