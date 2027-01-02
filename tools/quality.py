#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Standing quality gates: build lists, dead, test-only and unused code, globals
that should be static, warnings, clones, names of one GPU core in shared code and size. Current hits live in the debt
list (quality-debts.txt); a hit outside it, a count above it, or an entry that no
longer hits fails. Size is only reported. docs/development/tests.md#quality-gates owns the rules.
The clones gate skips const data initialisers (hardware word and register tables) whose
elements are only literals and named constants; code, table-shaped code included, counts.
Known limit: it does not run the preprocessor, so a non-static block-scope const array after an
#if/#else whose arms both close a brace reads as file scope and is skipped like a table.
A `const` that qualifies only an earlier declarator of the same declaration (`static int *const p = 0,
t[] = {...};`) also counts for the later table, which is then skipped.

usage: quality.py check [--gates G,G] [--inputs DIR] [--hits] [--kernel yes|no|full]   (make check)
       quality.py reach [--gates G,G] [--inputs DIR] [--hits]   (make check-reach)
       quality.py series --series SERIES [--inputs DIR]   (make check-series)
       quality.py ratchet --base REV      (pre-commit: no new debts)
       quality.py reconcile [--inputs DIR]   (merge maintenance: deletes and lowers only)

Build the Mesa archive, DDX and kernel module against the locked inputs (the module
against the prepared locked Linux tree; `--kernel full` builds the whole kernel).
Check the real libgallium and DDX links with --gc-sections, the
module's relocation graph from its loader-visible sections and LTO links that
fold the product's constant flags.
"""

import argparse
import collections
import concurrent.futures
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DEBTS = "quality-debts.txt"
# make check's gates (stale runs in check-project.py) and the slow ones that need the
# full links (make check-reach, make coverage).
CHECK_GATES = (
    "sources",
    "test-only",
    "tools",
    "static",
    "warning",
    "clones",
    "core-names",
    "size",
    "vendor-strings",
    "size-literals",
    "fs-pins",
)
REACH_GATES = ("dead", "test-reach", "never-runs")
# Every gate the list may name: these, stale (check-project.py), coverage (coverage.py).
ALL_GATES = (*CHECK_GATES, *REACH_GATES, "stale", "coverage")
COUNTED = {"clones", "core-names", "warning", "size-literals"}
# Report only: `check` prints their hits and never fails on them; the list holds none.
REPORTED = {"size"}
# Every hit fails: the list may hold no entry of these gates.
NO_DEBT = {"size-literals", "vendor-strings", "fs-pins"}
# The one clones waiver, same text with a different meaning: such an entry may be added
# or raised, and the label stays on `open:`.
SAME_TEXT = "SAME-TEXT"
# The files whose change changes what the gates find (the ratchet's exception).
GATE_TOOLS = ("tools/quality.py", "tools/coverage.py", "tools/check-project.py")
PRODUCT_DIRS = ("kernel", "src")
SUFFIXES = frozenset((".c", ".h", ".inc", ".cpp"))
FILE_LINES, FUNCTION_LINES, CLONE_TOKENS = 1500, 200, 50
# A debt ends with a closure label listed on `open:`, such as ddx-clones or SAME-TEXT.
ENDS = re.compile(r"[A-Za-z0-9][A-Za-z0-9.]*(?:-[A-Za-z0-9.]+)*")
WARNINGS = ("-Wmissing-prototypes", "-Wmissing-declarations", "-Wunused", "-Wshadow")
# Without inlining, the linker's section graph is the source call graph: a global
# whose callers were all inlined is not mistaken for dead code.
GRAPH = ("-fno-inline",)
# The never-runs gate: an LTO link of the whole component from its real roots, still without
# inlining or identical-code folding, so a function it drops is one the product's
# constant arguments make unreachable.
LTO = ("-O2", "-flto", "-fno-inline", "-fno-ipa-icf")
WARNING_KINDS = re.compile(
    r"-W(?:missing-prototypes|missing-declarations|shadow(?:=[\w-]+)?|unused[\w-]*)"
)
# The Gallium driver's source directory; its host fixtures are in tests/ below it.
OVERLAY = "src/gallium/mesa/poulsback"


class Debt:
    __slots__ = ("gate", "subject", "count", "ends", "reason", "line")

    def __init__(self, gate, subject, count, ends, reason, line):
        self.gate, self.subject, self.count = gate, subject, count
        self.ends, self.reason, self.line = ends, reason, line


def load_debts(root, merged=False):
    """Entries `GATE SUBJECT[=COUNT] ENDS REASON`, and `open: ID ...` and `closed: ID ...`
    lines: the labels a debt may end at, and those done. An ENDS on neither
    line, or an ID on both, is refused, so a step that closes moves from `open:` to
    `closed:` and its entries then fail. `merged`: a union-merged list (the ratchet's base
    right after a merge) counts a duplicate once, at its higher count, and is not judged on
    its lines; the list a commit stages must have no duplicate, no entry of a report-only
    gate and SAME-TEXT only on clones entries and `open:`."""
    debts, closed, declared = {}, set(), set()
    for number, raw in enumerate((root / DEBTS).read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith(("open:", "closed:")):
            (declared if line.startswith("open:") else closed).update(line.split()[1:])
            continue
        fields = line.split(None, 3)
        if len(fields) != 4:
            raise ValueError(f"{DEBTS}:{number}: expected GATE SUBJECT ENDS REASON")
        gate, subject, ends, reason = fields
        if gate not in ALL_GATES:
            raise ValueError(f"{DEBTS}:{number}: unknown gate {gate}")
        if not merged and gate in REPORTED:
            raise ValueError(f"{DEBTS}:{number}: {gate} is only reported: delete the entry")
        if not merged and ends == SAME_TEXT and gate != "clones":
            raise ValueError(f"{DEBTS}:{number}: {SAME_TEXT} waives clones only")
        count = 1
        if gate in COUNTED:
            subject, _, value = subject.rpartition("=")
            if not subject or not value.isdigit() or int(value) < 1:
                raise ValueError(f"{DEBTS}:{number}: {gate} needs SUBJECT=COUNT")
            count = int(value)
        if gate in NO_DEBT:
            raise ValueError(f"{DEBTS}:{number}: {gate} permits no debt entry")
        if not ENDS.fullmatch(ends):
            raise ValueError(f"{DEBTS}:{number}: ENDS must be an `open:` label: {ends}")
        if (gate, subject) in debts:
            if not merged:
                raise ValueError(f"{DEBTS}:{number}: duplicate entry {gate} {subject}")
            debts[gate, subject].count = max(debts[gate, subject].count, count)
            continue
        debts[gate, subject] = Debt(gate, subject, count, ends, reason, number)
    if not merged:
        if declared & closed:
            raise ValueError(
                f"{DEBTS}: on both open: and closed: {' '.join(sorted(declared & closed))}"
            )
        if SAME_TEXT in closed:
            raise ValueError(f"{DEBTS}: {SAME_TEXT} never closes")
        for debt in debts.values():
            if debt.ends not in declared and debt.ends not in closed:
                raise ValueError(
                    f"{DEBTS}:{debt.line}: {debt.ends} is on neither open: nor closed:"
                )
    return debts, closed


def compare(gates, hits, debts, closed):
    """Errors for hits outside the list, counts that changed and entries that no longer hit."""
    errors = []
    for gate in gates:
        found = hits.get(gate, {})
        listed = {d.subject: d for d in debts.values() if d.gate == gate}
        for subject, (count, detail) in sorted(found.items()):
            debt = listed.get(subject)
            if debt is None:
                errors.append(f"{gate} {subject}: new hit ({detail})")
            elif count > debt.count:
                errors.append(
                    f"{gate} {subject}: {count} hits, the list allows {debt.count} ({detail})"
                )
            elif count < debt.count:
                errors.append(
                    f"{DEBTS}:{debt.line}: {gate} {subject} fell to {count}: lower it to ={count}"
                )
        for subject, debt in sorted(listed.items()):
            if subject not in found:
                errors.append(
                    f"{DEBTS}:{debt.line}: {gate} {subject} no longer hits: delete the entry"
                )
            elif debt.ends in closed:
                errors.append(
                    f"{DEBTS}:{debt.line}: {gate} {subject} names {debt.ends}, which is closed"
                )
    return errors


def debt_lines(gate, found, debts):
    """The current hits in the list's format (known entries keep ENDS and REASON)."""
    for subject, (count, detail) in sorted(found.items()):
        debt = next((d for d in debts.values() if d.gate == gate and d.subject == subject), None)
        shown = f"{subject}={count}" if gate in COUNTED else subject
        yield f"{gate} {shown} {debt.ends if debt else '?'} {debt.reason if debt else detail}"


def reconcile_text(text, hits, computed, exists=lambda path: True):
    """The list with duplicate entries merged (the first line kept, with the highest count),
    entries of the `computed` gates that no longer hit deleted, entries of the other gates whose
    path is gone (EXISTS, stale_entries' rule) deleted, and counts lowered to the hits. It never
    adds an entry or raises a count, and a second run changes nothing."""
    out, first, changes = [], {}, collections.Counter()
    for line in text.splitlines(keepends=True):
        if line.startswith(("open:", "closed:")):
            out.append(line)  # the declared and done labels stay as written
            continue
        fields = line.split(None, 3)
        if len(fields) != 4 or fields[0] not in ALL_GATES:
            out.append(line)  # comments and anything load_debts refuses stay as they are
            continue
        gate, subject, ends, reason = fields
        count = 1
        if gate in COUNTED:
            subject, _, value = subject.rpartition("=")
            count = int(value) if value.isdigit() else 1
        if (gate, subject) in first:
            entry = first[gate, subject]
            entry[2] = max(entry[2], count)
            changes["duplicates merged"] += 1
            continue
        entry = [gate, subject, count, ends, reason.rstrip("\n")]
        first[gate, subject] = entry
        out.append(entry)
    result = []
    for item in out:
        if isinstance(item, str):
            result.append(item)
            continue
        gate, subject, count, ends, reason = item
        if gate not in computed and not exists(subject.partition(":")[0]):
            changes["entries of gone paths deleted"] += 1
            continue
        if gate in computed:
            if subject not in hits.get(gate, {}):
                changes["stale entries deleted"] += 1
                continue
            if hits[gate][subject][0] < count:
                count = hits[gate][subject][0]
                changes["counts lowered"] += 1
        shown = f"{subject}={count}" if gate in COUNTED else subject
        result.append(f"{gate} {shown} {ends} {reason}\n")
    return "".join(result), changes


# ---------------------------------------------------------------- C text


SCRUB = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\\n]|\\.)*\'', re.S)
C_TOKEN = re.compile(
    r"(?P<id>[A-Za-z_]\w*)|(?P<num>\.?\d(?:[eEpP][+-]|[\w.])*)|(?P<str>\"\"|'')"
    r"|(?P<op>->|\+\+|--|<<=|>>=|<<|>>|[-+*/%&|^!=<>]=|&&|\|\||\.\.\.|::|\S)"
)
KEYWORDS = frozenset(
    "auto break case char const continue default do double else enum extern float for goto if "
    "inline int long register restrict return short signed sizeof static struct switch typedef "
    "union unsigned void volatile while _Bool _Static_assert bool true false NULL".split()
)


def code_text(text, keep_directives=False):
    """Comments removed, strings emptied, normally preprocessor lines blanked; lines kept."""

    def scrub(match):
        value = match.group()
        if value[0] in "\"'":
            return value[0] * 2
        return "\n" * value.count("\n") if value.startswith("/*") else ""

    scrubbed = SCRUB.sub(scrub, text)
    if keep_directives:
        return scrubbed
    lines, directive = scrubbed.split("\n"), False
    for index, line in enumerate(lines):
        if directive or line.lstrip().startswith("#"):
            directive = line.rstrip().endswith("\\")
            lines[index] = ""
    return "\n".join(lines)


def c_tokens(text, keep_directives=False):
    """(token, kind, line) of code text; identifiers and literals keep their spelling."""
    tokens = []
    for number, line in enumerate(code_text(text, keep_directives).split("\n"), 1):
        for match in C_TOKEN.finditer(line):
            tokens.append((match.group(), match.lastgroup, number))
    return tokens


def functions(tokens):
    """(name, first line, last line) of every top-level function definition."""
    found, depth, start, index = [], 0, 0, 0
    while index < len(tokens):
        value = tokens[index][0]
        if value == "{" and depth == 0:
            name = None
            if (
                index
                and tokens[index - 1][0] == ")"
                and "=" not in (t[0] for t in tokens[start:index])
            ):
                level, back = 0, index - 1
                while back >= 0:
                    level += {")": 1, "(": -1}.get(tokens[back][0], 0)
                    if level == 0:
                        break
                    back -= 1
                if back > 0 and tokens[back - 1][1] == "id" and tokens[back - 1][0] not in KEYWORDS:
                    name = tokens[back - 1]
            close, level = index, 0
            while close < len(tokens):
                level += {"{": 1, "}": -1}.get(tokens[close][0], 0)
                if level == 0:
                    break
                close += 1
            if name:
                found.append((name[0], name[2], tokens[min(close, len(tokens) - 1)][2]))
            index, start = close + 1, close + 1
            continue
        if value == "{":
            depth += 1
        elif value == "}":
            depth -= 1
            if depth == 0:
                start = index + 1
        elif value == ";" and depth == 0:
            start = index + 1
        index += 1
    return found


def product_files(root):
    """Product sources: kernel/ and src/, without the overlay's test_* fixtures."""
    return [
        path.relative_to(root).as_posix()
        for top in PRODUCT_DIRS
        for path in sorted((root / top).rglob("*"))
        if path.is_file() and path.suffix in SUFFIXES and not path.name.startswith("test_")
    ]


# vendor-strings: text the product shows (C string literals in kernel/, src/ and include/) never
# names the vendor driver. Comments, tests and docs are outside this gate.
VENDOR_NAME = re.compile(r"emgd", re.I)
INCLUDE_LINE = re.compile(r"[ \t]*#[ \t]*include(?:_next)?[ \t]*\Z")


