#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The coverage gate, per function: every live product function is executed by a host
suite or a Gallium fixture (gcov), or it is a debt with a step, or a named exclusion (COVERAGE_EXCLUSIONS, each with its reason). An exclusion
that is no longer live, that a suite executes or that is also listed as a debt is itself
an error, so the table cannot rot. Line coverage is reported, never ratcheted. The run also checks the reach
gates (tools/quality.py reach), whose builds it shares. docs/development/tests.md#quality-gates
owns the rules.

usage: coverage.py check [--inputs DIR] [--report FILE] [--hits]

A live function is one that a product link keeps or the VA driver uses, and that the LTO link does
not drop (the `dead` and `never-runs` gates of docs/development/tests.md#quality-gates).

The Gallium fixtures (tools/quality.py gallium) and the one of the fs-pins gate (tools/fs_pins.py)
are built once more, with gcov and without inlining, in a Mesa tree of their own. Their executed
functions count, their lines are not reported.

The display fixtures (tools/check-display-modeset.py, whose logs must match the golden files,
and tools/check-display-gtt.py) also run under gcov, as the packaged kernel series compiles them.
They compile staged copies, so their executed functions count by name, for a project file or
for whichever kernel/gma500 file has the live function; their lines are not reported.
"""

import argparse
import collections
import concurrent.futures
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
# The display fixtures compile its functions from files of other names.
GMA500 = "kernel/gma500/"
# The strict host flags (tools/build-userspace.py) at -O0, so every line maps to code.
FLAGS = ["-std=c11", "-O0", "-g", "--coverage", "-Wall", "-Wextra", "-Wpedantic", "-Wshadow"]
TIMEOUT = 600
# Live functions the coverage gate does not count: {reason: {path: names}}. A key that is no longer
# live, or that a suite now executes, is itself a hit, so the table cannot outlive its functions.
EXCLUDED = {
    "tracepoint glue (the event's inline call and its static-call trampoline): no host fixture "
    "reaches it and the project has no kernel gcov producer": {
        "kernel/debug/poulsback_debug.c": "__SCT__tp_func_poulsback_cached_lifecycle",
        "kernel/debug/poulsback_trace.h": "trace_poulsback_cached_lifecycle",
    },
    "run as the kernel series compile them by tests/project/test_compat.py, outside gcov": {
        "kernel/compat/poulsback_compat.h": "poulsback_set_pages poulsback_shrinker shrinker_free",
    },
    "a few calls or one choice between constants: a test would only repeat the text": {
        "kernel/compat/poulsback_compat.h": """
            bus_get_dev_root poulsback_i2c_class_ddc poulsback_plane_blend_modes vm_flags_set""",
        "kernel/debug/poulsback_metrics.c": "metrics_open poulsback_engine_hang_open",
        "kernel/display/poulsback_hdmi.c": "hdmi_connector_destroy hdmi_ddc_functionality",
        "kernel/display/poulsback_overlay.c": "ovl_debugfs_open",
        "kernel/integration/poulsback_sleep.c": "gma_pm_notifier_register gma_pm_notifier_unregister",
        "kernel/video/poulsback_video.c": "video_fence_driver",
        "kernel/integration/poulsback_engine_power.c": "psb_msvdx_power psb_sgx_has_island psb_sgx_island",
        "kernel/gma500/framebuffer.c": "psb_fbdev_clear",
        "kernel/gma500/psb_device.c": "psb_chip_sgx_power",
        "kernel/gma500/psb_drv.c": "psb_master_drop psb_master_set",
    },
    "an order and a branch, held by review: a test would repeat the text": {
        "kernel/gma500/psb_drv.c": "psb_postclose",
    },
}
COVERAGE_EXCLUSIONS = {
    f"{path}:{name}": reason
    for reason, files in EXCLUDED.items()
    for path, names in files.items()
    for name in names.split()
}


def tool(root, name, relative):
    spec = importlib.util.spec_from_file_location(name, root / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def quality(root):
    return tool(root, "poulsback_quality", "tools/quality.py")


def counted_exit(directory):
    """The link options that make a program write its counts before _exit(), by which the child
    processes of many cases leave: gcov writes them at exit() only."""
    source, obj = directory / "counted_exit.c", directory / "counted_exit.o"
    source.write_text(
        "void __gcov_dump(void);\n"
        "void __real__exit(int) __attribute__((noreturn));\n"
        "void __wrap__exit(int);\n"
        "void __wrap__exit(int status)\n{\n    __gcov_dump();\n    __real__exit(status);\n}\n"
    )
    subprocess.run(["cc", "-O2", "-fPIC", "-c", str(source), "-o", str(obj)],
                   check=True, capture_output=True)  # fmt: skip
    return ("-Wl,--wrap=_exit", str(obj))


def suite_run(root, lists, name, directory, link=()):
    """Build one host suite with gcov and the LINK options in its own directory and run it."""
    relatives, options = lists.components[name]
    include = [
        f"-I{root}/src/{d}"
        for d in ("compiler", "raster", "raster/sgx535", "raster/sgx545", "video")
    ]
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
                    *link, "-o", str(binary)], check=True, capture_output=True)  # fmt: skip
    done = subprocess.run([str(binary)], cwd=root, capture_output=True, timeout=TIMEOUT)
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


def extracted(directory):
    """{(file name, function)} the fixtures run in DIRECTORY executed in the copies they compiled."""
    return {
        (Path(entry["file"]).name, function["name"])
        for data in directory.glob("*.gcda")
        for entry in gcov_files(data)
        if entry["file"].endswith(".current.inc")
        for function in entry["functions"]
        if function["execution_count"]
    }


def modeset_run(root, directory):
    """{(path, function)} the display modeset fixture executes. It stages and copies the sources as
    tools/check-display-modeset.py does, so gcov names each function's <file>.current.inc."""
    check = tool(root, "poulsback_display_modeset", "tools/check-display-modeset.py")
    directory.mkdir()
    series = check.kernel_source.SERIES
    check.extract(check.stage_sources(directory, series), directory, series)
    (directory / "test.c").write_bytes(check.FIXTURE.read_bytes())
    number = f"-DLINUX_SERIES={check.series_number(series)}"
    subprocess.run(["cc", "-std=gnu11", "-O0", "-g", "--coverage", number, "test.c", "-o", "fixture"], cwd=directory,
                   check=True, capture_output=True)  # fmt: skip
    for run, golden in check.GOLDENS.items():
        done = subprocess.run(
            [str(directory / "fixture"), *filter(None, (run,))],
            cwd=directory,
            capture_output=True,
            timeout=TIMEOUT,
        )
        if done.returncode:
            raise RuntimeError(
                f"display modeset fixture failed under gcov:\n{done.stderr.decode()[-2000:]}"
            )
        # Its functions count only while it records the golden register logs.
        if done.stdout != golden.read_bytes():
            raise RuntimeError(
                f"display modeset fixture: the log under gcov differs from {golden.name}"
            )
    items = check.series_items(series)
    paths = {name: GMA500 + name for name in items} | {name: name for name in check.PROJECT_ITEMS}
    paths = {check.include_name(name): path for name, path in paths.items()}
    if len(paths) != len(items) + len(check.PROJECT_ITEMS):
        raise ValueError("display modeset fixture: two extracted items share a file name")
    paths |= check.APART
    return {
        (paths[name], check.RENAMED.get(function, function))
        for name, function in extracted(directory)
        if name in paths
    }


def gtt_run(root, directory):
    """{(path, function)} the fixtures of tools/check-display-gtt.py execute; GMA500 stands for the
    path of its files' functions. At -O0: gcov does not list a function the compiler inlined away."""
    check = tool(root, "poulsback_display_gtt", "tools/check-display-gtt.py")
    check.run(directory, check.kernel_source.SERIES, flavors={"gcov": ["-O0", "--coverage"]})
    paths = {
        name: str(source.relative_to(check.ROOT))
        for source in check.PROJECT_SOURCES
        for name in re.findall(r"(?m)^\w[^\n(;=]*?(\w+)\([^;{}]*\)\n\{", source.read_text())
    }
    executed = {check.RENAMED.get(function, function) for _, function in extracted(directory)}
    return {(paths.get(function, GMA500), function) for function in executed}


OVERLAY = "src/gallium/drivers/poulsback/"
# Where packaging/tools/mesa.py overlay() takes a file of OVERLAY from: the first prefix that fits.
OVERLAID = (
    ("compiler/", "src/compiler/"),
    ("raster/", "src/raster/"),
    ("uapi/", "include/uapi/poulsback/"),
    ("", "src/gallium/mesa/poulsback/"),
)


def overlaid(path):
    """The repository path of a source file of the staged Mesa tree; None outside our driver."""
    _, ours, relative = path.partition(OVERLAY)
    if not ours:
        return None
    staged, origin = next(pair for pair in OVERLAID if relative.startswith(pair[0]))
    return origin + relative[len(staged) :]


def gallium_run(root, tools, directory, build_dir, jobs):
    """{(path, function)} the Gallium fixtures execute, and the one of the fs-pins gate
    (tools/fs_pins.py), which the same build makes. Without inlining: gcov does not list a function
    that the compiler inlined away. (-O0 does not link: Mesa's headers name functions that only an
    optimised build drops.)"""
    build, _, tests = tools.gallium_fixtures(
        root, directory, build_dir, jobs, ("--coverage", "-fno-inline"), counted_exit(build_dir)
    )
    if tests.returncode:
        raise RuntimeError(f"Gallium fixtures failed under gcov:\n{tests.stdout[-4000:]}")
    fs_pins = tool(root, "poulsback_fs_pins", "tools/fs_pins.py")
    fixture = build / OVERLAY / "tests" / fs_pins.TARGET
    failed = fs_pins.run(fixture, root, build.parent / "fs-pins", jobs)
    if failed:
        raise RuntimeError(f"the fs-pins fixture failed under gcov: {failed}")
    return {
        (overlaid(entry["file"]), function["name"])
        for data in (build / OVERLAY).rglob("*.gcda")
        for entry in gcov_files(data)
        if overlaid(entry["file"])
        for function in entry["functions"]
        if function["execution_count"]
    }


UNEXECUTED = "no host suite or fixture executes it"


def debts(live, hosted, exclusions=COVERAGE_EXCLUSIONS):
    """Live product functions no host suite or fixture executes, except the named exclusions; an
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
                    fixtures = [
                        pool.submit(run, root, scratch / run.__name__)
                        for run in (modeset_run, gtt_run)
                    ]
                    link = counted_exit(scratch)
                    futures = [
                        pool.submit(suite_run, root, lists, n, scratch / n, link)
                        for n in lists.components
                    ]
                    objects = [item for future in futures for item in future.result()]
                    executed = {f for run in fixtures for f in run.result()}
                merged = gcov(root, objects)
                hits, state = product.result()
            fixed = gallium_run(
                root, tools, directory, (root / args.build_dir).resolve(), args.jobs
            )
        finally:
            shutil.rmtree(scratch, ignore_errors=True)
        live = sorted(key for key, kept in state.items() if kept)
        executed |= {
            (path, name)
            for path, name in live
            if path.startswith(GMA500) and (GMA500, name) in executed
        }
        hosted = {
            (r, f) for r, d in merged.items() for f, c in d["functions"].items() if c
        } | executed | fixed  # fmt: skip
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
                   + f"; Gallium fixtures {len(fixed)} functions"
                   + f"; display fixtures {len(executed)} functions"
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
