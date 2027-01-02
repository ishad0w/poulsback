#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Build the project Linux kernel and Poulsback module from signed upstream source."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_targets
import kernel_source

ROOT = Path(__file__).resolve().parents[1]
LICENSE_PATHS = (
    "LICENSE",
    "NOTICES.md",
    "LICENSES/GPL-2.0-only.txt",
    "LICENSES/Linux-syscall-note.txt",
)
# The files of kernel/ besides the sources that the module's directory takes.
BUILD_FILES = ("Kbuild", "Kconfig")
# Indirect calls the aggregate follows: the IRQ route's executor handler.
STACK_CALLBACKS = {"poulsback_engine_irq_route_locked": ("engine_irq",)}
# Functions that call themselves, with how often at most: hdmi_cycle's refused begin ends the cycle.
STACK_RECURSION = {"poulsback_hdmi_cycle": 1}
# Retpoline thunks and static-call trampolines (tracepoints) jump through a pointer: indirect calls.
STACK_TRAMPOLINES = ("__x86_indirect_thunk_", "__SCT__")
# objtool's name for the padding before a function (CONFIG_PREFIX_SYMBOLS, x86_64): no code runs there.
STACK_PADDING = "__pfx_"
# The deepest chains the stack report lists.
STACK_PATHS = 40