def string_literals(text):
    """(first line, last line, text) of each C string literal; adjacent literals, with only
    whitespace and comments between them, are one. An #include's "name" is not a literal."""
    found, line, scanned, joining = [], 1, 0, False
    for match in SCRUB.finditer(text):
        start, value = match.start(), match.group()
        gap = text[scanned:start]
        line += gap.count("\n")
        first, scanned = line, match.end()
        line += value.count("\n")
        joining = joining and not gap.replace("\\\n", "").strip()
        if value.startswith(("//", "/*")):
            continue
        if value[0] == "'" or INCLUDE_LINE.fullmatch(text[text.rfind("\n", 0, start) + 1 : start]):
            joining = False
        elif joining:
            found[-1] = (found[-1][0], line, found[-1][2] + value[1:-1])
        else:
            found.append((first, line, value[1:-1]))
            joining = True
    return found


def gate_vendor_strings(root, texts):
    """The vendor driver's name in product string literals, one hit per literal (no debt)."""
    texts, include = dict(texts), root / "include"
    for path in sorted(include.rglob("*")) if include.is_dir() else ():
        if path.is_file() and path.suffix in SUFFIXES:
            texts[path.relative_to(root).as_posix()] = path.read_text(errors="replace")
    hits = {}
    for relative, text in sorted(texts.items()):
        if not (is_product(relative) or relative.startswith("include/")):
            continue
        for first, last, value in string_literals(text):
            match = VENDOR_NAME.search(value)
            if match:
                shown = value[max(match.start() - 30, 0) : match.end() + 30]
                lines = str(first) if first == last else f"{first}-{last}"
                detail = f'user-visible string names {match[0]}: "{shown}"'
                hits[f"{relative}:{lines}"] = (1, detail)
    return hits


def is_product(relative):
    path = PurePosixPath(relative)
    return (
        path.parts[0] in PRODUCT_DIRS
        and path.suffix in SUFFIXES
        and not path.name.startswith("test_")
    )


# ---------------------------------------------------------------- host gates


HW_ID = re.compile(r"\bHW-[A-Z0-9]+-\d{3}\b")
DIMENSION = re.compile(r"(?:.*_)?(?:width|height)\d*\Z")
PLATFORM_DIMENSION = re.compile(
    r"(?:.*_)?(?:width|height|hdisplay|vdisplay|xres|yres|pitch|pitches|stride)(?:_bytes|_pixels)?\d*\Z",
    re.I,
)
PHYSICAL = re.compile(
    r"(?:.*_)?(?:phys|paddr|phys_addr|phys_base|physical_address|physical_base|aperture_start|aperture_base|aperture_bytes|aperture_size|gatt_start|gatt_base|gtt_start|gtt_base|stolen_base|stolen_size|stolen_bytes)\d*\Z",
    re.I,
)
# Below the smallest scanout pitch alignment: a buffer's one row or a vertex
# stride in src/gallium/, never a panel dimension, pitch or aperture.
GALLIUM_STRUCTURAL_LIMIT = 64
# The reference panels' mode width and pitch: a platform file may not spell them
# in any expression, not only next to a dimension name.
REFERENCE_PANEL_LITERALS = frozenset((1280, 5120))
OPERAND_START = {"(", "[", "{", "}", ";", ",", "=", "==", "&&", "||", "!", "?", ":", "return"}
OPERAND_END = {")", "]", "}", ";", ",", "&&", "||", "?", ":"}


def dimension_operand(tokens, start, platform=False):
    """A parenthesized literal or variable/member path, without arithmetic or calls."""
    index, parens = start, 0
    while index < len(tokens) and tokens[index][0] == "(":
        if platform:
            close = index + 1
            while close < len(tokens) and (tokens[close][1] == "id" or tokens[close][0] == "*"):
                close += 1
            if (
                close > index + 1
                and close + 1 < len(tokens)
                and tokens[close][0] == ")"
                and tokens[close + 1][1] in ("id", "num")
            ):
                index = close + 1
                continue
        index, parens = index + 1, parens + 1
    if index < len(tokens) and tokens[index][0] in ("+", "-"):
        index += 1
        if index == len(tokens) or tokens[index][1] != "num":
            return None
    if index == len(tokens) or tokens[index][1] not in ("id", "num"):
        return None
    value, kind, _ = tokens[index]
    index += 1
    if kind == "id":
        while index < len(tokens):
            if tokens[index][0] == "[":
                depth = 1
                index += 1
                while index < len(tokens) and depth:
                    depth += {"[": 1, "]": -1}.get(tokens[index][0], 0)
                    index += 1
                if depth:
                    return None
            elif (
                index + 1 < len(tokens)
                and tokens[index][0] in (".", "->")
                and tokens[index + 1][1] == "id"
            ):
                value = tokens[index + 1][0]
                index += 2
            else:
                break
        dimension = PLATFORM_DIMENSION if platform else DIMENSION
        kind = (
            "dimension"
            if dimension.fullmatch(value) or (platform and PHYSICAL.fullmatch(value))
            else "other"
        )
    for _ in range(parens):
        if index == len(tokens) or tokens[index][0] != ")":
            return None
        index += 1
    return index, kind


def zero_literal(tokens):
    return all(
        re.fullmatch(r"(?:0+|0[xX]0+)[uUlL]*", value) for value, kind, _ in tokens if kind == "num"
    )


def integer_values(tokens):
    """The operand's integer literals; None when one is not an integer."""
    try:
        return [
            int(re.sub(r"[uUlL]+\Z", "", value), 0) for value, kind, _ in tokens if kind == "num"
        ]
    except ValueError:
        return None


def structural_literal(relative, tokens):
    """Zero is unset everywhere; src/gallium/ also has rows and strides under a pitch."""
    if zero_literal(tokens):
        return True
    values = integer_values(tokens)
    return bool(
        relative.startswith("src/gallium/")
        and values
        and all(value < GALLIUM_STRUCTURAL_LIMIT for value in values)
    )


def gate_size_literals(root, texts):
    """Size policies and platform facts require a real same-line hardware citation."""
    facts = set()
    for hardware in sorted((root / "docs/re").glob("register*.md")):
        for line in hardware.read_text(encoding="utf-8").splitlines():
            if line.startswith(("### HW-", "**HW-")):
                facts.update(HW_ID.findall(line.split(" — ", 1)[0].split(":**", 1)[0]))
            elif line.startswith("| "):
                # A register table row defines the fact named in its first (ID) cell.
                facts.update(HW_ID.findall(line[2:].split(" | ", 1)[0]))
    hits = {}
    for relative, text in texts.items():
        if not is_product(relative):
            continue
        platform = relative.startswith(("kernel/", "src/xorg/", "src/gallium/"))
        cited = set()
        for match in SCRUB.finditer(text):
            if match.group().startswith(("//", "/*")):
                first = text.count("\n", 0, match.start()) + 1
                cited.update(
                    first + offset
                    for offset, line in enumerate(match.group().splitlines())
                    if facts.intersection(HW_ID.findall(line))
                )
        tokens, endings, comparisons = (
            c_tokens(text, keep_directives=True),
            {},
            collections.defaultdict(list),
        )
        for index in range(len(tokens)):
            if platform or index == 0 or tokens[index - 1][0] in OPERAND_START:
                operand = dimension_operand(tokens, index, platform)
                if operand:
                    endings.setdefault(operand[0], (operand[1], index))
        for index, (value, _, line) in enumerate(tokens):
            if value not in ({"==", "!=", "="} if platform else {"=="}) or line in cited:
                continue
            right = dimension_operand(tokens, index + 1, platform)
            if right and (right[0] == len(tokens) or tokens[right[0]][0] in OPERAND_END):
                left, first = endings.get(index, (None, index))
                if {left, right[1]} == {"dimension", "num"} and (
                    value != "=" or left == "dimension"
                ):
                    literal = tokens[first:index] if left == "num" else tokens[index + 1 : right[0]]
                    # An unset/invalid or structural value is not a platform mode/address.
                    if platform and structural_literal(relative, literal):
                        continue
                    comparisons[line].append(
                        "".join(token[0] for token in tokens[first : right[0]])
                    )
        if platform:
            for index, (value, kind, line) in enumerate(tokens):
                if value != "define" or index == 0 or tokens[index - 1][0] != "#" or line in cited:
                    continue
                left = dimension_operand(tokens, index + 1, True)
                right = dimension_operand(tokens, index + 2, True)
                if (
                    left
                    and right
                    and left[1] == "dimension"
                    and right[1] == "num"
                    and (right[0] == len(tokens) or tokens[right[0]][2] != line)
                    and not structural_literal(relative, tokens[index + 2 : right[0]])
                ):
                    comparisons[line].append(
                        "".join(token[0] for token in tokens[index - 1 : right[0]])
                    )
            for index, (value, _, line) in enumerate(tokens):
                if (
                    value
                    not in (
                        "ioremap",
                        "ioremap_wc",
                        "ioremap_uc",
                        "ioremap_nocache",
                        "memremap",
                        "ioport_map",
                    )
                    or line in cited
                ):
                    continue
                if index + 1 >= len(tokens) or tokens[index + 1][0] != "(":
                    continue
                address = dimension_operand(tokens, index + 2, True)
                if (
                    address
                    and address[1] == "num"
                    and address[0] < len(tokens)
                    and tokens[address[0]][0] == ","
                    and not structural_literal(relative, tokens[index + 2 : address[0]])
                ):
                    comparisons[line].append(
                        "".join(token[0] for token in tokens[index : address[0]])
                    )
            # A mode table's row names its mode; it is no policy for one panel.
            named = set(comparisons) | {line for value, _, line in tokens if value == "DRM_MODE"}
            for token in tokens:
                value, kind, line = token
                if (
                    kind == "num"
                    and line not in cited | named
                    and set(integer_values([token]) or ()) & REFERENCE_PANEL_LITERALS
                ):
                    comparisons[line].append(value)
        definitions = functions(tokens)
        for line, expressions in comparisons.items():
            name = next(
                (name for name, first, last in definitions if first <= line <= last), "global"
            )
            subject = f"{relative}:{name}:" + ",".join(expressions)
            count = hits.get(subject, (0, ""))[0]
            hits[subject] = (count + 1, f"line {line}: literal needs a same-line hardware fact ID")
    return hits


def gate_size(root, texts):
    hits = {}
    for relative, text in texts.items():
        lines = text.count("\n") + (not text.endswith("\n"))
        if lines > FILE_LINES:
            hits[relative] = (1, f"{lines} lines > {FILE_LINES}")
        longest = {}
        for name, first, last in functions(c_tokens(text)):
            longest[name] = max(longest.get(name, 0), last - first + 1)
        for name, length in longest.items():
            if length > FUNCTION_LINES:
                hits[f"{relative}:{name}"] = (1, f"{length} lines > {FUNCTION_LINES}")
    return hits


# A const data initialiser holds only literals, named constants (identifiers not followed by
# `(`), designators, braces, commas and these operators with grouping parentheses.
DATA_KEYWORDS = frozenset(
    "true false NULL bool char short int long signed unsigned float double _Bool".split()
)
TYPE_KEYWORDS = frozenset(("struct", "union", "enum"))
DATA_TOKENS = frozenset(
    ("|", "&", "<<", ">>", "+", "-", "~", "*", ",", "{", "}", "[", "]", "(", ")", "...")
)
ENUM_TOKENS = frozenset(("|", "&", "<<", ">>", "+", "-", "~", "*", ",", "=", "(", ")"))


def literal_initialiser(tokens, first, last):
    """Whether tokens[first..last], the braces of an initialiser, are data: no call or macro
    invocation, sizeof, ?:, statement keyword, cast to a pointer or compound literal."""
    for index in range(first, last + 1):
        value, kind, _ = tokens[index]
        before = tokens[index - 1][0] if index > first else ""
        after = tokens[index + 1][0] if index < last else ""
        if kind in ("num", "str"):
            continue
        if kind == "id":
            if (value in KEYWORDS and value not in DATA_KEYWORDS) or after == "(":
                return False
        elif value == "(" and after == "{":
            return False
        elif value == ")" and (before == "*" or after == "{"):
            return False
        elif value == ".":
            if index == last or tokens[index + 1][1] != "id":
                return False
        elif value == "=":
            field = (
                index - 1 > first and tokens[index - 2][0] == "." and tokens[index - 1][1] == "id"
            )
            if not (before == "]" or field):
                return False
        elif value not in DATA_TOKENS:
            return False
    return True


def enumerators(tokens, first, last):
    """Whether tokens[first..last], the braces of an enum body, are only enumerators: names,
    `= value`, commas, and the data operators of a const initialiser with grouping parentheses.
    A call, macro invocation, sizeof, ?:, comparison or pointer cast makes the body code."""
    for index in range(first + 1, last):
        value, kind, _ = tokens[index]
        if kind in ("num", "str"):
            continue
        if kind == "id":
            if (value in KEYWORDS and value not in DATA_KEYWORDS) or tokens[index + 1][0] == "(":
                return False
        elif value == ")" and tokens[index - 1][0] == "*":
            return False
        elif value not in ENUM_TOKENS:
            return False
    return True


def declared_const(header):
    """Whether `const` qualifies the declaration: one outside every pair of parentheses, so a
    parameter or sizeof operand of an earlier declarator does not make a later table const."""
    depth = 0
    for value in header:
        depth += {"(": 1, ")": -1}.get(value, 0)
        if value == "const" and depth == 0:
            return True
    return False


def data_initialisers(tokens):
    """(first, last) token indices of the braces of each const data initialiser: a declaration
    with `const` before its `=`, at file scope or `static`, whose initialiser is only data;
    and of each enum body that lists only enumerators (a table of named constants).
    A struct, union or enum body inside a declaration is part of its header, not its words."""
    found, stack, header, index = [], [], [], 0
    while index < len(tokens):
        value = tokens[index][0]
        if value == "=" and index + 1 < len(tokens) and tokens[index + 1][0] == "{":
            close, level = index + 1, 0
            while close < len(tokens):
                level += {"{": 1, "}": -1}.get(tokens[close][0], 0)
                if level == 0:
                    break
                close += 1
            if (
                declared_const(header)
                and (not stack or "static" in header)
                and close < len(tokens)
                and literal_initialiser(tokens, index + 1, close)
            ):
                found.append((index + 1, close))
                index, header = close + 1, []
                continue
        if (
            value == "{"
            and index > 0
            and (
                tokens[index - 1][0] == "enum"
                or (index > 1 and tokens[index - 1][1] == "id" and tokens[index - 2][0] == "enum")
            )
        ):
            close, level = index, 0
            while close < len(tokens):
                level += {"{": 1, "}": -1}.get(tokens[close][0], 0)
                if level == 0:
                    break
                close += 1
            if close < len(tokens) - 1 and enumerators(tokens, index, close):
                found.append((index, close))
        if value == "{":
            tagged = (
                index > 1 and tokens[index - 1][1] == "id" and tokens[index - 2][0] in TYPE_KEYWORDS
            )
            body = tokens[index - 1][0] in TYPE_KEYWORDS or tagged
            stack.append((body, header))
            header = []
        elif value == "}":
            body, outer = stack.pop() if stack else (False, [])
            header = [*outer, "{}"] if body else []
        elif value == ";":
            header = []
        else:
            header.append(value)
        index += 1
    return found


def clone_sequence(tokens):
    """TOKENS as the clones gate compares them: names and literals by their kind alone."""
    return [
        value if kind == "op" or value in KEYWORDS else kind.upper() for value, kind, _ in tokens
    ]


def gate_clones(root, texts, window=CLONE_TOKENS):
    """Type-2 clones: windows of `window` tokens equal after identifiers and literals
    are normalized. A file's count is its maximal cloned regions. A window that overlaps a
    const data initialiser (data_initialisers) is skipped, never spliced across it."""
    index = collections.defaultdict(list)
    for relative, text in texts.items():
        tokens = c_tokens(text)
        sequence = clone_sequence(tokens)
        hidden = [0] * (len(sequence) + 1)
        for first, last in data_initialisers(tokens):
            for position in range(first, last + 1):
                hidden[position + 1] = 1
        for position in range(len(sequence)):
            hidden[position + 1] += hidden[position]
        for start in range(len(sequence) - window + 1):
            if hidden[start + window] != hidden[start]:
                continue
            index[tuple(sequence[start : start + window])].append((relative, start))
    cloned = collections.defaultdict(set)
    partners = collections.defaultdict(set)
    for places in index.values():
        if len(places) < 2:
            continue
        for relative, start in places:
            others = [(r, s) for r, s in places if r != relative or abs(s - start) >= window]
            if others:
                cloned[relative].update(range(start, start + window))
                partners[relative].update(r for r, _ in others)
    hits = {}
    for relative, positions in cloned.items():
        ordered = sorted(positions)
        regions = 1 + sum(b != a + 1 for a, b in zip(ordered, ordered[1:]))
        shown = ", ".join(sorted(partners[relative] - {relative})[:3]) or "itself"
        hits[relative] = (regions, f"{regions} cloned regions of >= {window} tokens; with {shown}")
    return hits


# core-names: SGX535 and SGX545 in code that serves both (docs/architecture/gpu-cores.md). Only the
# SGX535 has a 2D core, so sgx535_2d_ says no more than that.
CORE_NAME = re.compile(r"sgx5[34]5(?!_2d_)", re.I)
CORE_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"[^"\n]*(sgx5[34]5)(?!_2d_)', re.I | re.M)
# The places that tell the cores apart: each core's record and tables, side by side, and the chips
# that name a record.
CORE_TABLES = frozenset(
    (
        "kernel/engine/poulsback_gpu.c",
        "kernel/engine/poulsback_gpu.h",
        "kernel/engine/poulsback_mk_image.h",
        "kernel/engine/poulsback_regtable.c",
        "kernel/engine/poulsback_regtable.h",
        "kernel/gma500/cdv_device.c",
        "kernel/gma500/oaktrail_device.c",
        "kernel/gma500/psb_device.c",
        "kernel/integration/poulsback_tunnel_creek.c",
        "kernel/memory/poulsback_code_check.c",
        "kernel/memory/poulsback_code_check.h",
        "kernel/memory/poulsback_vm_layout.c",
        "kernel/memory/poulsback_vm_layout.h",
        "src/compiler/use_encode.c",
        "src/raster/poulsback_gpu_caps.h",
        "src/raster/sgx_frame_core.h",
    )
)


def gate_core_names(texts):
    """A product file's names of one GPU core, includes of its files too, outside CORE_TABLES and
    that core's own files, whose name or folder begins with it. Comments and strings are free."""
    hits = {}
    for relative, text in texts.items():
        own = any(part.startswith(("sgx535", "sgx545")) for part in PurePosixPath(relative).parts)
        if own or relative in CORE_TABLES:
            continue
        found = CORE_NAME.findall(code_text(text, keep_directives=True)) + CORE_INCLUDE.findall(
            re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        )
        if found:
            count = len(found)
            hits[relative] = (count, f"{count} names of one GPU core in code that serves both")
    return hits


def load_tool(root, name, directory="tools"):
    path = root / directory / name
    spec = importlib.util.spec_from_file_location("poulsback_" + path.stem.replace("-", "_"), path)
    module = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(path.parent))
    try:
        spec.loader.exec_module(module)
    finally:
        sys.path.remove(str(path.parent))
    return module


INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)


def included_by_mesa(root):
    """The driver's headers that its patches let Mesa's own files include."""
    return [
        f"{OVERLAY}/{name}"
        for path in sorted((root / OVERLAY).parent.glob("patches/*.patch"))
        for name in re.findall(
            r'^\+[ \t]*#[ \t]*include[ \t]*"poulsback/([^"]+)"', path.read_text("utf-8"), re.M
        )
    ]


class BuildLists:
    """What each builder names: module, Mesa archive, DDX (products); host suites and
    the overlay's Meson tests (tests). Includes are followed by name."""

    def __init__(self, root):
        self.root = root
        kernel = load_tool(root, "build-kernel.py")
        staged = {path.name: path.relative_to(root).as_posix() for path in kernel.project_sources()}
        self.kernel_objects = kernel.module_objects(root=root)
        self.kernel_staged = staged
        module = [staged[name[:-2] + ".c"] for name in self.kernel_objects]
        text = (root / OVERLAY / "meson.build").read_text(encoding="utf-8")
        block = re.search(r"libpoulsback\s*=\s*static_library\((.*?)\n\)", text, re.S).group(1)
        names = re.findall(
            r"'([^']+\.c)'",
            re.search(r"^poulsback_sources = files\((.*?)^\)", text, re.S | re.M).group(1),
        )
        # a c_args entry is a string or a string variable of the file (poulsback_selfcheck)
        # poulsback_one_piece, added to the list, is empty with -Dbuild-tests=true, as in the gates
        strings = dict(re.findall(r"^(\w+)\s*=\s*'([^']*)'\s*$", text, re.M))
        self.mesa_c_args = [
            quoted or strings[variable]
            for quoted, variable in re.findall(
                r"'([^']+)'|(\w+)", re.search(r"c_args\s*:\s*\[(.*?)\]", block, re.S).group(1)
            )
        ]
        self.mesa = [self.meson_path(name) for name in names]
        ddx_common = sorted(p.relative_to(root).as_posix() for p in (root / "src/xorg").glob("*.c"))
        self.ddx = [*ddx_common, "src/xorg/server/xorg/compat.c"]
        self.ddx_xlibre = [*ddx_common, "src/xorg/server/xlibre/compat.c"]
        va_builder = load_tool(root, "build-va.py")
        self.va = [*va_builder.VA_SOURCES, *va_builder.DRAW_SOURCES]
        # the sources both meson files build; a comment's file names are not sources
        meson_all = {
            self.meson_path(n, directory)
            for directory in (OVERLAY, OVERLAY + "/tests")
            if (root / directory / "meson.build").is_file()
            for n in re.findall(
                r"([\w./-]+\.(?:cpp|c))(?![\w.])",
                meson_expanded(
                    re.sub(r"#[^\n]*", "", (root / directory / "meson.build").read_text("utf-8"))
                ),
            )
        }
        userspace = load_tool(root, "build-userspace.py")
        self.components = {}
        host = set()
        for name, (sources, test) in userspace.COMPONENTS.items():
            paths = [userspace.component_source(s) for s in sources] + [
                userspace.component_test(test)
            ]
            relatives = [p.relative_to(root).as_posix() for p in paths]
            self.components[name] = (relatives, userspace.component_options(name))
            host.update(relatives)
        self.userspace = userspace
        self.product_seeds = {
            "module": module,
            "mesa": self.mesa + included_by_mesa(root),
            "ddx": self.ddx,
            "ddx-xlibre": self.ddx_xlibre,
            "va": self.va,
        }
        # Test builders: every C file under tests/ and the overlay's fixtures, and the
        # product files a Python builder in tools/ or tests/ names.
        tests = [p for p in (root / "tests").rglob("*") if p.is_file() and p.suffix in SUFFIXES]
        tests += sorted(p for p in (root / OVERLAY / "tests").rglob("*") if p.is_file())
        named = set()
        for script in [*(root / "tools").glob("*.py"), *(root / "tests").rglob("*.py")]:
            text = script.read_text(encoding="utf-8", errors="replace")
            named.update(
                PurePosixPath(n).name for n in re.findall(r"[\w./-]+\.(?:c|cpp|h|inc)\b", text)
            )
        scripted = [r for r in product_files(root) if PurePosixPath(r).name in named]
        self.test_seeds = sorted(
            host
            | (meson_all - set(self.mesa))
            | {p.relative_to(root).as_posix() for p in tests}
            | set(scripted)
        )

    def meson_path(self, name, directory=OVERLAY):
        """NAME of a meson.build in DIRECTORY (the overlay or its tests/) as a repository path."""
        if name.startswith(("compiler/", "raster/")):
            return "src/" + name
        local = posixpath.normpath(f"{directory}/{name}")
        if (self.root / local).is_file():
            return local
        found = sorted(
            p.relative_to(self.root).as_posix() for p in (self.root / "tests").rglob(name)
        )
        return found[0] if found else local

    def closure(self, seeds):
        by_name = collections.defaultdict(list)
        for top in ("kernel", "src", "include", "tests"):
            for path in (self.root / top).rglob("*"):
                if path.is_file() and path.suffix in SUFFIXES:
                    by_name[path.name].append(path.relative_to(self.root).as_posix())
        seen, stack = set(seeds), list(seeds)
        while stack:
            relative = stack.pop()
            text = (self.root / relative).read_text(encoding="utf-8", errors="replace")
            for name in INCLUDE.findall(text):
                local = (PurePosixPath(relative).parent / name).as_posix()
                if (self.root / local).is_file():
                    targets = [os.path.normpath(local)]
                else:
                    candidates = by_name.get(PurePosixPath(name).name, [])
                    targets = [c for c in candidates if c.endswith(name)]
                for target in targets:
                    if target not in seen:
                        seen.add(target)
                        stack.append(target)
        return seen


def gate_sources(root, lists, products):
    built = set()
    for seeds in lists.product_seeds.values():
        built |= lists.closure(seeds)
    tested = lists.closure(lists.test_seeds)
    sources, test_only = {}, {}
    for relative in products:
        if relative in built:
            continue
        if relative in tested:
            test_only[relative] = (1, "only test builds compile or include it")
        else:
            sources[relative] = (1, "no build list names it and no built file includes it")
    return sources, test_only, built


GENERIC_NAMES = frozenset(("README.md", "MANIFEST.json", "Makefile", "__init__.py", "meson.build"))
NAMED_SUFFIXES = (
    ".py",
    ".c",
    ".cpp",
    ".h",
    ".inc",
    ".json",
    ".jsonl",
    ".bin",
    ".frag",
    ".vert",
    ".txt",
    ".sh",
)


class References:
    """The tools/ and tests/ files a text names: by path, by a file name no other file
    has, or by `import NAME`. A named directory that runs nothing (data such as
    tests/compiler, or headers such as tests/kernel/vm-mocks) names its files."""

    def __init__(self, files):
        self.files = files
        self.by_name = collections.defaultdict(list)
        for name in files:
            self.by_name[PurePosixPath(name).name].append(name)
        self.modules = {PurePosixPath(n).stem: n for n in files if n.endswith(".py")}
        # A directory whose whole subtree runs nothing (data, or headers an -I names).
        subtree = collections.defaultdict(set)
        for name in files:
            for parent in PurePosixPath(name).parents:
                subtree[str(parent)].add(PurePosixPath(name).suffix)
        runnable = {".py", ".sh", ".c", ".cpp"}
        self.directories = sorted(
            d for d, suffixes in subtree.items() if "/" in d and not suffixes & runnable
        )

    def __call__(self, text, own=None):
        found = {name for name in self.files if name in text}
        for directory in self.directories:
            if re.search(re.escape(directory) + r"(?![\w.-])", text):
                found.update(n for n in self.files if n.startswith(directory + "/"))
        for token in set(re.findall(r"[\w.-]+", text)):
            owners = self.by_name.get(token, ())
            if len(owners) == 1 and token not in GENERIC_NAMES and token.endswith(NAMED_SUFFIXES):
                found.add(owners[0])
        for module in re.findall(r"^\s*(?:import|from)\s+(\w+)", text, re.M):
            if module in self.modules:
                found.add(self.modules[module])
        found.discard(own)
        return found


def meson_expanded(text):
    """Meson text plus the file names its `foreach` loops build by concatenation
    (`'test_nir_fragment_' + variant + '.c'`)."""
    built = []
    loop = r"^\s*foreach\s+(\w+)\s*:\s*\[([^\]]*)\]\s*$(.*?)^\s*endforeach"
    for variable, values, body in re.findall(loop, text, re.M | re.S):
        items = re.findall(r"'([^']*)'", values)
        for prefix, suffix in re.findall(
            r"'([^']*)'\s*\+\s*" + variable + r"\s*\+\s*'([^']*)'", body
        ):
            built += [prefix + item + suffix for item in items]
    return text + "\n" + "\n".join(built)