def identity(path):
    with path.open("rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
        return {"bytes": source.seek(0, os.SEEK_END), "sha256": digest}


def tool_path(program, env):
    found = shutil.which(program, path=env.get("PATH"))
    if not found:
        raise ValueError("Unresolved build tool: " + program)
    path = Path(found).resolve(strict=True)
    if not path.is_file() or not os.access(path, os.X_OK):
        raise ValueError("Build tool must be an ordinary executable: " + program)
    return path


def collect_toolchain(output, env, report):
    """Retain selected executables and query output, not a transitive sysroot seal."""
    result = {
        "schema": "poulsback-kernel-toolchain-v1",
        "tools": {},
        "scope": "SELECTED_EXECUTABLES_NOT_COMPLETE_HEADER_OR_DYNAMIC_LIBRARY_CLOSURE",
        "environment": {
            name: env[name]
            for name in (
                "PATH",
                "MAKEFLAGS",
                "MFLAGS",
                "GNUMAKEFLAGS",
                "ARCH",
                "CROSS_COMPILE",
                "LD",
                "AS",
                "AR",
                "NM",
                "OBJCOPY",
                "OBJDUMP",
                "READELF",
                "STRIP",
                "LLVM",
                "LLVM_IAS",
                "KBUILD_OUTPUT",
                "KBUILD_EXTRA_SYMBOLS",
                "KBUILD_USERCFLAGS",
                "KBUILD_USERLDFLAGS",
                "HOSTCFLAGS",
                "HOSTCXXFLAGS",
                "HOSTLDFLAGS",
                "CPATH",
                "C_INCLUDE_PATH",
                "CPLUS_INCLUDE_PATH",
                "COMPILER_PATH",
                "LIBRARY_PATH",
                "GCC_EXEC_PREFIX",
                "SOURCE_DATE_EPOCH",
                "KBUILD_BUILD_TIMESTAMP",
                "KBUILD_BUILD_USER",
                "KBUILD_BUILD_HOST",
                "LC_ALL",
            )
            if name in env
        },
    }
    report["toolchain"] = result

    def retain(name, program):
        if not program or "\0" in program or "\n" in program:
            raise ValueError("Invalid compiler tool response: " + name)
        path = tool_path(program, env)
        result["tools"][name] = {"requested": program, "path": str(path), **identity(path)}
        return path

    def query(name, argv):
        row = {"target": "toolchain", "argv": argv, "returncode": None}
        report["commands"].append(row)
        stdout = stderr = b""
        started = time.monotonic()
        try:
            child = subprocess.run(argv, capture_output=True, timeout=15, env=env)
            stdout, stderr = child.stdout, child.stderr
            row["returncode"] = child.returncode
            if child.returncode:
                raise RuntimeError("Build tool query failed: " + name)
            return stdout
        except subprocess.TimeoutExpired as error:
            stdout, stderr = error.stdout or b"", error.stderr or b""
            row["timed_out"] = True
            raise RuntimeError("Build tool query timed out: " + name) from error
        except OSError as error:
            row["error"] = str(error)
            raise
        finally:
            row["seconds"] = time.monotonic() - started
            for stream, raw in (("stdout", stdout), ("stderr", stderr)):
                path = output / ("toolchain-" + name + "." + stream)
                path.write_bytes(raw)
                row[stream] = {"path": path.name, **identity(path)}

    compiler = retain("gcc", "gcc")
    make = retain("make", "make")
    query("gcc-version", [str(compiler), "--version"])
    query("make-version", [str(make), "--version"])
    result["gcc_target"] = query("gcc-target", [str(compiler), "-dumpmachine"]).decode().strip()
    for name in ("cc1", "as", "ld"):
        program = query(name, [str(compiler), "-print-prog-name=" + name]).decode().strip()
        retain(name, program)
    return result


def verify_toolchain(toolchain, env):
    for name, expected in toolchain["tools"].items():
        path = tool_path(expected["requested"], env)
        if str(path) != expected["path"] or identity(path) != {
            key: expected[key] for key in ("bytes", "sha256")
        }:
            raise ValueError("Build tool changed during build: " + name)


def kernel_stack_policy(lock):
    config = lock["abi_inputs"][".config"]
    policy = lock.get("stack_policy")
    if (
        not isinstance(policy, dict)
        or set(policy)
        != {
            "schema",
            "architecture",
            "thread_size_bytes",
            "config_frame_warn_bytes",
            "fatal_frame_bytes",
            "basis",
        }
        or policy["schema"] != "poulsback-kernel-stack-policy-v1"
        or policy["architecture"] not in build_targets.ARCHITECTURES
        or type(policy["thread_size_bytes"]) is not int
        or policy["thread_size_bytes"]
        != build_targets.ARCHITECTURES[policy["architecture"]].thread_size
        or type(policy["config_frame_warn_bytes"]) is not int
        or type(policy["fatal_frame_bytes"]) is not int
        or not 0
        < policy["config_frame_warn_bytes"]
        < policy["fatal_frame_bytes"]
        <= policy["thread_size_bytes"] // 2
        or not isinstance(policy["basis"], str)
        or not policy["basis"].strip()
    ):
        raise ValueError("No reviewed kernel stack policy for this ABI configuration")
    if (
        not isinstance(config, dict)
        or set(config) != {"bytes", "sha256"}
        or type(config["bytes"]) is not int
        or config["bytes"] <= 0
        or not isinstance(config["sha256"], str)
        or not re.fullmatch(r"[0-9a-f]{64}", config["sha256"])
    ):
        raise ValueError("Invalid stack policy ABI configuration identity")
    return {
        **policy,
        "abi_config": config,
        "scope": "Per-function admission only; cumulative call/IRQ stack safety is not proven",
    }


def elf_sections(raw, arch):
    """The section headers of ARCH's ordinary relocatable object, each as (name, type, flags,
    address, offset, size, link, info, alignment, entry size)."""
    target = build_targets.ARCHITECTURES[arch]
    header, table, counts, entry = {
        32: (52, "<I", 46, "<10I"),
        64: (64, "<Q", 58, "<IIQQQQIIQQ"),
    }[target.elf_class]
    if (
        len(raw) < header
        or raw[:7] != b"\x7fELF" + bytes((target.elf_class // 32, 1, 1))
        or struct.unpack_from("<HH", raw, 16) != (1, target.machine)
    ):
        raise ValueError(f"ordinary {arch} relocatable object required")
    offset = struct.unpack_from(table, raw, 32 if header == 52 else 40)[0]
    entry_size, count = struct.unpack_from("<HH", raw, counts)
    size = struct.calcsize(entry)
    if entry_size != size or not count or offset + count * size > len(raw):
        raise ValueError("bounded ELF section table required")
    return [struct.unpack_from(entry, raw, offset + i * size) for i in range(count)]


def elf_symbols(raw, section, arch):
    """(name offset, value, size, info, section index) of each symbol of the symbol table SECTION."""
    entry = {32: "<IIIBBH", 64: "<IBBHQQ"}[build_targets.ARCHITECTURES[arch].elf_class]
    start, size, stride = section[4], section[5], section[9]
    if stride != struct.calcsize(entry) or size % stride or start + size > len(raw):
        raise ValueError("bounded ELF symbol table required")
    for fields in struct.iter_unpack(entry, raw[start : start + size]):
        if entry == "<IIIBBH":
            name, value, length, info, _other, index = fields
        else:
            name, info, _other, index, value, length = fields
        yield name, value, length, info, index


def kernel_object_function_symbols(path, arch):
    """Read ARCH's defined functions and bindings without executing tools."""
    raw = path.read_bytes()
    sections = elf_sections(raw, arch)
    found = False
    functions = []
    for section in sections:
        if section[1] != 2:  # SHT_SYMTAB
            continue
        found = True
        if section[6] >= len(sections):
            raise ValueError("bounded ELF symbol string table required")
        strings = sections[section[6]]
        if strings[1] != 3 or strings[4] + strings[5] > len(raw):
            raise ValueError("ordinary ELF symbol string table required")
        names = raw[strings[4] : strings[4] + strings[5]]
        for name_offset, value, _size, info, defined in elf_symbols(raw, section, arch):
            if info & 15 in (2, 10) and defined:  # STT_FUNC / STT_GNU_IFUNC
                end = names.find(b"\0", name_offset)
                if name_offset >= len(names) or end < 0:
                    raise ValueError("bounded ELF function name required")
                functions.append(
                    {
                        "name": names[name_offset:end].decode("ascii"),
                        "binding": info >> 4,
                        "address": (defined, value),
                    }
                )
    if not found:
        raise ValueError("ELF symbol table required for empty stack report")
    return functions


def kernel_object_has_functions(path, arch):
    return bool(kernel_object_function_symbols(path, arch))


def kernel_stack_symbol(name):
    """GCC .su names retain each clone kind in order but omit its ordinal."""
    return re.sub(r"\.(constprop|isra)\.\d+(?=\.|$)", r".\1", name)


def kernel_section_relocations(raw, arch):
    """Name the function behind each PC32/PLT32 relocation of ARCH against a section.

    Keys are (relocated section, offset); the addend (in place, or in the entry of a RELA
    section) plus the 4-byte displacement gives the destination offset inside the symbol's
    section.
    """
    target = build_targets.ARCHITECTURES[arch]
    entry, shift = {9: ("<II", 8), 4: ("<QQq", 32)}[target.relocation_section]
    sections = elf_sections(raw, arch)
    names_index = struct.unpack_from("<H", raw, 50 if target.elf_class == 32 else 62)[0]

    def string(table, offset):
        start = sections[table][4] + offset
        return raw[start : raw.index(b"\0", start)].decode("ascii")

    result = {}
    for rel in sections:
        if (
            rel[1] != target.relocation_section
            or rel[7] >= len(sections)
            or rel[6] >= len(sections)
        ):
            continue
        symtab = sections[rel[6]]
        symbols = list(elf_symbols(raw, symtab, arch))
        relocated = sections[rel[7]]
        for offset, info, *addend in struct.iter_unpack(entry, raw[rel[4] : rel[4] + rel[5]]):
            index = info >> shift
            if info & ((1 << shift) - 1) not in (2, 4) or index >= len(symbols):
                continue
            section_symbol = symbols[index]
            if section_symbol[3] & 15 != 3:  # STT_SECTION
                continue
            if not addend:
                addend = struct.unpack_from("<i", raw, relocated[4] + offset)
            destination = addend[0] + 4
            for symbol in symbols:
                if (
                    symbol[3] & 15 == 2
                    and symbol[4] == section_symbol[4]
                    and symbol[1] <= destination < symbol[1] + symbol[2]
                ):
                    key = (string(names_index, relocated[0]), offset)
                    result[key] = string(symtab[6], symbol[0])
                    break
    return result


def kernel_stack_calls(path, arch, env):
    """Join ARCH's emitted functions to real call/jump relocation targets."""
    if path.is_symlink() or not path.is_file():
        raise ValueError("Ordinary aggregate object required: " + path.name)
    before = identity(path)
    kernel_object_has_functions(path, arch)  # Also validates the relocatable ABI.
    tool = tool_path(env.get("OBJDUMP", "objdump"), env)
    tool_pin = identity(tool)
    argv = [str(tool), "-drw", "--no-show-raw-insn", "-Mintel", str(path)]
    child = subprocess.run(argv, capture_output=True, timeout=30, env=env)
    if child.returncode or identity(path) != before or identity(tool) != tool_pin:
        raise ValueError("Aggregate disassembly failed or inputs changed: " + path.name)
    sections = kernel_section_relocations(path.read_bytes(), arch)
    prefix = build_targets.ARCHITECTURES[arch].relocation_prefix
    functions = {}
    current = section = None
    for line in child.stdout.decode("utf-8", errors="strict").splitlines():
        heading = re.fullmatch(r"Disassembly of section (\S+):", line)
        if heading:
            section = heading[1]
            continue
        header = re.fullmatch(r"[0-9a-f]+ <([^>]+)>:", line)
        if header:
            emitted = header[1]
            current = kernel_stack_symbol(emitted)
            if current in functions:
                raise ValueError("Ambiguous emitted stack symbol: " + path.name + ":" + current)
            functions[current] = {"emitted": emitted, "edges": []}
            continue
        if current is None:
            continue
        instruction = re.match(
            r"\s*([0-9a-f]+):\s+(?:(?:cs|notrack|bnd)\s+)*(call|jmp)\s+(.+)", line
        )
        if instruction is None:
            continue
        # Through a pointer in memory: on x86_64 its relocation names the pointer, not a function.
        through_memory = " PTR " in instruction[3]
        relocation = re.search(
            rf"([0-9a-f]+):\s+{prefix}_(?:PC32|PLT32)\s+([^\s]+)", instruction[3]
        )
        target = re.search(r"<([^>]+)>", instruction[3])
        name = relocation[2] if relocation else target[1] if target else None
        if through_memory:
            name = None
        elif relocation and name.startswith("."):
            name = sections.get((section, int(relocation[1], 16)), name)
        if name is None:
            functions[current]["edges"].append(
                {
                    "target": "<unresolved-indirect>",
                    "offset": instruction[1],
                    "instruction": instruction[2],
                    "relocation": False,
                }
            )
            continue
        # Offsets name intra-function branches, never a second emitted frame;
        # a cold part shares its function's frame.
        name = re.sub(r"[+-]0x[0-9a-f]+$", "", name)
        name = kernel_stack_symbol(name.removesuffix(".cold"))
        if name != current or instruction[2] == "call":
            functions[current]["edges"].append(
                {
                    "target": name,
                    "offset": instruction[1],
                    "instruction": instruction[2],
                    "relocation": bool(relocation),
                }
            )
    if not functions:
        raise ValueError("No emitted aggregate functions: " + path.name)
    return functions, {
        "object": path.name,
        **before,
        "argv": argv,
        "returncode": child.returncode,
        "tool": {"path": str(tool), **tool_pin},
        "stdout": {"bytes": len(child.stdout), "sha256": hashlib.sha256(child.stdout).hexdigest()},
        "stderr": {"bytes": len(child.stderr), "sha256": hashlib.sha256(child.stderr).hexdigest()},
    }


def license_bytes():
    inputs = {}
    for relative in LICENSE_PATHS:
        path = ROOT
        for part in Path(relative).parts:
            path /= part
            if path.is_symlink():
                raise ValueError("License input symlink is not allowed: " + relative)
        if not path.is_file():
            raise ValueError("Missing ordinary license input: " + relative)
        inputs[relative] = path.read_bytes()
    return inputs


def kernel_module_stack_usage(stage, policy, frames, env=None):
    """Conservative module-frame bound for every function of the module.

    Each function's deepest chain of emitted direct calls inside the module,
    plus the IRQ route's executor callback, is summed from GCC .su frames, so
    no callback has to be named as an entry point. A recursion is refused, but a
    self-call STACK_RECURSION bounds, whose frames all count. Other indirect calls and
    kernel frames use the explicit reserve, not measured.
    """
    arch, thread_size = policy["architecture"], policy["thread_size_bytes"]
    reserve = thread_size // 4
    result = {
        "status": "FAIL",
        "scope": "module-functions",
        "thread_size_bytes": thread_size,
        "kernel_reserve_bytes": reserve,
        "module_limit_bytes": thread_size - reserve,
        "basis": f"Qualified {arch} {thread_size}-byte THREAD_SIZE minus explicit {reserve}-byte "
        "kernel reserve policy; conservative GCC .su module-frame sums over emitted direct calls",
        "paths": [],
        "objects": [],
        "kernel_external_calls": [],
        "indirect_calls": [],
        "errors": [],
    }
    env = dict(os.environ if env is None else env)
    index = {}
    for row in frames:
        key = (Path(row["report"]).stem, kernel_stack_symbol(row["location"].rsplit(":", 1)[-1]))
        index.setdefault(key, []).append(row)
    try:
        graphs, definitions, functions = {}, {}, set()
        for obj in sorted(stage.glob("*.o")):
            if not obj.with_suffix(".c").is_file() or obj.name.endswith(".mod.o"):
                continue
            graph, receipt = kernel_stack_calls(obj, arch, env)
            result["objects"].append(receipt)
            # A hot/cold split shares one frame; the cold part joins its parent.
            for name in [name for name in graph if name.endswith(".cold")]:
                parent = kernel_stack_symbol(name.removesuffix(".cold"))
                if parent not in graph:
                    raise ValueError("Cold part without its function: " + obj.name + ":" + name)
                # Its jump back into the parent is no call.
                graph[parent]["edges"] += [
                    edge
                    for edge in graph.pop(name)["edges"]
                    if edge["target"] != parent or edge["instruction"] == "call"
                ]
            graphs[obj.stem] = graph
            at = {}
            for symbol in kernel_object_function_symbols(obj, arch):
                name = kernel_stack_symbol(symbol["name"])
                at.setdefault(symbol["address"], []).append((obj.stem, name))
                # Not an alias the disassembly leaves out, nor a trampoline or padding, which have
                # no frame.
                if name.startswith(STACK_PADDING) and name in graph and not graph[name]["edges"]:
                    continue
                if name in graph and not name.startswith(STACK_TRAMPOLINES):
                    functions.add((obj.stem, name))
                if symbol["binding"] in (1, 2):  # STB_GLOBAL / STB_WEAK
                    definitions.setdefault(name, []).append((obj.stem, name))
            # module_init() makes init_module an alias: the disassembly has the alias, the frame
            # its function's name.
            for keys in at.values():
                rows = [index[key] for key in keys if key in index]
                for key in keys if len(rows) == 1 else ():
                    index.setdefault(key, rows[0])

        def frame(key):
            rows = index.get(key, [])
            if len(rows) != 1 or rows[0]["qualifier"] not in ("static", "dynamic,bounded"):
                raise ValueError("Missing, ambiguous or unbounded .su frame: " + ":".join(key))
            return rows[0]["bytes"]

        def emitted(name):
            owners = [(o, name) for o in graphs if name in graphs[o]]
            if len(owners) != 1:
                raise ValueError("Missing or ambiguous emitted function: " + name)
            return owners[0]

        cache = {}

        def deepest(node, active=()):
            if node in active:
                raise ValueError("Recursive module call path: " + ":".join(node))
            if node in cache:
                return cache[node]
            targets = set()
            for edge in graphs[node[0]][node[1]]["edges"]:
                target = edge["target"]
                if target == "<unresolved-indirect>" or target.startswith(STACK_TRAMPOLINES):
                    row = ":".join(node)
                    if node[1] not in STACK_CALLBACKS and row not in result["indirect_calls"]:
                        result["indirect_calls"].append(row)
                elif target in graphs[node[0]] and not (
                    edge["relocation"] and len(definitions.get(target, [])) > 1
                ):
                    targets.add((node[0], target))
                elif edge["relocation"] and target in definitions:
                    if len(definitions[target]) != 1:
                        raise ValueError("Ambiguous module definition: " + target)
                    targets.add(definitions[target][0])
                elif edge["relocation"] and not target.startswith("."):
                    if target not in result["kernel_external_calls"]:
                        result["kernel_external_calls"].append(target)
                else:
                    raise ValueError("Missing module call target: " + ":".join(node) + " " + target)
            for name in STACK_CALLBACKS.get(node[1], ()):
                targets.add(emitted(name))
            own = [node]
            if node in targets and node[1] in STACK_RECURSION:
                targets.remove(node)
                own *= 1 + STACK_RECURSION[node[1]]
            best = (frame(node) * len(own), own)
            for child in sorted(targets):
                size, path = deepest(child, (*active, node))
                if frame(node) * len(own) + size > best[0]:
                    best = (frame(node) * len(own) + size, own + path)
            cache[node] = best
            return best

        depths = [deepest(node) for node in sorted(functions)]
        depths.sort(key=lambda depth: (-depth[0], depth[1]))
        result["functions"] = len(depths)
        result["paths"] = [
            {
                "conservative_su_bytes": size,
                "frames": [
                    {"object": stem + ".o", "symbol": symbol, "bytes": frame((stem, symbol))}
                    for stem, symbol in path
                ],
            }
            for size, path in depths[:STACK_PATHS]
        ]
        for receipt in result["objects"]:
            if identity(stage / receipt["object"]) != {
                key: receipt[key] for key in ("bytes", "sha256")
            }:
                raise ValueError("Aggregate object changed after disassembly: " + receipt["object"])
        result["max_conservative_su_bytes"] = depths[0][0]
        if result["max_conservative_su_bytes"] > result["module_limit_bytes"]:
            raise ValueError(
                "Module aggregate stack exceeds reserved budget: "
                + str(result["max_conservative_su_bytes"])
                + " > "
                + str(result["module_limit_bytes"])
                + " in "
                + " > ".join(symbol for _, symbol in depths[0][1])
            )
        result["status"] = "PASS_CONSERVATIVE_MODULE_BOUND"
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        result["errors"].append(str(error))
    return result


def kernel_stack_usage(stage, policy, stdout, stderr, *, env=None):
    """Retain all frame warnings and reject unsafe or incomplete GCC stack data."""
    result = {"status": "FAIL", "warnings": [], "reports": [], "above_warn": [], "errors": []}
    fatal = policy["fatal_frame_bytes"]
    for stream, raw in (("stdout", stdout), ("stderr", stderr)):
        for line in raw.decode("utf-8", errors="replace").splitlines():
            if "warning:" not in line or "frame-larger-than" not in line:
                continue
            match = re.search(r"frame size of (\d+) bytes is larger than (\d+) bytes", line)
            row = {"stream": stream, "diagnostic": line}
            result["warnings"].append(row)
            if match is None:
                result["errors"].append("Unrecognized frame warning: " + line)
                continue
            size, limit = map(int, match.groups())
            row.update(frame_bytes=size, warning_limit_bytes=limit)
            if size >= fatal:
                result["errors"].append("Fatal compiler frame warning: " + line)

    objects = {path.stem for path in stage.glob("*.o") if path.with_suffix(".c").is_file()}
    reports = {path.stem: path for path in stage.glob("*.su")}
    for stem in sorted(objects - reports.keys()):
        result["errors"].append("Missing stack-usage report for C object: " + stem)
    if not objects:
        result["errors"].append("No compiled C objects with stack-usage coverage")
    frames = []
    for stem, path in sorted(reports.items()):
        if path.is_symlink() or not path.is_file() or stem not in objects:
            result["errors"].append("Unmatched ordinary stack-usage report required: " + path.name)
            continue
        before = identity(path)
        rows = path.read_text().splitlines()
        if not rows:
            obj = path.with_suffix(".o")
            try:
                object_pin = identity(obj)
                if (
                    kernel_object_has_functions(obj, policy["architecture"])
                    or identity(obj) != object_pin
                ):
                    raise ValueError("empty report for defined functions or changed object")
            except (OSError, ValueError) as error:
                result["errors"].append(f"Incomplete stack usage: {path.name}: {error}")
        for number, line in enumerate(rows, 1):
            match = re.fullmatch(r"(.+:\d+:\d+:[^\t]+)\t(\d+)\t(static|dynamic(?:,bounded)?)", line)
            if match is None:
                result["errors"].append(f"Malformed stack-usage row: {path.name}:{number}")
                continue
            location, size, qualifier = match.groups()
            row = {
                "report": path.name,
                "location": location,
                "bytes": int(size),
                "qualifier": qualifier,
            }
            frames.append(row)
            if int(size) > policy["config_frame_warn_bytes"]:
                result["above_warn"].append(row)
            if int(size) >= fatal or qualifier == "dynamic":
                result["errors"].append(f"Unsafe stack usage: {path.name}:{number}: {line}")
        if identity(path) != before:
            result["errors"].append("Stack-usage report changed during validation: " + path.name)
        result["reports"].append({"path": path.name, **before, "rows": len(rows)})
    if not frames:
        result["errors"].append("No function stack-usage rows")
    result.update(
        c_objects=len(objects),
        functions=len(frames),
        max_stack_usage_bytes=max((row["bytes"] for row in frames), default=0),
    )
    aggregate = kernel_module_stack_usage(stage, policy, frames, env=env)
    result["module_aggregate"] = aggregate
    result["errors"].extend(aggregate["errors"])
    for receipt in result["reports"]:
        if identity(stage / receipt["path"]) != {key: receipt[key] for key in ("bytes", "sha256")}:
            result["errors"].append(
                "Stack-usage report changed after aggregate validation: " + receipt["path"]
            )
    if not result["errors"]:
        result["status"] = "PASS_PER_FUNCTION_LIMIT_ONLY"
    return result


def module_objects(*, root=ROOT):
    """The objects kernel/Kbuild links into the module, on every series together."""
    text = (root / "kernel/Kbuild").read_text().replace("\\\n", " ")
    lists = re.findall(r"^poulsback-(?:y|own|\$\(CONFIG_ACPI\)) (?:\+=|:=)(.*)$", text, re.M)
    return [name for line in lists for name in line.split() if name.endswith(".o")]


def project_sources(*, root=ROOT):
    """Every file of the module: kernel/ without the series' Linux inputs, and the src/ and UAPI
    files it shares."""
    kernel = root / "kernel"
    for path in sorted(kernel.rglob("*")):
        relative = path.relative_to(kernel)
        if relative.parts[0] == "linux":  # Linux inputs, no module source
            continue
        if path.is_symlink():
            raise ValueError(
                "Project source symlink is not allowed: " + str(path.relative_to(root))
            )
        if not path.is_file():
            continue
        if path.suffix not in (".c", ".h", ".inc") and path.name not in BUILD_FILES:
            continue
        if "test" in relative.parts or "_test." in path.name:
            continue
        yield path
    for name in ("poulsback_bo_uapi.h", "poulsback_exec_uapi.h", "poulsback_video_uapi.h"):
        yield root / "include/uapi/poulsback" / name
    for name in (
        "raster/sgx_engine",
        "raster/sgx545/sgx545_engine",
        "raster/sgx545/sgx545_spm",
        "raster/sgx535/sgx535_2d_encoder",
        "compiler/sgx_use_code_bank",
        "raster/sgx_spm",
        "video/msvdx_proto",
        "video/msvdx_s3",
        "video/msvdx_validate",
    ):
        yield root / "src" / (name + ".c")
        yield root / "src" / (name + ".h")
    # What the programs of both cores share.
    yield root / "src/raster/sgx_engine_internal.h"
    yield root / "src/raster/sgx_spm_internal.h"
    # sgx_spm.c includes this header-only owner of the ZLS bits.
    yield root / "src/raster/sgx535/sgx535_zls.h"
    # msvdx_validate.c includes the command-stream opcodes and limits and the firmware's memory
    # map (header only).
    yield root / "src/video/msvdx_cmd.h"
    yield root / "src/video/msvdx_firmware.h"


def module_selfcheck(selfcheck=False):
    """Whether the module keeps POULSBACK_SELFCHECK (src/raster/poulsback_selfcheck.h). The
    product module never does: release packaging (packaging/build.py, which records it in its
    receipt) and the quality gate pass False; only a probe asks for it (--selfcheck, or
    selfcheck=True). The report records it."""
    return bool(selfcheck)


def stage_module(stage, sources, *, extra_flags=(), selfcheck=False, release=None):
    """Fill STAGE, which takes the place of Linux's gma500 directory, with the module's sources,
    flat. RELEASE is the module's version: the packages' or checkout_version's, none unless the
    caller gives one."""
    if release is not None and not re.fullmatch(
        r"0\.[0-9]{8}\.[0-9]{1,5}|git-[0-9a-f]{8}(-changed)?", release
    ):
        raise ValueError("Invalid release: " + release)
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir()
    for path in sources:
        with (stage / path.name).open("xb") as stream:
            stream.write(path.read_bytes())
    flags = [f"-DPOULSBACK_SELFCHECK={int(module_selfcheck(selfcheck))}"]
    if release is not None:
        flags.append(f"-DPOULSBACK_RELEASE='\"{release}\"'")
    (stage / "build.mk").write_text("ccflags-y += " + " ".join([*flags, *extra_flags]) + "\n")


def prepare_sources(
    inputs,
    output,
    *,
    driver=ROOT,
    series=kernel_source.SERIES,
    arch="i686",
    extra_flags=(),
    selfcheck=False,
    release=None,
):
    source_dir = kernel_source.series_directory(series, driver)
    lock = kernel_source.load_lock(source_dir, arch)
    archive, signature = kernel_source.verified_archive(inputs, output, source_dir)
    linux = output / "linux"
    kernel_source.extract_archive(archive, linux)
    # Recheck the same local input used by tar after signature verification.
    for name in ("archive", "signature"):
        kernel_source.checked_input(inputs, lock[name])
    kernel_source.patch_linux(linux, source_dir, lock, output / "linux-patch.log")
    stage = linux / kernel_source.GMA500
    stage_module(
        stage,
        project_sources(root=driver),
        extra_flags=extra_flags,
        selfcheck=selfcheck,
        release=release,
    )
    return archive, signature


def verify_stack(stage, config, policy, build_log):
    if (
        f"CONFIG_FRAME_WARN={policy['config_frame_warn_bytes']}"
        not in config.read_text().splitlines()
    ):
        raise ValueError("Resolved kernel config does not match the stack policy")
    policy = kernel_stack_policy(
        {"stack_policy": policy, "abi_inputs": {".config": identity(config)}}
    )
    if kernel_object_has_functions(stage / "poulsback.mod.o", policy["architecture"]):
        raise ValueError("Generated module metadata unexpectedly contains functions")
    with tempfile.TemporaryDirectory(dir=build_log.parent) as work:
        scan = Path(work)
        for path in stage.iterdir():
            if path.suffix in (".c", ".o", ".su") and path.stem != "poulsback.mod":
                if path.is_symlink():
                    raise ValueError(f"Unexpected staged source symlink: {path}")
                shutil.copyfile(path, scan / path.name)
        result = kernel_stack_usage(scan, policy, build_log.read_bytes(), b"")
    build_log.with_name("kernel-stack.json").write_text(json.dumps(result, indent=2) + "\n")
    if result["status"] != "PASS_PER_FUNCTION_LIMIT_ONLY":
        raise ValueError("Kernel module failed the stack check: " + "; ".join(result["errors"]))
    return result


def build_command(driver, series, arch, release, jobs, payload, timestamp):
    return [
        "sh",
        str(driver / "packaging/tools/build-kernel.sh"),
        str(series),
        arch,
        release,
        str(jobs),
        str(payload),
        timestamp,
    ]


def recipe_paths(source_dir, lock):
    """The files besides project_sources that decide what the kernel build makes."""
    return (
        *((source_dir / lock[key]).resolve() for key in kernel_source.CONFIG_INPUTS),
        ROOT / "tools/kernel_config.py",
        source_dir / "sources.lock.json",
        Path(kernel_source.__file__),
        Path(__file__),
        ROOT / "packaging/tools/build-kernel.sh",
        (source_dir / lock["signature"]["key"]).resolve(),
    )


def checkout_version(paths, *, root=ROOT):
    """git-<commit> for a module built by hand, so that a report names its source, with -changed
    when one of PATHS differs from that commit; None when root is not the top of a Git checkout."""

    # An inherited GIT_DIR would name another repository.
    env = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}

    def git(*arguments):
        # Root in a container does not own the mounted checkout, whose code this build runs anyway:
        # safe.directory. No optional locks: other git commands in the checkout go on undisturbed.
        command = ["git", "-c", f"safe.directory={root}", "--no-optional-locks"]
        output = subprocess.run(
            [*command, "--literal-pathspecs", "-C", str(root), *arguments],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            check=True,
            env=env,
        ).stdout
        return os.fsdecode(output)  # a path may have any bytes

    try:
        # An unpacked archive inside somebody's other repository has no commit of ours.
        if Path(git("rev-parse", "--show-toplevel").rstrip("\n")).resolve() != root.resolve():
            return None
        commit = git("rev-parse", "--verify", "HEAD^{commit}")[:8]
        names = sorted({path.relative_to(root).as_posix() for path in paths})
        # The build takes every source it finds, so a file that Git ignores counts too.
        changed = git("status", "--porcelain", "--untracked-files=all", "--ignored", "--", *names)
    except (OSError, subprocess.CalledProcessError):
        return None
    return f"git-{commit}" + ("-changed" if changed else "")


def build_kernel(
    inputs,
    output,
    jobs,
    *,
    series=kernel_source.SERIES,
    extra_flags=(),
    selfcheck=False,
    module_version=None,
):
    inputs = inputs.resolve(strict=True)
    output = Path(os.path.abspath(output))
    if output != output.resolve():
        raise ValueError("Use a canonical build output path")
    if not 1 <= jobs <= 64:
        raise ValueError("--jobs must be between 1 and 64")
    if output.is_relative_to(inputs) or (
        output.is_relative_to(ROOT) and not output.is_relative_to(ROOT / "build")
    ):
        raise ValueError("Use a new output directory outside the source and inputs")
    source_dir = kernel_source.series_directory(series)
    lock = kernel_source.load_lock(source_dir)
    source_files = {path.relative_to(ROOT).as_posix(): identity(path) for path in project_sources()}
    recipe_files = {
        path.relative_to(ROOT).as_posix(): identity(path) for path in recipe_paths(source_dir, lock)
    }
    notices = license_bytes()
    release = lock["version"] + "-poulsback"
    timestamp = "2026-02-01 00:00:00 UTC"
    report = {
        "schema": "poulsback-kernel-build-v1",
        "status": "FAIL",
        "selfcheck": module_selfcheck(selfcheck),
        "kernel_release": release,
        "module_version": module_version,
        "inputs": [{"source": name, **pin} for name, pin in source_files.items()],
        "recipe_inputs": recipe_files,
        "commands": [],
        "modules": {},
        "hardware_accessed": False,
        "module_loaded": False,
        "gpu_operations_qualified": False,
        "kernel_stack_usage": {},
    }
    env = kernel_source.kernel_env()
    env.update(
        KBUILD_BUILD_TIMESTAMP=timestamp,
        KBUILD_BUILD_USER="poulsback",
        KBUILD_BUILD_HOST="i686",
    )
    output.mkdir(mode=0o700)
    try:
        toolchain = collect_toolchain(output, env, report)
        if not re.fullmatch(r"i[3-6]86(?:-[-\w]+)?-linux-gnu", toolchain["gcc_target"]):
            raise ValueError("Build with a native 32-bit x86 GNU toolchain")
        archive, signature = prepare_sources(
            inputs,
            output,
            series=series,
            extra_flags=extra_flags,
            selfcheck=report["selfcheck"],
            release=module_version,
        )
        report["upstream_inputs"] = {path.name: identity(path) for path in (archive, signature)}
        payload = output / "payload"
        payload.mkdir()
        linux = output / "linux"
        stage = linux / kernel_source.GMA500
        (output / "physical").symlink_to(stage.relative_to(output), target_is_directory=True)
        report["staged_sources"] = {
            path.name: identity(path) for path in sorted(stage.iterdir()) if path.is_file()
        }
        report["license_inputs"] = {}
        for name, raw in notices.items():
            path = stage / "licensing" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(raw)
            report["license_inputs"][name] = identity(path)
        command = build_command(ROOT, source_dir, "i686", release, jobs, payload, timestamp)
        build_log = output / "kernel-build.log"
        with build_log.open("wb") as log:
            result = subprocess.run(
                command, cwd=linux, stdout=log, stderr=subprocess.STDOUT, env=env
            )
        report["commands"].append(
            {"target": "physical", "argv": command, "returncode": result.returncode}
        )
        if result.returncode:
            raise ValueError(f"Kernel compilation failed. See {build_log}")
        report["kernel_stack_usage"]["physical"] = verify_stack(
            stage, linux / ".config", lock["stack_policy"], build_log
        )
        module = stage / "poulsback.ko"
        elf = build_targets.check_elf(module)
        if elf["type"] != 1:
            raise ValueError("Kernel module must be an ELF32 relocatable object")
        report["module_elf"] = {"physical/poulsback.ko": elf}
        report["modules"]["physical/poulsback.ko"] = identity(module)
        report["abi_pins"] = {
            name: identity(linux / name)
            for name in (".config", "Module.symvers", "include/generated/utsrelease.h")
        }
        package_module = (
            payload / "modules" / release / "kernel" / kernel_source.GMA500 / module.name
        )
        report["kernel_payload"] = {
            path.relative_to(payload).as_posix(): identity(path)
            for path in (
                payload / "boot/vmlinuz",
                package_module,
                payload / "headers/Module.symvers",
                payload / "boot/config",
                payload / "boot/System.map",
            )
        }
        report["module_signing_certificate"] = identity(linux / "certs/signing_key.x509")
        for relative, expected in {**source_files, **recipe_files}.items():
            if identity(ROOT / relative) != expected:
                raise ValueError("Project input changed during build: " + relative)
        for name, expected in report["staged_sources"].items():
            if identity(stage / name) != expected:
                raise ValueError("Staged source changed during build: " + name)
        if license_bytes() != notices:
            raise ValueError("License inputs changed during build")
        verify_toolchain(toolchain, env)
        report["status"] = "PASS_COMPILE_ONLY_REQUALIFICATION_REQUIRED"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--inputs", type=Path, required=True, help="Pinned Linux archive and signature"
    )
    parser.add_argument("--output", type=Path, required=True, help="New build output directory")
    parser.add_argument(
        "--series", choices=kernel_source.all_series(), default=kernel_source.SERIES
    )
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument(
        "--selfcheck",
        action="store_true",
        help="probe module: keep POULSBACK_SELFCHECK (never a product build)",
    )
    parser.add_argument(
        "--no-module-version",
        action="store_true",
        help="leave the commit out of the module, to compare the modules of two commits",
    )
    args = parser.parse_args()
    if args.output.resolve().is_relative_to(ROOT):
        parser.error("Use a new output directory outside the checkout")
    try:
        version = None
        if not args.no_module_version:
            source_dir = kernel_source.series_directory(args.series)
            lock = kernel_source.load_lock(source_dir)
            version = checkout_version((*project_sources(), *recipe_paths(source_dir, lock)))
            if version is None:
                print(
                    "No commit found (not a Git checkout?): the module has no version",
                    file=sys.stderr,
                )
        report = build_kernel(
            args.inputs,
            args.output,
            args.jobs,
            series=args.series,
            selfcheck=args.selfcheck,
            module_version=version,
        )
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
    print(
        json.dumps(
            {
                "status": report["status"],
                "kernel_release": report["kernel_release"],
                "module_version": report["module_version"],
                "modules": report["modules"],
                "selfcheck": report["selfcheck"],
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