def local_entrypoints(root):
    """The package recipes also call driver tools."""
    return "\n".join(
        re.sub(r"(?:^|\s)#.*$", "", line)
        for path in sorted((root / "packaging").rglob("*"))
        if path.is_file() and path.suffix in (".py", ".sh")
        for line in path.read_text(encoding="utf-8").splitlines()
    )


def gate_tools(root, lists, product, entrypoints):
    """The tools gate. A tool is used when a make recipe, AGENTS.md's command table or a
    package recipe runs it, or a used tool loads it; what a used tool names (helpers, oracles, data) is used too. A test runs from a
    build list, unittest discovery or a declared recipe, and is used only when
    its subject is a used tool or live product code (`product`: built sources and the
    product's other inputs); data and headers are used when used
    code names or includes them."""
    files = sorted(
        p.relative_to(root).as_posix() for top in ("tools", "tests") for p in (root / top).rglob("*")
        if p.is_file() and "__pycache__" not in p.parts and p.suffix != ".md"
    )  # fmt: skip
    names = References(files)
    text = {f: (root / f).read_text(encoding="utf-8", errors="replace") for f in files}
    edges = {f: names(text[f], f) for f in files}
    agents = (root / "AGENTS.md").read_text(encoding="utf-8")
    sources = [
        (root / "Makefile").read_text(encoding="utf-8"),
        agents[agents.find("## Commands") :],
        entrypoints,
    ]
    roots = set().union(*(names(source) for source in sources))
    used, stack = set(), [f for f in roots if f.startswith("tools/")]
    while stack:
        name = stack.pop()
        if name not in used:
            used.add(name)
            # A used tool's helpers, oracles and data; tests still need a used subject.
            stack += [g for g in edges[name] if not PurePosixPath(g).name.startswith("test_")]
    meson = "\n".join(
        path.read_text(encoding="utf-8")
        for path in (root / OVERLAY / "meson.build", root / OVERLAY / "tests/meson.build")
        if path.is_file()
    )
    runners = {f for f in files if re.fullmatch(r"tests/(?:project|unit)/test_[^/]*\.py", f)}
    runners |= {f for f in roots if f.startswith("tests/")} | names(meson_expanded(meson))
    subjects = {}
    for relatives, _ in lists.components.values():
        for relative in relatives:
            if relative.startswith("tests/"):
                subjects.setdefault(relative, set()).update(r for r in relatives if is_product(r))
    product_names = {
        PurePosixPath(n).name: n for n in product if PurePosixPath(n).name not in GENERIC_NAMES
    }
    closures = {}

    def includes(name):
        """What a C test's compile includes (a test it includes counts with its subject)."""
        if name not in closures:
            closures[name] = lists.closure([name]) if name.endswith((".c", ".cpp")) else set()
        return closures[name]

    def subject(name):
        if not name.endswith((".py", ".c", ".cpp")):
            return True
        if name.endswith(".py") and not PurePosixPath(name).name.startswith("test_"):
            return True  # a module of the used test that names it
        named = subjects.get(name) or {
            product_names[n] for n in re.findall(r"[\w.-]+", text[name]) if n in product_names
        }
        named |= {n for n in product if n in text[name]} | (includes(name) & product)
        return bool(named & product) or any(
            g in used and g.startswith("tools/") for g in edges[name]
        )

    changed = True
    while changed:
        changed = False
        for name in files:
            if name in used or name.startswith("tools/"):
                continue
            run = name in runners or any(name in edges[g] for g in used)
            if run and subject(name):
                used.add(name)
                changed = True
        # What a used test's compile includes (a mock header a product file names).
        for name in [n for n in used if n.startswith("tests/") and n.endswith((".c", ".cpp"))]:
            for included in includes(name):
                if included.startswith("tests/") and included not in used:
                    used.add(included)
                    changed = True
    return {
        f: (1, "nothing runs it, or it serves only unused tools or dead code")
        for f in files
        if f not in used
    }


# ---------------------------------------------------------------- ELF


def run(argv, **kwargs):
    return subprocess.run(argv, check=True, capture_output=True, text=True, **kwargs).stdout


def elf_sections(path):
    sections = {}
    for match in re.finditer(r"^\s*\[\s*(\d+)\]\s+(\S+)", run(["readelf", "-SW", str(path)]), re.M):
        sections[int(match.group(1))] = match.group(2)
    return sections


def elf_symbols(path):
    """Num -> (name, type, bind, visibility, section index or None)."""
    symbols = {}
    for line in run(["readelf", "-sW", str(path)]).splitlines():
        fields = line.split()
        if len(fields) < 7 or not fields[0].endswith(":") or not fields[0][:-1].isdigit():
            continue
        name = fields[7] if len(fields) > 7 else ""
        ndx = int(fields[6]) if fields[6].isdigit() else None
        symbols[int(fields[0][:-1])] = (name, fields[3], fields[4], fields[5], ndx)
    return symbols


def elf_relocations(path):
    """Target section name -> referenced symbol numbers."""
    edges, current = collections.defaultdict(list), None
    for line in run(["readelf", "-rW", str(path)]).splitlines():
        match = re.match(r"Relocation section '\.rela?(\.[^']*|[^'.][^']*)' at", line)
        if match:
            current = match.group(1)
            continue
        fields = line.split()
        if current and len(fields) >= 3 and re.fullmatch(r"[0-9a-f]{8,16}", fields[0]):
            info = int(fields[1], 16)
            edges[current].append(info >> (32 if len(fields[1]) > 8 else 8))
    return edges


def symbol_pairs(path):
    """(function name, its source file as DWARF names it) of every function (nm -l). A
    linked library may hold two static functions of one name."""
    pairs = []
    for line in run(["nm", "-l", "--defined-only", str(path)]).splitlines():
        fields = line.split("\t")
        head = fields[0].split()
        if len(head) == 3 and head[1] in "TtWw" and len(fields) > 1:
            pairs.append((head[2], fields[1].rsplit(":", 1)[0]))
    return pairs


def symbol_files(path):
    """Function name -> source file, for one object (its names are unique)."""
    return dict(symbol_pairs(path))


CLONE_SUFFIX = re.compile(r"\.(?:cold|part|isra|constprop|lto_priv|localalias)(?:\.\d+)*$")


def base_name(symbol):
    while True:
        stripped = CLONE_SUFFIX.sub("", symbol)
        if stripped == symbol:
            return symbol
        symbol = stripped


class ObjectFacts:
    """Functions, globals and undefined references of one relocatable object."""

    def __init__(self, path, source, prefix_map):
        self.path, self.source = path, source
        self.sections = elf_sections(path)
        self.symbols = elf_symbols(path)
        self.files = symbol_files(path)
        locations = {name: prefix_map(file) for name, file in self.files.items()}
        self.functions = {}  # symbol -> (section name, repository path)
        self.globals, self.undefined = {}, set()
        for name, kind, bind, _, ndx in self.symbols.values():
            if ndx is None:
                if name and kind == "NOTYPE" and bind in ("GLOBAL", "WEAK"):
                    self.undefined.add(name)
                continue
            if kind == "FUNC" and not name.startswith("__x86."):
                self.functions[name] = (self.sections.get(ndx, ""), locations.get(name, source))
            if kind in ("FUNC", "OBJECT") and bind in ("GLOBAL", "WEAK"):
                self.globals[name] = locations.get(name, source)


def require_line_info(facts):
    """Refuse objects whose functions have no DWARF file: without one, every function, a
    header's inline copies included, would count as the object's own source file."""
    blind = sorted(fact.path.name for fact in facts if fact.functions and not fact.files)
    if blind:
        raise ValueError(
            "Objects without DWARF line information (build with -g): " + ", ".join(blind)
        )
    return facts


def facts_of(objects, jobs=5):
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        return list(pool.map(lambda item: ObjectFacts(*item), objects))


def link_dropped(facts, gc_log, link_map, archive=None):
    """Functions the real link keeps: {(path, function base): kept}. A function is
    dropped when its archive member is never pulled or --gc-sections removes its section."""
    removed = set()
    for match in re.finditer(r"removing unused section '([^']+)' in file '([^']+)'", gc_log):
        file = match.group(2)
        member = re.search(r"\(([^()]+)\)$", file)
        removed.add((member.group(1) if member else Path(file).name, match.group(1)))
    included = None
    if archive:
        head = link_map.split("Allocating common symbols")[0].split("Discarded input sections")[0]
        included = set(re.findall(r"^\S*" + re.escape(archive) + r"\(([^()]+)\)\s*$", head, re.M))
    state = {}
    for fact in facts:
        member = fact.path.name
        for name, (section, location) in fact.functions.items():
            if not location:
                continue
            kept = (included is None or member in included) and (member, section) not in removed
            base = base_name(name)
            old = state.get((location, base))
            state[location, base] = kept or bool(old)
    return state


def cref_references(link_map):
    """Symbol -> files that reference it, from the map's --cref table."""
    table = link_map.split("Cross Reference Table", 1)
    references, symbol = collections.defaultdict(list), None
    for line in table[1].splitlines()[3:] if len(table) > 1 else []:
        if not line.strip():
            continue
        if not line[0].isspace():
            parts = line.split()
            symbol = parts[0]
            references[symbol] = []  # the first file is the definition
            continue
        if symbol:
            references[symbol].append(line.strip())
    return references


def order_unmatched(link_map):
    """The functions of packaging/tools/mesa-order.ld that the link's map shows no section for."""
    unmatched, inside = [], False
    for line in link_map.splitlines():
        pattern = re.match(r" \*\(\.text\.(\S+) ", line) if inside else None
        if pattern:
            unmatched.append(pattern[1])
        elif inside and unmatched and line.startswith(" .text."):
            unmatched[-1] = None  # of the pattern just named
        elif line and not line[0].isspace():
            inside = line.startswith(".text.first")
    return [name for name in unmatched if name]


def order_gone(link_map, sources):
    """Those of them that no file under SOURCES names any more, tests aside, not even in a comment.
    The rest are inlined, or their name is also another word. A name that a macro or the C++ compiler
    makes is in no file, so it counts as gone as soon as it is inlined; its line does nothing then."""
    return [
        name
        for name in order_unmatched(link_map)
        if subprocess.run(
            ["grep", "-rqwF", "--exclude-dir=tests", "-e", name, str(sources)], check=False
        ).returncode
    ]


def outside_references(link_map, owned):
    """True external callers; a shared project archive stays inside either link."""
    return {
        symbol
        for symbol, files in cref_references(link_map).items()
        if any(not any(marker in file for marker in owned) for file in files)
    }


# Sections the module loader reads (the module's roots), and metadata sections
# that list code without calling it (never roots, never followed).
KERNEL_ROOTS = re.compile(
    r"\.gnu\.linkonce\.this_module|__param|__ksymtab\w*|__kcrctab\w*|_ftrace_events|"
    r"__tracepoints_ptrs|__bpf_raw_tp_map|_ftrace_eval_map|\.init_array|\.ctors|__dyndbg\w*|"
    r"\.export_symbol"
)
KERNEL_METADATA = re.compile(
    r"\.debug\w*|\.eh_frame|__mcount_loc|__patchable_function_entries|__bug_table|__ex_table|"
    r"__jump_table|\.altinstructions|\.altinstr_replacement|\.altinstr_aux|\.smp_locks|"
    r"\.parainstructions|\.static_call_sites|\.retpoline_sites|\.return_sites|\.call_sites|"
    r"\.ibt_endbr_seal|\.orc_unwind\w*|\.discard\.\w*|\.note\.\w*|\.comment|__tracepoints_strings|"
    r"\.modinfo|__versions|\.static_call\.text|__tracepoint_str|\.data\.once"
)
KERNEL_NODES = re.compile(
    r"(?:\.(?:text|data|rodata|bss|init|exit|ref|ro_after_init))|(?:__tracepoints$)"
)


def section_edges(facts):
    """(object, section) -> the (object, section)s its relocations reach, for every section
    with relocations but metadata (which lists code without calling it)."""
    defined = {}
    for index, fact in enumerate(facts):
        for name, kind, bind, _, ndx in fact.symbols.values():
            if ndx is not None and bind in ("GLOBAL", "WEAK") and name:
                defined.setdefault(name, (index, fact.sections.get(ndx, "")))
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        relocations = list(pool.map(lambda fact: elf_relocations(fact.path), facts))
    edges = collections.defaultdict(set)
    for index, (fact, sections) in enumerate(zip(facts, relocations)):
        for section, numbers in sections.items():
            if KERNEL_METADATA.match(section):
                continue
            targets = edges[index, section]
            for number in numbers:
                name, kind, bind, _, ndx = fact.symbols.get(number, ("", "", "", "", None))
                if ndx is not None:
                    targets.add((index, fact.sections.get(ndx, "")))
                elif kind != "SECTION" and name in defined:
                    targets.add(defined[name])
    return edges


def closure(edges, roots):
    seen, stack = set(roots), list(roots)
    while stack:
        for target in edges.get(stack.pop(), ()):
            if target not in seen:
                seen.add(target)
                stack.append(target)
    return seen


def kernel_reach(facts, edges=None):
    """Reachable (object, section) from the loader-visible sections through relocations."""
    edges = section_edges(facts) if edges is None else edges
    roots = [node for node in edges if KERNEL_ROOTS.fullmatch(node[1])]
    unknown = {s for _, s in edges if not KERNEL_ROOTS.fullmatch(s) and not KERNEL_NODES.match(s)}
    if unknown:
        raise ValueError(
            "Unclassified kernel sections with relocations: " + ", ".join(sorted(unknown))
        )
    if not roots:
        raise ValueError("No module roots (.gnu.linkonce.this_module) among the kernel objects")
    return closure(edges, roots)


def va_uses(sources, included, archive, defined):
    """The (path, name)s of DEFINED that the VA driver uses. SOURCES: its C files' text by path;
    INCLUDED: these and every file they include; ARCHIVE: the facts of the Mesa archive's members.
    The driver links its own files and the members that define a global it names, no other file. A
    name in its own source file alone is no use: the definition is there."""
    users = collections.defaultdict(set)
    for path, text in sources.items():
        for value, kind, _ in c_tokens(text, keep_directives=True):
            if kind == "id":
                users[value].add(path)
    members = {(path, name) for fact in archive for name, path in fact.globals.items()}
    return {
        (path, name)
        for path, name in defined
        if (path in included or (path, name) in members) and users[name] - {path}
    }


def classify_dropped(state, nodes, graphs, test_names):
    """dead and test-reach hits of the functions the product links drop. A dropped function
    is test-reached when a test names it, or when a test-named dropped function reaches it
    through the relocation graph (`graphs`: component -> section edges; `nodes`: function ->
    its (component, object, section)s); such a callee's hit names that caller, whose ENDS it
    takes. Nothing a product link drops is ever clean."""
    dropped = sorted(key for key, kept in state.items() if not kept and is_product(key[0]))
    seeds = [key for key in dropped if key[1] in test_names]
    origin, queue = {}, collections.deque()
    for key in seeds:
        for node in sorted(nodes.get(key, ())):
            if node not in origin:
                origin[node] = key
                queue.append(node)
    while queue:
        node = queue.popleft()
        for target in sorted(graphs.get(node[0], {}).get(node[1:], ())):
            if (node[0], *target) not in origin:
                origin[node[0], *target] = origin[node]
                queue.append((node[0], *target))
    dead, test_reach, seeded = {}, {}, set(seeds)
    for key in dropped:
        subject = f"{key[0]}:{key[1]}"
        caller = next((origin[n] for n in sorted(nodes.get(key, ())) if n in origin), None)
        if key in seeded:
            test_reach[subject] = (1, "only tests reach it; the product link drops it")
        elif caller is not None:
            test_reach[subject] = (
                1,
                f"only tests reach it, through {caller[1]}; the product link drops it",
            )
        else:
            dead[subject] = (1, "nothing reaches it; the product link drops it")
    return dead, test_reach


def never_runs(linked, in_module, libraries, path_of):
    """The product functions the plain links keep (`linked`) that neither an LTO link
    (`libraries`) nor the kernel module holds, sorted."""
    runnable = {
        (path_of(file), base_name(function))
        for library in libraries
        for function, file in symbol_pairs(library)
    }
    return sorted(key for key in linked - runnable - in_module if is_product(key[0]))


# ---------------------------------------------------------------- builds


def source_inputs(root, directory, build_dir):
    helper = load_tool(root, "check-inputs.py")
    entries = helper.inputs_for(root)
    inputs = {
        name: helper.checked(directory / item["name"], item) for name, item in entries.items()
    }
    helper.prepare_tools(root, directory, build_dir)
    inputs["tools"] = build_dir / "check-tools/bin"
    return inputs


MESA_OPTIONS = [
    "--buildtype=debugoptimized", "-Db_ndebug=false", "-Dgallium-drivers=poulsback",
    "-Dvulkan-drivers=[]", "-Dplatforms=x11,wayland", "-Dlegacy-wayland=bind-wayland-display",
    "-Dglx=dri", "-Degl=enabled", "-Dgbm=enabled", "-Dopengl=true", "-Dgles1=enabled",
    "-Dgles2=enabled", "-Dglvnd=enabled", "-Dglvnd-vendor-name=poulsback", "-Dllvm=disabled",
    "-Dgallium-va=disabled", "-Dbuild-tests=true", "-Dtools=glsl", "-Dwrap_mode=nofallback",
    # Where valgrind's headers are installed (tools/draw_price.py), Mesa's allocators would call it.
    "-Dvalgrind=disabled",
]  # fmt: skip


def same_bytes_copy(source, destination):
    """shutil.copy2 unless DESTINATION already has SOURCE's bytes: ninja then rebuilds only what
    changed."""
    try:
        if Path(destination).read_bytes() == Path(source).read_bytes():
            return destination
    except OSError:
        pass
    return shutil.copy2(source, destination)


def overlay_sync(overlay, target):
    """OVERLAY(TARGET, COPY) into a reused TARGET: a file of the same bytes keeps its time (ninja
    rebuilds only what changed) and a file or directory the overlay no longer has is removed."""
    staged = set()

    def copy(source, destination):
        staged.add(Path(destination))
        return same_bytes_copy(source, destination)

    overlay(target, copy)
    for path in sorted(target.rglob("*"), reverse=True):  # a directory's files before it
        if path.is_file() and path not in staged:
            path.unlink()
        elif path.is_dir() and not any(path.iterdir()):
            path.rmdir()


def mesa_tree(root, inputs, cache, env, extra=(), link=()):
    """The locked Mesa with this tree's Gallium overlay, configured with the product's options, but
    without its profile, and Mesa's build-tests (the overlay's tests/ fixtures), in
    CACHE/gallium/KEY: KEY digests the locked archives, the patch series and the options, with the
    compiler's EXTRA and the linker's LINK ones. Without EXTRA the fixtures are under
    AddressSanitizer (their meson.build says which are not). A tree of the same KEY is reused with
    the overlay's changed files copied in (packaging/tools/mesa.py overlay) and the files it no
    longer has removed, so a build rebuilds what changed. (Mesa build directory, its environment)."""
    mesa_py = load_tool(root, "../packaging/tools/mesa.py")
    targets = load_tool(root, "build_targets.py")
    mesa_flags = " ".join(  # as build-mesa.sh, but without its profile
        [
            "-m32",
            *targets.I686_CPU_FLAGS,
            *targets.MESA_LOOP_FLAGS,
            "-ffunction-sections",
            "-D_FILE_OFFSET_BITS=64",
            *extra,
        ]
    )
    order = Path(root).resolve() / "packaging/tools/mesa-order.ld"
    # as build-mesa.sh links libgallium
    link_flags = " ".join(["-Wl,-Bsymbolic-functions", f"-Wl,-T,{order}", *link])
    options = [*MESA_OPTIONS, f"-Dpoulsback-asan-fixtures={'false' if extra else 'true'}"]
    key = hashlib.sha256(
        json.dumps(
            [inputs["mesa"].name, inputs["wayland"].name, options, mesa_flags, link_flags,
             [(p.name, p.read_text()) for p in mesa_py.series(root)]]
        ).encode()
    ).hexdigest()[:16]  # fmt: skip
    staging = cache / "gallium" / key
    deps, build = staging / "deps", staging / "mesa-build"
    env = dict(
        env,
        PKG_CONFIG_PATH=os.pathsep.join(
            filter(None, (str(deps / "share/pkgconfig"), env.get("PKG_CONFIG_PATH")))
        ),
        CFLAGS=mesa_flags,
        CXXFLAGS=mesa_flags,
        LDFLAGS=link_flags,
    )
    if (build / "build.ninja").is_file():
        overlay_sync(lambda target, copy: mesa_py.overlay(root, target, copy=copy),
                     staging / "mesa-source" / mesa_py.OVERLAY)  # fmt: skip
        return build, env
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    mesa_py.stage(staging, inputs["mesa"], root, inputs["wayland"])
    log = staging / "setup.log"
    for command in (
        ["meson", "setup", "wl-build", "wayland-protocols", f"--prefix={deps}", "-Dtests=false"],
        ["ninja", "-C", "wl-build", "install"],
        ["meson", "setup", str(build), "mesa-source", *options],
    ):
        try:
            logged(command, log, cwd=staging, env=env)
        except RuntimeError:
            shutil.rmtree(build, ignore_errors=True)  # never reused half configured
            raise
    return build, env


def mesa_plan(root, lists, inputs, out, cache, jobs, env, pins=False):
    """Build the real, same-tree libgallium link inputs with the locked Mesa source (mesa_tree in
    CACHE; the link's outputs go to OUT); PINS: the fs-pins fixture too (tools/fs_pins.py)."""
    build, env = mesa_tree(root, inputs, cache, env)
    gallium = (
        "src/gallium/targets/dri/libgallium-poulsback-"
        + (build.parent / "mesa-source/VERSION").read_text().strip()
        + ".so"
    )
    fixture = [f"src/gallium/drivers/poulsback/tests/{load_tool(root, 'fs_pins.py').TARGET}"]
    logged(
        ["ninja", "-j", str(jobs), "-C", str(build), gallium, *(fixture if pins else [])],
        build.parent / "build.log",
        env=env,
    )

    entries = json.loads((build / "compile_commands.json").read_text())
    entry = next(
        e for e in entries if e["output"].endswith("libpoulsback.a.p/poulsback_context.c.o")
    )
    flags, system = [], []
    for arg in shlex.split(entry["command"])[1:]:
        if arg.startswith("-I"):
            system.append(str((build / arg[2:]).resolve()))
        elif arg in ("-fdiagnostics-color=always", "-MD", "-MQ", "-MF", "-MT"):
            continue
        elif arg.startswith(("-D", "-W", "-f", "-m", "-std=", "-O", "-g", "-pthread")):
            flags.append(arg)
    flags += [
        *lists.mesa_c_args, f"-fdebug-prefix-map={root}=driver",
        *(f"-I{root}/{d}" for d in ("src/gallium/mesa/poulsback", "src/compiler", "src/raster", "src/raster/sgx535", "src/raster/sgx545", "include/uapi/poulsback")),
        *(x for p in system for x in ("-isystem", p)), *WARNINGS, "-Wunused-function", *GRAPH,
    ]  # fmt: skip
    text = run(["ninja", "-C", str(build), "-t", "commands", gallium])
    link = shlex.split(text.strip().splitlines()[-1])
    link[link.index("-o") + 1] = str(out / "mesa/libgallium.so")
    link[link.index("src/gallium/drivers/poulsback/libpoulsback.a")] = str(
        out / "mesa/libpoulsback.a"
    )
    link += ["-Wl,--print-gc-sections", f"-Wl,-Map={out}/mesa/link.map", "-Wl,--cref"]
    return flags, link, build


DDX_FLAGS = [
    # Product Xorg SDK flags, plus sections for the gc link and the gate's warnings.
    "-std=gnu11", "-O2", "-g", "-fPIC", "-fvisibility=hidden", "-Wall", "-Wextra", "-Werror",
    "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-missing-field-initializers",
    "-m32", *load_tool(ROOT, "build_targets.py").I686_CPU_FLAGS, "-ffunction-sections", "-fdata-sections",
    *WARNINGS, "-Wno-error", *GRAPH,
]  # fmt: skip


# What the X server's loader has when it opens the DDX: these libraries; the server and its
# modules export the rest, which the Xorg SDK headers name.
DDX_LIBRARIES = ("libc.so.6", "libm.so.6", "libdrm.so.2")


def ddx_unloadable(undefined, needed, exported, sdk_names):
    """Why the X server could not load the DDX: a NEEDED library outside DDX_LIBRARIES, or a
    strong undefined dynamic symbol (`nm -D --undefined-only` text, type U) that neither those
    libraries export nor an Xorg SDK header names. A weak one cannot fail the load and is not
    judged. A strong reference from the shared engine into the Mesa driver's own layers links
    (a shared object may leave symbols undefined) and then fails at dlopen. UNDEFINED and NEEDED
    are those of a link without --gc-sections: a pulled archive member keeps all its references."""
    names = {
        fields[1].partition("@")[0]
        for fields in map(str.split, undefined.splitlines())
        if len(fields) == 2 and fields[0] == "U"
    }
    foreign = sorted(set(needed) - set(DDX_LIBRARIES))
    return [f"needs {n}" for n in foreign] + sorted(names - exported - sdk_names)


def ddx_tool(argv, **kwargs):
    """The output of one tool the DDX load check runs; a tool that fails is the check's own
    failure, named with the tool's stderr, not a crash of this gate."""
    done = subprocess.run(argv, capture_output=True, text=True, **kwargs)
    if done.returncode:
        raise RuntimeError(
            f"ddx: load check: {argv[0]} failed ({done.returncode})\n" + done.stderr[-4000:]
        )
    return done.stdout


# The module gate (make check, the pre-commit hook, make check-reach, make coverage): our module
# built with `make M=` against the locked Linux source after `make modules_prepare` with the
# config tools/kernel_config.py resolves. That tree depends only on the archive, the config inputs,
# the release name and the toolchain (the module is staged outside it), so it is kept in the build
# directory under the digest of those inputs, each series' newest only. The gates judge the packaged
# series' build; make check-series builds the module against the others. The full kernel (bzImage and every module) is built by the kernel
# packaging build and make check-kernel.
PREPARED = "linux-prepared-"
# Part of the digest: change it with the preparation steps in prepared_linux.
PREPARE_RECIPE = ("merge_config", "olddefconfig", "modules_prepare")
# The reach gates name each function's file from DWARF (nm -l): a header's static inline,
# emitted out of line under -fno-inline, belongs to that header and not to the file that
# includes it. A kernel configured without debug info (DEBUG_INFO_NONE) passes no -g, so the
# gates ask for it.
KERNEL_FLAGS = ("-g", "-ffunction-sections", "-fdata-sections", *WARNINGS, *GRAPH)


def logged(argv, log, **kwargs):
    with log.open("ab") as stream:
        done = subprocess.run(argv, stdout=stream, stderr=subprocess.STDOUT, **kwargs)
    if done.returncode:
        tail = log.read_text(errors="replace")[-3000:]
        raise RuntimeError(f"{shlex.join(argv)} failed ({done.returncode})\n{tail}")


def prepared_linux(builder, kernel_config, inputs, cache, jobs, env, series, arch):
    """The series' verified locked Linux tree with its resolved locked config for ARCH after `make
    modules_prepare`."""
    kernel_source = builder.kernel_source
    directory = kernel_source.series_directory(series)
    lock = kernel_source.load_lock(directory, arch)
    configs = [Path(kernel_config.__file__)]
    keys = (*kernel_source.CONFIG_INPUTS, "linux_patch")
    configs += [directory / lock[key] for key in keys if key in lock]
    release = lock["version"] + "-poulsback"
    cache.mkdir(parents=True, exist_ok=True)
    with (cache / ".linux-prepared.lock").open("a") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        with tempfile.TemporaryDirectory(prefix=PREPARED, dir=cache) as work:
            work = Path(work)
            tools = builder.collect_toolchain(work, env, {"commands": []})
            key = {
                "archive": lock["archive"]["sha256"],
                "config": [builder.identity(path)["sha256"] for path in configs],
                "release": release,
                "recipe": PREPARE_RECIPE,
                "toolchain": {name: tool["sha256"] for name, tool in tools["tools"].items()},
            }
            digest = hashlib.sha256(json.dumps(key, sort_keys=True).encode()).hexdigest()
            tree = cache / f"{PREPARED}{series}-{arch}-{digest}"
            if (tree / ".poulsback-prepared.json").is_file():
                return tree, lock
            others = tuple(
                f"{PREPARED}{s}-{a}-"
                for s in kernel_source.all_series()
                for a in builder.build_targets.ARCHITECTURES
                if (s, a) != (series, arch)
            )
            for old in cache.glob(PREPARED + "*"):
                if old != work and not old.name.startswith(others):
                    shutil.rmtree(old)
            archive, _ = kernel_source.verified_archive(inputs, work, directory)
            linux = work / "linux"
            kernel_source.extract_archive(archive, linux)
            kernel_source.checked_input(inputs, lock["archive"])
            kernel_source.patch_linux(linux, directory, lock, work / "linux-patch.log")
            log = work / "prepare.log"
            # The module is staged outside, so this tree has Linux's own gma500 Kconfig: the kernel
            # build, whose tree has kernel/Kconfig, compares the result with the resolved config.
            kernel_config.resolve(linux, directory, release, env, log, arch=arch, compare=False)
            make = list(kernel_config.MAKE)
            logged([*make, f"-j{jobs}", "modules_prepare"], log, cwd=linux, env=env)
            (linux / ".poulsback-prepared.json").write_text(json.dumps(key, indent=2) + "\n")
            linux.rename(tree)
    return tree, lock


def build_module(source, inputs, out, jobs, cache, series=None, arch="i686", flags=()):
    """The module in out/physical, staged as an external-module build stages it, with the gate's
    flags and FLAGS behind them; the stack bound, the compiler's warnings and its calls of libgcc
    are checked. SERIES and ARCH: the packaged ones by default."""
    builder = load_tool(source, "build-kernel.py")
    env = builder.kernel_source.kernel_env()
    config = load_tool(source, "kernel_config.py")
    series = series or builder.kernel_source.SERIES
    linux, lock = prepared_linux(builder, config, inputs, cache, jobs, env, series, arch)
    out.mkdir()
    stage = out / "physical"
    builder.stage_module(
        stage,
        builder.project_sources(root=source),
        extra_flags=(*KERNEL_FLAGS, *flags),
        selfcheck=False,
    )
    log = out / "kernel-build.log"
    # The prepared tree has no Module.symvers: only the full kernel build resolves the symbols.
    command = [
        *builder.kernel_source.KERNEL_MAKE,
        "KBUILD_MODPOST_WARN=1",
        "-C",
        str(linux),
        f"M={stage.resolve()}",
        f"-j{jobs}",
        "modules",
    ]
    logged(command, log, env=env)
    builder.verify_stack(stage, linux / ".config", lock["stack_policy"], log)
    refuse_warnings(log.read_text(errors="replace"))
    refuse_libgcc(run(["nm", "-u", str(stage / "poulsback.ko")]))


def refuse_libgcc(undefined):
    """Refuse a module whose UNDEFINED symbols (nm -u) have one of libgcc's, such as __udivdi3 for
    a 64-bit division: the kernel has none of them, and modpost only warns here."""
    found = sorted(set(re.findall(r"\b__[a-z]+[sdt]i\d\b", undefined)))
    if found:
        raise ValueError(
            "The module calls libgcc, which the kernel does not have (64-bit divisions go through "
            "linux/math64.h): " + ", ".join(found)
        )


def refuse_warnings(log):
    """Refuse every compiler warning of a module build, in any file and of any kind, but -Wshadow
    (the kernel's own headers have it; the warning gate judges our sources) and the frame size,
    which the stack bound covers."""
    known = re.compile(r"\[-W(?:shadow|frame-larger-than)\b[^\]]*\]$")
    found = [line for line in log.splitlines() if " warning: " in line and not known.search(line)]
    if found:
        raise ValueError("Compiler warnings in the module build:\n" + "\n".join(found))


def series(args):
    """The module against one kernel series for one architecture as the module gate builds it
    (build_module), and no warning in our sources. On i686 it is built for size as well: GCC turns
    a 64-bit division by a constant into multiplications at -O2, and into a call of libgcc at
    -Os."""
    root = args.root.resolve()
    build_dir = (root / args.build_dir).resolve()
    build_dir.mkdir(parents=True, exist_ok=True)
    begin, staged = time.monotonic(), BuildLists(root).kernel_staged
    with tempfile.TemporaryDirectory(prefix="quality-", dir=build_dir) as scratch:
        out = Path(scratch) / "kernel"
        inputs = input_directory(root, args.inputs)
        build_module(root, inputs, out, args.jobs, build_dir, args.series, args.arch)
        log = (out / "kernel-build.log").read_text(errors="replace")
        if args.arch == "i686":
            small = Path(scratch) / "small"
            build_module(
                root, inputs, small, args.jobs, build_dir, args.series, args.arch, flags=("-Os",)
            )
    found = gate_warning([log], lambda file: staged.get(PurePosixPath(file).name))
    errors = [f"warning {subject}: {detail}" for subject, (_, detail) in found.items()]
    if errors:
        print("\n".join(errors), file=sys.stderr)
    verdict = "FAIL" if errors else "PASS"
    print(
        f"{verdict}: {args.arch} module on Linux {args.series} ({time.monotonic() - begin:.1f} s)"
    )
    return 1 if errors else 0


def build_product(
    source, inputs, lists, out, jobs, lto=False, kernel="module", cache=None, pins=False
):
    """Build warning, reachability and loadability evidence from the current tree; PINS: the
    fs-pins gate's hits under result["mesa"]["pins"]."""
    env = dict(
        os.environ,
        LANG="C",
        LC_ALL="C",
        PYTHONNOUSERSITE="1",
        PATH=f"{inputs['tools']}{os.pathsep}{os.environ.get('PATH', os.defpath)}",
    )
    if not re.fullmatch(r"i[3-6]86(?:-[-\w]+)?-linux-gnu", run(["gcc", "-dumpmachine"]).strip()):
        raise ValueError("Quality gates require a native 32-bit x86 GNU toolchain")
    result = {}

    def compile_all(name, units, flags):
        directory = out / name
        directory.mkdir(exist_ok=True)

        def one(relative):
            obj = directory / (relative.replace("/", "_")[:-2] + ".o")
            done = subprocess.run(["cc", *flags, "-c", str(source / relative), "-o", str(obj)], env=env, capture_output=True, text=True)  # fmt: skip
            return relative, obj, done

        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            compiled = list(pool.map(one, units))
        (directory / "compile.stderr").write_text("".join(d.stderr for _, _, d in compiled))
        failed = [r for r, _, d in compiled if d.returncode]
        if failed:
            raise RuntimeError(
                f"{name}: compile failed: {failed}\n"
                + (directory / "compile.stderr").read_text()[-4000:]
            )
        return [(r, str(o)) for r, o, _ in compiled]

    def defined_in(objects):
        names = set()
        for _, obj in objects:
            for line in subprocess.run(
                ["nm", "--defined-only", "-g", obj], capture_output=True, text=True
            ).stdout.splitlines():
                names.add(line.split()[-1])
        return names

    def lto_link(name, sources, flags, roots, libraries):
        """`roots` None: the exports the objects' visibility makes (the DDX)."""
        objects = compile_all(name, sources, [*flags, *LTO])
        script = []
        if roots is not None:
            (out / name / "roots.ver").write_text(
                "{ global: " + "".join(f"{r}; " for r in roots) + "local: *; };\n"
            )
            script = [f"-Wl,--version-script={out / name / 'roots.ver'}"]
        link = subprocess.run(
            ["cc", "-m32", "-shared", "-fPIC", *LTO, f"-flto={jobs}", "-g", "-ffunction-sections", "-Wl,--gc-sections",
             *script, "-o", str(out / name / "lto.so"), *(o for _, o in objects), *libraries],
            env=env, capture_output=True, text=True)  # fmt: skip
        (out / name / "link.stderr").write_text(link.stderr)
        if link.returncode:
            raise RuntimeError(f"{name}: LTO link failed\n" + link.stderr[-4000:])

    def mesa():
        flags, command, workdir = mesa_plan(source, lists, inputs, out, cache, jobs, env, pins)
        objects = compile_all("mesa", lists.mesa, flags)
        subprocess.run(
            ["ar", "rcs", str(out / "mesa/libpoulsback.a"), *(o for _, o in objects)], check=True
        )
        link = subprocess.run(command, cwd=workdir, env=env, capture_output=True, text=True)
        (out / "mesa/link.stderr").write_text(link.stderr)
        if link.returncode:
            raise RuntimeError("mesa: libgallium link failed\n" + link.stderr[-4000:])
        gone = order_gone(
            (out / "mesa/link.map").read_text(errors="replace"), workdir.parent / "mesa-source/src"
        )
        if gone:
            raise RuntimeError("mesa-order.ld names functions that are gone: " + ", ".join(gone))
        (out / "mesa/libgallium.so").unlink()
        if lto:
            # The roots: what libgallium's other inputs reference in the archive.
            ours = defined_in(objects)
            references = cref_references((out / "mesa/link.map").read_text(errors="replace"))
            roots = sorted(
                s for s, files in references.items()
                if s in ours and not s.startswith("__x86.") and any("libpoulsback.a(" not in f for f in files)
            )  # fmt: skip
            lto_link("mesa-lto", lists.mesa, flags, roots, [])
        if not pins:
            return {"objects": objects}
        fs_pins = load_tool(source, "fs_pins.py")
        binary = workdir / "src/gallium/drivers/poulsback/tests" / fs_pins.TARGET
        failed = fs_pins.run(binary, source, out / "fs-pins", jobs, env)
        return {"objects": objects, "pins": {pin: (1, why) for pin, why in failed.items()}}

    def ddx():
        graphics = json.loads((source / "src/gallium/graphics.lock.json").read_text())
        pin = (
            graphics["artifacts"]["xorg"]["filename"]
            .removeprefix("xorg-server_")
            .removesuffix(".orig.tar.gz")
        )
        version = run(["pkg-config", "--modversion", "xorg-server"]).strip()
        if version != pin:
            raise ValueError(f"Xorg SDK version {version} differs from the locked version {pin}")
        includes = shlex.split(
            run(["pkg-config", "--cflags-only-I", "xorg-server", "pixman-1", "libdrm"])
        )
        flags = [
            *DDX_FLAGS, *includes, f"-fdebug-prefix-map={source}=driver",
            *(f"-I{source}/{d}" for d in
              ("src/xorg", "src/raster", "src/raster/sgx535", "src/raster/sgx545", "src/compiler", "src/gallium/mesa/poulsback", "include/uapi/poulsback")),
        ]  # fmt: skip
        objects = compile_all("ddx", lists.ddx, flags)
        # The consumer links the actual same-tree archive, after its producer.
        libraries = [
            "-Wl,--exclude-libs,libpoulsback.a",
            str(out / "mesa/libpoulsback.a"),
            "-ldrm",
            "-lm",
            "-pthread",
        ]
        link = subprocess.run(
            ["cc", "-m32", "-shared", "-fPIC", "-Wl,--gc-sections", "-Wl,--print-gc-sections",
             f"-Wl,-Map={out}/ddx/link.map", "-Wl,--cref", "-o", str(out / "ddx/poulsback_drv.so"),
             *(o for _, o in objects), *libraries], env=env, capture_output=True, text=True)  # fmt: skip
        (out / "ddx/link.stderr").write_text(link.stderr)
        if link.returncode:
            raise RuntimeError("ddx: link failed\n" + link.stderr[-4000:])
        # Judged on a link that keeps every section of the archive members it pulls, as a
        # runtime build's does: --gc-sections above drops references with their sections.
        driver, exported = str(out / "ddx/whole.so"), set()
        whole = [
            "cc",
            "-m32",
            "-shared",
            "-fPIC",
            "-o",
            driver,
            *(o for _, o in objects),
            *libraries,
        ]
        ddx_tool(whole, env=env)
        for library in DDX_LIBRARIES:
            path = ddx_tool(["cc", "-m32", "-print-file-name=" + library]).strip()
            defined = ddx_tool(["nm", "-D", "--defined-only", path])
            exported.update(line.split()[-1].partition("@")[0] for line in defined.splitlines())
        sdk_names = {
            name
            for directory in [*(Path(flag[2:]) for flag in includes), Path("/usr/include/X11")]
            for header in directory.rglob("*.h")
            for name in re.findall(r"[A-Za-z_]\w*", header.read_text(errors="replace"))
        }
        unloadable = ddx_unloadable(
            ddx_tool(["nm", "-D", "--undefined-only", driver]),
            re.findall(r"\(NEEDED\).*\[(.*)\]", ddx_tool(["readelf", "-d", driver])),
            exported,
            sdk_names,
        )
        if unloadable:
            raise RuntimeError(
                "ddx: unloadable, the X server cannot resolve " + ", ".join(unloadable)
            )
        if lto:
            lto_link("ddx-lto", lists.ddx, flags, None, libraries)
        return {"objects": objects}

    def build_kernel():
        if kernel == "full":
            builder = load_tool(source, "build-kernel.py")
            builder.build_kernel(inputs["linux"].parent, out / "kernel", jobs, extra_flags=KERNEL_FLAGS)  # fmt: skip
        else:
            build_module(source, inputs["linux"].parent, out / "kernel", jobs, cache)
        return {"staged": lists.kernel_staged}

    with concurrent.futures.ThreadPoolExecutor(2) as workers:
        kernel_task = workers.submit(build_kernel) if kernel else None
        mesa_task = workers.submit(mesa)
        result["mesa"] = mesa_task.result()
        result["ddx"] = ddx()
        result["kernel"] = kernel_task.result() if kernel else None
    return result


def host_objects(root, lists, out, jobs):
    """The strict host suites' translation units at -O0 with the gate's warnings:
    their objects (references from tests) and diagnostics."""
    common = ["-std=c11", "-O0", "-g", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Wshadow", "-Wstrict-prototypes", *WARNINGS]  # fmt: skip
    include = [
        f"-I{root}/src/{d}"
        for d in ("compiler", "raster", "raster/sgx535", "raster/sgx545", "video")
    ]
    include += [
        f"-I{root}/kernel/{d}" for d in ("source", "integration", "debug", "memory", "engine")
    ]
    units = {}
    for relatives, options in lists.components.values():
        for relative in relatives:
            units.setdefault((relative, tuple(options)), None)
    directory = out / "host"
    directory.mkdir()

    def one(index_unit):
        index, (relative, options) = index_unit
        obj = directory / f"{index}_{Path(relative).stem}.o"
        done = subprocess.run(["cc", *common, *include, *options, "-c", str(root / relative), "-o", str(obj)], capture_output=True, text=True)  # fmt: skip
        if done.returncode:
            raise RuntimeError(f"host compile failed: {relative}\n{done.stderr[-3000:]}")
        return relative, obj, done.stderr

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        compiled = list(pool.map(one, enumerate(units)))
    return [(r, o) for r, o, _ in compiled], "".join(s for _, _, s in compiled)


DIAGNOSTIC = re.compile(r"^(?P<file>[^:\s][^:]*):(?P<line>\d+):(?:\d+:)? warning: (?P<text>.*?) \[(?P<flag>-W[^\]]+)\]$", re.M)  # fmt: skip


def gate_warning(texts_by_build, path_of):
    seen, hits = set(), collections.defaultdict(int)
    for text in texts_by_build:
        for match in DIAGNOSTIC.finditer(text):
            flag = match.group("flag").split("=")[0]
            if not WARNING_KINDS.fullmatch(match.group("flag")):
                continue
            relative = path_of(match.group("file"))
            if not relative or not is_product(relative):
                continue
            key = (relative, int(match.group("line")), flag)
            if key not in seen:
                seen.add(key)
                hits[relative, flag] += 1
    return {f"{r}:{flag}": (count, f"{count} {flag} warnings") for (r, flag), count in hits.items()}


def gate_static(facts, roots, va=frozenset()):
    """Globals no other translation unit references (the static gate); VA: the (path, name)s
    of va_uses. Names starting with `__` come from macros (tracepoints, device tables)."""
    references = collections.Counter()
    for fact in facts:
        references.update(fact.undefined)
    hits = {}
    for fact in facts:
        for name, location in fact.globals.items():
            if name.startswith("__") or name in roots or references[name]:
                continue
            if (location, name) in va:
                continue
            if location and is_product(location):
                hits[f"{location}:{name}"] = (
                    1,
                    "global named by no other translation unit: make it static",
                )
    return hits


def keep_destination(keep, roots):
    """--keep's directory: new, beneath an existing canonical parent, and outside the
    checkout and the build inputs, so keeping the outputs never replaces
    or deletes anything."""
    keep = keep.absolute()
    if (
        keep.exists()
        or keep.is_symlink()
        or not keep.parent.is_dir()
        or keep.parent.resolve() != keep.parent
    ):
        raise ValueError(
            f"--keep {keep}: needs a new directory beneath an existing canonical parent"
        )
    for tree in roots:
        if keep.is_relative_to(Path(tree).resolve()):
            raise ValueError(
                f"--keep {keep}: inside {tree}; keep the build outputs outside the source and input trees"
            )
    return keep


def build_gates(
    root, lists, directory, jobs, keep=None, build_dir=None, lto=False, kernel="module", pins=False
):
    """Return current build-backed gate hits and the product function identities; PINS adds
    the fs-pins gate's."""
    build_dir = root / (build_dir or "build")
    if keep:
        keep = keep_destination(keep, (root, directory, build_dir))
    build_dir.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix="quality-", dir=build_dir))
    try:
        inputs = source_inputs(root, directory, build_dir)
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            product = pool.submit(
                build_product, root, inputs, lists, scratch, jobs, lto, kernel, build_dir, pins
            )
            host = pool.submit(host_objects, root, lists, scratch, jobs)
            built, (host_units, host_stderr) = product.result(), host.result()
        hits, state = analyse(root, lists, scratch, built, host_units, host_stderr, jobs)
        if pins:
            hits["fs-pins"] = built["mesa"]["pins"]
        return hits, state
    finally:
        if keep:
            shutil.move(scratch, keep)  # a new directory: nothing else is replaced
        shutil.rmtree(scratch, ignore_errors=True)


def mapped_once(file):
    """-fdebug-prefix-map names the tree "driver", and nm puts the unit's directory, also
    "driver", before the relative name."""
    while file.startswith("driver/driver/"):
        file = file[len("driver/") :]
    return file


def analyse(root, lists, scratch, built, host_units, host_stderr, jobs):
    staged = built["kernel"]["staged"] if built["kernel"] else {}
    kernel_dir = scratch / "kernel/physical"
    kernel_source = str(kernel_dir.resolve()) + "/"

    def path_of(file):
        """Repository path of a diagnostic or DWARF file name; None outside the driver."""
        file = mapped_once(file.strip())
        for prefix in (
            "/poulsback-kernel/",
            "drivers/gpu/drm/gma500/",
            kernel_source,
        ):
            if file.startswith(prefix):
                return staged.get(file[len(prefix) :])
        for prefix in ("driver/", str(root) + "/"):
            if file.startswith(prefix):
                relative = file[len(prefix) :]
                return relative if is_product(relative) else None
        return None

    mesa = facts_of([(Path(o), r, path_of) for r, o in built["mesa"]["objects"]], jobs)
    ddx_objects = facts_of([(Path(o), r, path_of) for r, o in built["ddx"]["objects"]], jobs)
    ddx = [*ddx_objects, *mesa]  # the same archive is a provider in both product links
    kernel_objects = sorted(p for p in kernel_dir.glob("*.o") if not p.name.endswith(".mod.o") or p.name == "poulsback.mod.o")  # fmt: skip
    kernel_objects = [p for p in kernel_objects if p.name != "poulsback.o"]
    if not built["kernel"]:
        kernel_objects = []
    kernel = require_line_info(
        facts_of([(p, staged.get(p.stem + ".c"), path_of) for p in kernel_objects], jobs)
    )
    host = facts_of([(o, r, path_of) for r, o in host_units], jobs)

    mesa_map = (scratch / "mesa/link.map").read_text(errors="replace")
    ddx_map = (scratch / "ddx/link.map").read_text(errors="replace")
    nodes = collections.defaultdict(set)
    for tag, facts in (("mesa", mesa), ("ddx", ddx)):
        for index, fact in enumerate(facts):
            for name, (section, location) in fact.functions.items():
                if location:
                    nodes[location, base_name(name)].add((tag, index, section))
    state, linked = {}, set()
    for key, kept in link_dropped(
        mesa, (scratch / "mesa/link.stderr").read_text(), mesa_map, "libpoulsback.a"
    ).items():
        state[key] = state.get(key, False) or kept
        linked |= {key} if kept else set()
    ddx_log = (scratch / "ddx/link.stderr").read_text()
    for facts, archive in ((ddx_objects, None), (mesa, "libpoulsback.a")):
        for key, kept in link_dropped(facts, ddx_log, ddx_map, archive).items():
            state[key] = state.get(key, False) or kept
            linked |= {key} if kept else set()
    kernel_edges = section_edges(kernel)
    reached, in_module = (kernel_reach(kernel, kernel_edges) if kernel else set()), set()
    for index, fact in enumerate(kernel):
        for name, (section, location) in fact.functions.items():
            base = base_name(name)
            if not (location and is_product(location)):
                continue
            kept = (index, section) in reached
            state[location, base] = state.get((location, base), False) or kept
            nodes[location, base].add(("kernel", index, section))
            if kept:
                in_module.add((location, base))

    def words(paths):
        return {
            word
            for path in paths
            if path.is_file() and path.suffix in SUFFIXES
            for word in re.findall(r"\w+", path.read_text(errors="replace"))
        }

    # These links hold neither the VA driver nor the Gallium fixtures. A function the VA driver
    # uses is a product's; a global that a fixture names keeps its linkage.
    objects = [*mesa, *ddx_objects, *kernel, *host]
    va = va_uses(
        {name: (root / name).read_text(encoding="utf-8", errors="replace") for name in lists.va},
        lists.closure(lists.va),
        mesa,
        {*state, *((path, name) for fact in objects for name, path in fact.globals.items())},
    )
    fixture_names = words((root / OVERLAY / "tests").rglob("*"))
    state.update({key: True for key in state if key in va})
    test_tokens = words((root / "tests").rglob("*")) | fixture_names
    graphs = {"mesa": section_edges(mesa), "ddx": section_edges(ddx), "kernel": kernel_edges}
    dead, test_reach = classify_dropped(state, nodes, graphs, test_tokens)

    exported = set()
    for line in run(
        ["readelf", "--dyn-syms", "-W", str(scratch / "ddx/poulsback_drv.so")]
    ).splitlines():
        fields = line.split()
        if len(fields) >= 8 and fields[4] == "GLOBAL" and fields[6] != "UND":
            exported.add(fields[7])
    outside = outside_references(mesa_map, ("libpoulsback.a(",)) | outside_references(
        ddx_map, ("/ddx/", "libpoulsback.a(")
    )
    roots = exported | outside | {"init_module", "cleanup_module", "__this_module"}
    static = gate_static(objects, roots | fixture_names, va)
    stderrs = [host_stderr]
    if built["kernel"]:
        stderrs.append((scratch / "kernel/kernel-build.log").read_text(errors="replace"))
    stderrs += [
        (scratch / d / "compile.stderr").read_text(errors="replace") for d in ("mesa", "ddx")
    ]
    hits = {
        "dead": dead,
        "test-reach": test_reach,
        "static": static,
        "warning": gate_warning(stderrs, path_of),
    }
    if (scratch / "mesa-lto/lto.so").is_file():
        libraries = [scratch / name / "lto.so" for name in ("mesa-lto", "ddx-lto")]
        never = never_runs(linked, in_module, libraries, path_of)
        hits["never-runs"] = {
            f"{r}:{f}": (1, "linked, but the LTO link from the roots drops it: it can never run")
            for r, f in never
        }
        for key in never:
            state[key] = False
    return hits, state


# ---------------------------------------------------------------- commands


def collect(root, gates, directory, jobs, keep=None, build_dir=None, kernel="module"):
    texts = {
        r: (root / r).read_text(encoding="utf-8", errors="replace") for r in product_files(root)
    }
    hits = {}
    if "size" in gates:
        hits["size"] = gate_size(root, texts)
    if "clones" in gates:
        hits["clones"] = gate_clones(root, texts)
    if "core-names" in gates:
        hits["core-names"] = gate_core_names(texts)
    if "vendor-strings" in gates:
        hits["vendor-strings"] = gate_vendor_strings(root, texts)
    if "size-literals" in gates:
        hits["size-literals"] = gate_size_literals(root, texts)
    builds = {"static", "warning", "fs-pins", *REACH_GATES} & set(gates)
    if {"sources", "test-only", "tools"} & set(gates) or builds:
        lists = BuildLists(root)
        hits["sources"], hits["test-only"], built = gate_sources(root, lists, list(texts))
        if "tools" in gates:
            dead_files = set(hits["sources"]) | set(hits["test-only"])
            inputs = {
                p.relative_to(root).as_posix() for top in (*PRODUCT_DIRS, "include", "support")
                for p in (root / top).rglob("*") if p.is_file() and p.suffix not in SUFFIXES
            }  # fmt: skip
            hits["tools"] = gate_tools(
                root, lists, (built - dead_files) | inputs, local_entrypoints(root)
            )
        if builds:
            lto = "never-runs" in gates
            hits.update(
                build_gates(
                    root, lists, directory, jobs, keep, build_dir, lto, kernel, "fs-pins" in gates
                )[0]
            )
    return {gate: hits.get(gate, {}) for gate in gates}


def input_directory(root, explicit=None):
    return (explicit or root / "build/inputs").resolve()


def stale_entries(root, debts, judged):
    """Entries of the gates this command does not judge still name an existing path, so a rebase that re-adds the
    rows a deletion removed is refused by make check. Only the path: a symbol may be
    macro-made (engine_open from DEFINE_SHOW_ATTRIBUTE), and the slow gates judge it."""
    return [
        f"{DEBTS}:{debt.line}: {debt.gate} {debt.subject}: {debt.subject.partition(':')[0]} no longer exists: "
        "delete the entry"
        for debt in sorted(debts.values(), key=lambda d: d.line)
        if debt.gate not in judged and not (root / debt.subject.partition(":")[0]).exists()
    ]


def without_kernel(root, hits, debts):
    """A run without the kernel build cannot judge the files the kernel compiles (their
    references and diagnostics come from it): drop their static/warning hits and list rows."""
    scope = set(BuildLists(root).kernel_staged.values())
    mine = lambda subject: subject.partition(":")[0] in scope  # noqa: E731
    for gate in ("static", "warning"):
        if gate in hits:
            hits[gate] = {k: v for k, v in hits[gate].items() if not mine(k)}
    return hits, {
        k: d for k, d in debts.items() if d.gate not in ("static", "warning") or not mine(d.subject)
    }


def check(args):
    root = args.root.resolve()
    allowed = CHECK_GATES if args.command == "check" else REACH_GATES
    gates = args.gates.split(",") if args.gates else list(allowed)
    unknown = set(gates) - set(allowed)
    if unknown:
        raise ValueError(f"Unknown {args.command} gate: " + ", ".join(sorted(unknown)))
    debts, closed = load_debts(root)
    begin = time.monotonic()
    kernel = {"yes": "module", "full": "full", "no": None}[getattr(args, "kernel", "yes")]
    hits = collect(
        root,
        gates,
        input_directory(root, args.inputs),
        args.jobs,
        args.keep,
        args.build_dir,
        kernel,
    )
    if not kernel:
        hits, debts = without_kernel(root, hits, debts)
    listed = [gate for gate in gates if gate not in REPORTED]
    for gate in sorted(REPORTED & set(gates)):
        for subject, (_, detail) in sorted(hits[gate].items()):
            print(f"report: {gate} {subject}: {detail}")
    if args.hits:
        for gate in listed:
            print("\n".join(debt_lines(gate, hits[gate], debts)))
        return 0
    errors = compare(listed, hits, debts, closed) + stale_entries(root, debts, set(listed))
    counts = ", ".join(f"{g} {sum(c for c, _ in hits[g].values())}" for g in gates)
    seconds = time.monotonic() - begin
    label = "quality gates" if args.command == "check" else "reach gates"
    if errors:
        print("\n".join(errors), file=sys.stderr)
        print(f"FAIL: {label} ({counts}; {len(errors)} errors, {seconds:.1f} s). "
              f"See docs/development/tests.md#quality-gates; `tools/quality.py {args.command} --hits` prints the list.", file=sys.stderr)  # fmt: skip
        return 1
    print(f"PASS: {label}, every hit listed ({counts}; {seconds:.1f} s)")
    return 0


def moved_from(debt, removed, root, repo, base):
    """The one removed entry a new entry continues: same gate and ENDS, and its
    function name equals the new one or is contained in it (foo -> poulsback_context_foo).
    Clone-file entries require a move out of a removed path that leaves the tokens as the clones
    gate compares them: new names, comments and include lines make no clone.
    A name that pairs with none, or with two, is a new debt."""
    name = debt.subject.rsplit(":", 1)[-1]
    candidates = [d for d in removed if d.gate == debt.gate and d.ends == debt.ends]
    if debt.gate == "clones":
        new = PurePosixPath(debt.subject)
        if (
            new.is_absolute()
            or ".." in new.parts
            or not (root / new).is_file()
            or (root / new).is_symlink()
        ):
            return None
        existed = subprocess.run(
            ["git", "-C", str(repo), "cat-file", "-e", f"{base}:{new}"], capture_output=True
        )
        if existed.returncode == 0:
            return None
        content = clone_sequence(c_tokens((root / new).read_text("utf-8", "replace")))
        matches = []
        for previous in candidates:
            old = PurePosixPath(previous.subject)
            if (
                old.is_absolute()
                or ".." in old.parts
                or (root / old).exists()
                or (root / old).is_symlink()
                or debt.count > previous.count
                or debt.reason != previous.reason
            ):
                continue
            original = subprocess.run(
                ["git", "-C", str(repo), "show", f"{base}:{old}"], capture_output=True
            )
            before = original.stdout.decode("utf-8", "replace")
            if original.returncode == 0 and clone_sequence(c_tokens(before)) == content:
                matches.append(previous)
        return matches[0] if len(matches) == 1 else None
    for same in (True, False):
        matches = [
            d
            for d in candidates
            if (d.subject.rsplit(":", 1)[-1] == name) == same
            and d.subject.rsplit(":", 1)[-1] in name
        ]
        if matches:
            return matches[0] if len(matches) == 1 else None
    return None


def merged_from(debt, removed, root):
    """The removed clones entries a new clones file merges: at least two, with its ENDS and a path the
    tree no longer has (one file replaced by one needs a move of the same tokens, moved_from). The new
    count may not exceed their sum; they are all consumed, so one merged file per label and commit.
    A merge may rewrite and deduplicate, never raise the total."""
    gone = [
        d
        for d in removed
        if d.gate == "clones"
        and d.ends == debt.ends
        and not (root / d.subject).exists()
        and not (root / d.subject).is_symlink()
    ]
    return gone if len(gone) >= 2 and debt.count <= sum(d.count for d in gone) else None


def ratchet(args):
    """Against BASE's list: no count rises, and no entry new to BASE exists unless it
    continues one entry the same commit removes (a moved or renamed function), or, for a
    clones file, merges removed files' entries (merged_from) without raising their sum. A clones
    entry new to BASE, or already SAME-TEXT there, may end at SAME-TEXT and rise; an
    existing entry is never relabelled SAME-TEXT, even by a commit that changes the gates."""
    root = args.root.resolve()
    debts, _ = load_debts(root)
    with tempfile.TemporaryDirectory() as temporary:
        repo = (args.repo or root).resolve()
        raw = subprocess.run(
            ["git", "-C", str(repo), "show", f"{args.base}:{DEBTS}"], capture_output=True
        )
        Path(temporary, DEBTS).write_bytes(raw.stdout if raw.returncode == 0 else b"")
        base, _ = load_debts(Path(temporary), merged=True)
    changed = [
        name for name in GATE_TOOLS
        if subprocess.run(["git", "-C", str(repo), "show", f"{args.base}:{name}"], capture_output=True).stdout
        != ((root / name).read_bytes() if (root / name).is_file() else b"")
    ]  # fmt: skip
    errors = []
    for key, debt in debts.items():
        if debt.ends == SAME_TEXT and key in base and base[key].ends != SAME_TEXT:
            errors.append(
                f"{DEBTS}:{debt.line}: clones {debt.subject} ends at {base[key].ends} in {args.base}: "
                f"an existing entry cannot be relabelled {SAME_TEXT}"
            )

    def old_code(debt):
        # New or changed gates find new hits of old code: a file this commit leaves as BASE has it.
        if not changed:
            return False
        path = debt.subject.partition(":")[0]
        before = subprocess.run(
            ["git", "-C", str(repo), "show", f"{args.base}:{path}"], capture_output=True
        )
        now = (root / path).read_bytes() if (root / path).is_file() else None
        return (before.stdout if before.returncode == 0 else None) == now

    if changed:
        print(f"ratchet: {', '.join(changed)} changed; their new hits in unchanged files may enter")
    removed = [d for key, d in base.items() if key not in debts]
    for key, debt in sorted(debts.items(), key=lambda item: item[1].line):
        old = base.get(key)
        if debt.ends != SAME_TEXT and (old is None or debt.count > old.count) and old_code(debt):
            continue
        if old is None and debt.ends != SAME_TEXT and base:
            previous = moved_from(debt, removed, root, repo, args.base)
            if previous is None and debt.gate == "clones":
                previous = merged_from(debt, removed, root)
            if previous is None:
                errors.append(f"{DEBTS}:{debt.line}: new entry for {debt.ends}: debts only shrink")
            else:
                for used in previous if isinstance(previous, list) else [previous]:
                    removed.remove(used)  # one removed entry continues at most one new one
        elif old is not None and debt.count > old.count and debt.ends != SAME_TEXT:
            errors.append(
                f"{DEBTS}:{debt.line}: {debt.gate} {debt.subject} rose from {old.count} to {debt.count}"
            )
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


def reconcile(args):
    """After a merge into the list: the computed gates' stale entries deleted, counts
    lowered, duplicates merged; coverage entries are deduplicated and those of a gone path
    deleted (make coverage judges the rest). The gates judge the result; reconcile never adds."""
    root = args.root.resolve()
    directory = input_directory(root, args.inputs)
    # A report-only gate's entries (a union merge may bring one back) are deleted.
    gates = [gate for gate in (*CHECK_GATES, *REACH_GATES) if gate not in REPORTED]
    hits = collect(root, gates, directory, args.jobs, None, args.build_dir)
    spec = importlib.util.spec_from_file_location(
        "poulsback_check_project", root / "tools/check-project.py"
    )
    project = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(project)
    hits["stale"] = project.stale_names(root)
    path = root / DEBTS
    text, changes = reconcile_text(
        path.read_text(encoding="utf-8"),
        hits,
        {*CHECK_GATES, *REACH_GATES, "stale"},
        lambda name: (root / name).exists(),
    )
    path.write_text(text, encoding="utf-8")
    print(
        "reconcile: "
        + (", ".join(f"{n} {what}" for what, n in sorted(changes.items())) or "nothing to change")
    )
    return 0


def gallium_fixtures(root, directory, build_dir, jobs, extra=(), link=()):
    """The Gallium driver's host fixtures (meson suite poulsback) and the capability table (suite
    captable), built with the EXTRA compiler and LINK linker options and run in the Mesa tree of
    those options (mesa_tree) in BUILD_DIR: (the build directory, how many programs, meson test's result)."""
    if not re.fullmatch(r"i[3-6]86(?:-[-\w]+)?-linux-gnu", run(["gcc", "-dumpmachine"]).strip()):
        raise ValueError("The Gallium fixtures require a native 32-bit x86 GNU toolchain")
    helper = load_tool(root, "check-inputs.py")
    entries = helper.inputs_for(root)
    inputs = {
        n: helper.checked(directory / entries[n]["name"], entries[n]) for n in ("mesa", "wayland")
    }
    helper.prepare_tools(root, directory, build_dir)
    env = dict(
        os.environ,
        LANG="C",
        LC_ALL="C",
        PYTHONNOUSERSITE="1",
        PATH=f"{build_dir / 'check-tools/bin'}{os.pathsep}{os.environ.get('PATH', os.defpath)}",
    )
    build, env = mesa_tree(root, inputs, build_dir, env, extra, link)
    log = build.parent / "gallium.log"
    log.write_text("")
    logged(["ninja", "-C", str(build), "build.ninja"], log, env=env)  # reconfigure on a new overlay
    targets = [
        PurePosixPath(t["filename"][0]).relative_to(build).as_posix()
        for t in json.loads(run(["meson", "introspect", "--targets", str(build)], env=env))
        if t["type"] == "executable"
        and PurePosixPath(t["defined_in"]).parent.as_posix().endswith("drivers/poulsback/tests")
    ]
    logged(["ninja", "-j", str(jobs), "-C", str(build), *targets], log, env=env)
    for counts in build.rglob("*.gcda"):  # of an earlier run
        counts.unlink()
    scale = int(os.environ.get("POULSBACK_CPU_TIME_SCALE", "1"))
    env["LSAN_OPTIONS"] = f"suppressions={root / OVERLAY / 'tests/leaks.supp'}"
    tests = subprocess.run(
        ["meson", "test", "-C", str(build), "--no-rebuild", "--print-errorlogs",
         "--num-processes", str(jobs), "--timeout-multiplier", str(scale),
         "--suite", "poulsback", "--suite", "captable"],
        env=env, capture_output=True, text=True,
    )  # fmt: skip
    return build, len(targets), tests


def gallium(args):
    """make check-gallium: the fixtures as gallium_fixtures runs them, then the price of a plain draw
    (tools/draw_price.py)."""
    root = args.root.resolve()
    begin = time.monotonic()
    build, built, tests = gallium_fixtures(
        root, input_directory(root, args.inputs), (root / args.build_dir).resolve(), args.jobs
    )
    print(tests.stdout[-12000:], end="")
    print(tests.stderr[-4000:], end="", file=sys.stderr)
    print(f"gallium fixtures: {built} built, {time.monotonic() - begin:.0f} s")
    if tests.returncode:
        return tests.returncode
    begin = time.monotonic()
    draw_price = load_tool(root, "draw_price.py")
    lines, held = draw_price.check(
        root,
        build / "src/gallium/drivers/poulsback/tests" / draw_price.TARGET,
        build.parent / "draw-price",
        run(["gcc", "-dumpfullversion"]).strip(),
    )
    print(*(f"draw price: {line}" for line in lines), sep="\n")
    print(f"draw price: {time.monotonic() - begin:.0f} s")
    return 0 if held else 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, gates in (("check", CHECK_GATES), ("reach", REACH_GATES)):
        checking = commands.add_parser(name)
        checking.add_argument("--gates", help="comma-separated subset of " + ",".join(gates))
        checking.add_argument(
            "--inputs", type=Path, help="locked source archives (default: build/inputs)"
        )
        checking.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
        checking.add_argument(
            "--hits", action="store_true", help="print the current hits in the list's format"
        )
        checking.add_argument(
            "--keep",
            type=Path,
            help="keep the build outputs in this new directory, outside the checkout and input directory",
        )
        if name == "check":
            checking.add_argument(
                "--kernel",
                choices=("yes", "no", "full"),
                default="yes",
                help="yes: build the module against the prepared locked Linux tree; full: build "
                "the whole kernel (make check-kernel); no: the files it compiles are not judged",
            )
        checking.add_argument(
            "--build-dir",
            type=Path,
            default=Path("build"),
            help="scratch parent (relative to the root)",
        )
    building = commands.add_parser("series")
    building.add_argument("--series", required=True, help="a directory of kernel/linux/")
    building.add_argument(
        "--arch",
        choices=load_tool(ROOT, "build_targets.py").ARCHITECTURES,
        default="i686",
        help="built with the native compiler",
    )
    building.add_argument(
        "--inputs", type=Path, help="locked source archives (default: build/inputs)"
    )
    building.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
    building.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="where the prepared Linux trees are kept (relative to the root)",
    )
    reconciling = commands.add_parser("reconcile")
    reconciling.add_argument(
        "--inputs", type=Path, help="locked source archives (default: build/inputs)"
    )
    reconciling.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
    reconciling.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="scratch parent (relative to the root)",
    )
    fixtures = commands.add_parser("gallium")
    fixtures.add_argument(
        "--inputs", type=Path, help="locked source archives (default: build/inputs)"
    )
    fixtures.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
    fixtures.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="where the shared Mesa tree is kept (relative to the root)",
    )
    ratcheting = commands.add_parser("ratchet")
    ratcheting.add_argument("--base", default="HEAD")
    ratcheting.add_argument(
        "--repo", type=Path, help="the git checkout BASE is read from (default: the root)"
    )
    args = parser.parse_args(argv)
    try:
        if args.command == "reconcile":
            return reconcile(args)
        if args.command == "gallium":
            return gallium(args)
        if args.command == "series":
            return series(args)
        return ratchet(args) if args.command == "ratchet" else check(args)
    except (
        OSError,
        ValueError,
        RuntimeError,
        subprocess.CalledProcessError,
        StopIteration,
    ) as error:
        detail = getattr(error, "stderr", "") or ""
        print(f"quality: {error}\n{detail}"[-6000:], file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
