#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""MiniM assembler for the MSVDX MTX firmware.

The MTX inside the MSVDX video decoder runs META MiniM code: a stream of
little-endian 16-bit units, framed as a short instruction (one unit), an
extended instruction (a prefix unit with bits 15:14 = 11, then a main unit) or a
long instruction (a first unit with top nibble 0xB, then a second unit). A unit
at text byte offset o executes at TEXT_BASE + 2 * o; branch displacements count
units from the branch's own first unit.

This tool implements a deliberately small instruction subset (FORMS in
tools/mtx_decode.py) and refuses every other form. The assembler and decoder
share one table, so the build check can decode the produced image and re-encode
it bit for bit. Syntax, directives and the supported forms:
docs/hardware/video-firmware-isa.md.

Usage: mtx_assemble.py SOURCE.s --text TEXT.bin --data DATA.bin [--map MAP.txt]
       [-D NAME=VALUE ...]
"""

import argparse
import ast
from dataclasses import dataclass, field
from pathlib import Path
import re
import sys

_TOOLS = str(Path(__file__).resolve().parent)
if _TOOLS not in sys.path:
    sys.path.insert(0, _TOOLS)

from mtx_decode import (  # noqa: E402
    CODE_UNIT as CODE_UNIT,
    CONDITIONS as CONDITIONS,
    CORE_REGS as CORE_REGS,
    FORM as FORM,
    FORMS as FORMS,
    LOCAL_MARK as LOCAL_MARK,
    NOP_UNIT as NOP_UNIT,
    REGISTERS as REGISTERS,
    SIGNED_FIELDS as SIGNED_FIELDS,
    TEXT_BASE as TEXT_BASE,
    UNIT_CODE as UNIT_CODE,
    UNIT_REGS as UNIT_REGS,
    XCODE_UNIT as XCODE_UNIT,
    XUNIT_CODE as XUNIT_CODE,
    Form as Form,
    _EXT as _EXT,
    _LONG as _LONG,
    _SHORT as _SHORT,
    _sext as _sext,
    decode as decode,
    decode_units as decode_units,
    format_insn as format_insn,
    frame as frame,
    frame_tolerant as frame_tolerant,
)

CONDITION_ALIASES = {"Z": "EQ", "NZ": "NE", "LO": "CS", "HS": "CC", "N": "MI", "NC": "PL"}


class AssemblyError(ValueError):
    """A source, range or encoding error, with the source location when known."""


# ---------------------------------------------------------------------------
# Expressions
# ---------------------------------------------------------------------------

_BINOPS = {
    ast.Add: lambda a, b: a + b,
    ast.Sub: lambda a, b: a - b,
    ast.Mult: lambda a, b: a * b,
    ast.Div: lambda a, b: a // b,
    ast.FloorDiv: lambda a, b: a // b,
    ast.Mod: lambda a, b: a % b,
    ast.LShift: lambda a, b: a << b,
    ast.RShift: lambda a, b: a >> b,
    ast.BitOr: lambda a, b: a | b,
    ast.BitAnd: lambda a, b: a & b,
    ast.BitXor: lambda a, b: a ^ b,
}
_CMPOPS = {
    ast.Eq: lambda a, b: a == b,
    ast.NotEq: lambda a, b: a != b,
    ast.Lt: lambda a, b: a < b,
    ast.LtE: lambda a, b: a <= b,
    ast.Gt: lambda a, b: a > b,
    ast.GtE: lambda a, b: a >= b,
}
BUILTIN_FUNCS = {
    "HI": lambda x: (x >> 16) & 0xFFFF,
    "LO": lambda x: x & 0xFFFF,
    "UINT32_C": lambda x: x,  # the C headers' constant suffix macro
}


class Unresolved(Exception):
    """An expression names a symbol that has no value yet (a forward label)."""


def _c_to_py(text):
    text = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", text)
    text = text.replace("&&", " and ").replace("||", " or ")
    return re.sub(r"!(?!=)", " not ", text)


class Symbols:
    """Symbol table: constants (.equ, -D, .cdefs), labels and one-argument C macros."""

    def __init__(self):
        self.exprs = {}  # name -> (expression text, location)
        self.values = {}
        self.funcs = {}  # name -> (parameter, body expression)
        self.labels = {}  # name -> (section, address)

    def define(self, name, expr, loc, *, label=None):
        if name in self.exprs or name in self.values:
            raise AssemblyError(f"{loc}: symbol {name} defined twice")
        if label is not None:
            self.values[name] = expr
            self.labels[name] = label
        else:
            self.exprs[name] = (expr, loc)

    def known(self, name):
        return name in self.values or name in self.exprs

    def evaluate(self, text, loc, _stack=()):
        try:
            tree = ast.parse(_c_to_py(text).strip(), mode="eval")
        except SyntaxError as exc:
            raise AssemblyError(f"{loc}: bad expression {text!r}") from exc
        return self._eval(tree.body, loc, _stack)

    def _value(self, name, loc, stack):
        if name in self.values:
            return self.values[name]
        if name not in self.exprs:
            raise Unresolved(name)
        if name in stack:
            raise AssemblyError(f"{loc}: symbol {name} is defined in terms of itself")
        expr, where = self.exprs[name]
        value = self.evaluate(expr, where, stack + (name,))
        self.values[name] = value
        return value

    def _eval(self, node, loc, stack):
        if isinstance(node, ast.Constant) and isinstance(node.value, int):
            return node.value
        if isinstance(node, ast.Name):
            return self._value(node.id, loc, stack)
        if isinstance(node, ast.BinOp) and type(node.op) in _BINOPS:
            a, b = self._eval(node.left, loc, stack), self._eval(node.right, loc, stack)
            return _BINOPS[type(node.op)](a, b)
        if isinstance(node, ast.UnaryOp):
            v = self._eval(node.operand, loc, stack)
            if isinstance(node.op, ast.USub):
                return -v
            if isinstance(node.op, ast.UAdd):
                return v
            if isinstance(node.op, ast.Invert):
                return ~v
            if isinstance(node.op, ast.Not):
                return int(not v)
        if isinstance(node, ast.Compare) and len(node.ops) == 1 and type(node.ops[0]) in _CMPOPS:
            a = self._eval(node.left, loc, stack)
            b = self._eval(node.comparators[0], loc, stack)
            return int(_CMPOPS[type(node.ops[0])](a, b))
        if isinstance(node, ast.BoolOp):
            vals = [self._eval(v, loc, stack) for v in node.values]
            return int(all(vals) if isinstance(node.op, ast.And) else any(vals))
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and len(node.args) == 1:
            arg = self._eval(node.args[0], loc, stack)
            name = node.func.id
            if name in BUILTIN_FUNCS:
                return BUILTIN_FUNCS[name](arg & 0xFFFFFFFF)
            if name in self.funcs:
                param, body = self.funcs[name]
                body = re.sub(rf"\b{re.escape(param)}\b", f"({arg})", body)
                return self.evaluate(body, loc, stack)
        raise AssemblyError(f"{loc}: unsupported expression element {ast.dump(node)[:60]}")


# ---------------------------------------------------------------------------
# Source reading: includes, C defines, macros, conditionals
# ---------------------------------------------------------------------------


@dataclass
class Stmt:
    loc: str
    label: str | None
    op: str | None  # mnemonic or directive (lower case for directives)
    args: str
    text: str
    scope: str = ""


_CDEF = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)(\(([A-Za-z_]\w*)\))?\s+(.+?)\s*$")


def _strip_comment(line):
    out, quote = [], False
    for ch in line:
        if ch == '"':
            quote = not quote
        if ch == ";" and not quote:
            break
        out.append(ch)
    return "".join(out).rstrip()


def _split_args(text):
    args, depth, cur = [], 0, []
    for ch in text:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    if "".join(cur).strip():
        args.append("".join(cur).strip())
    return args


class Reader:
    """Flattens a source tree into statements, evaluating .equ/.if as it goes."""

    MAX_MACRO_DEPTH = 16

    def __init__(self, symbols, aliases):
        self.symbols = symbols
        self.aliases = aliases
        self.macros = {}
        self.included = set()
        self.out = []
        self.cond = []  # stack of [active, seen_true]
        self.unique = 0

    def active(self):
        return all(c[0] for c in self.cond)

    def read_file(self, path, loc="command line"):
        path = Path(path).resolve()
        if path in self.included:
            return
        if not path.is_file():
            raise AssemblyError(f"{loc}: cannot include {path}")
        self.included.add(path)
        self.read_lines(path.read_text().splitlines(), path, path.name)

    def read_cdefs(self, path, loc):
        if not path.is_file():
            raise AssemblyError(f"{loc}: cannot read C header {path}")
        text = re.sub(r"/\*.*?\*/", " ", path.read_text(), flags=re.S)
        for line in text.splitlines():
            line = line.split("//")[0]
            m = _CDEF.match(line)
            if not m or not re.fullmatch(r"[\w\s()+\-*/%<>|&^~xXuUlL]+", m.group(4)):
                continue
            name, param, body = m.group(1), m.group(3), m.group(4)
            if param:
                self.symbols.funcs[name] = (param, body)
            elif not self.symbols.known(name):
                self.symbols.define(name, body, f"{path.name}")

    def read_lines(self, lines, path, fname, macro_depth=0):
        i = 0
        while i < len(lines):
            loc = f"{fname}:{i + 1}"
            raw = lines[i]
            i += 1
            line = _strip_comment(raw).strip()
            if not line:
                continue
            word = line.split(None, 1)[0].lower()
            rest = line[len(word) :].strip()
            if word in (".if", ".else", ".endif"):
                self.conditional(word, rest, loc)
                continue
            if not self.active():
                if word == ".macro":
                    i = self.skip_macro(lines, i, loc)
                continue
            if word == ".macro":
                i = self.define_macro(lines, i, rest, loc, path)
                continue
            if word == ".include":
                self.read_file(path.parent / self.string(rest, loc), loc)
                continue
            if word == ".cdefs":
                self.read_cdefs((path.parent / self.string(rest, loc)).resolve(), loc)
                continue
            if word == ".equ":
                args = _split_args(rest)
                if len(args) != 2 or not re.fullmatch(r"[A-Za-z_]\w*", args[0]):
                    raise AssemblyError(f"{loc}: .equ NAME, EXPR")
                self.symbols.define(args[0], args[1], loc)
                continue
            if word == ".reg":
                args = _split_args(rest)
                if len(args) != 2 or args[1].upper() not in REGISTERS:
                    raise AssemblyError(f"{loc}: .reg ALIAS, REGISTER")
                if args[0].upper() in REGISTERS or args[0].upper() in self.aliases:
                    raise AssemblyError(f"{loc}: register alias {args[0]} defined twice")
                self.aliases[args[0].upper()] = args[1].upper()
                continue
            if word == ".error":
                raise AssemblyError(f"{loc}: {self.string(rest, loc)}")
            self.statement(line, loc, macro_depth)

    def string(self, text, loc):
        m = re.fullmatch(r'"([^"]*)"', text.strip())
        if not m:
            raise AssemblyError(f"{loc}: expected a quoted string")
        return m.group(1)

    def conditional(self, word, rest, loc):
        if word == ".if":
            if self.active():
                try:
                    v = bool(self.symbols.evaluate(rest, loc))
                except Unresolved as exc:
                    raise AssemblyError(f"{loc}: .if needs a defined constant ({exc})") from exc
            else:
                v = False
            self.cond.append([v, v])
        elif not self.cond:
            raise AssemblyError(f"{loc}: {word} without .if")
        elif word == ".else":
            c = self.cond[-1]
            c[0] = not c[1]
            c[1] = True
        else:
            self.cond.pop()

    def skip_macro(self, lines, i, loc):
        while i < len(lines):
            if _strip_comment(lines[i]).strip().lower() == ".endm":
                return i + 1
            i += 1
        raise AssemblyError(f"{loc}: .macro without .endm")

    def define_macro(self, lines, i, rest, loc, path):
        parts = rest.replace(",", " ").split()
        if not parts:
            raise AssemblyError(f"{loc}: .macro NAME [params]")
        name, params = parts[0].upper(), parts[1:]
        if name in self.macros:
            raise AssemblyError(f"{loc}: macro {name} defined twice")
        end = self.skip_macro(lines, i, loc)
        self.macros[name] = (params, lines[i : end - 1], path)
        return end

    def statement(self, line, loc, macro_depth):
        label = None
        m = re.match(r"^((?:\.L)?[A-Za-z_]\w*):\s*(.*)$", line)
        if m:
            label, line = m.group(1), m.group(2).strip()
        if not line:
            self.out.append(Stmt(loc, label, None, "", ""))
            return
        op, _, args = line.partition(" ")
        args = args.strip()
        if op.upper() in self.macros:
            if label:
                self.out.append(Stmt(loc, label, None, "", ""))
            self.expand(op.upper(), args, loc, macro_depth)
            return
        self.out.append(
            Stmt(loc, label, op.lower() if op.startswith(".") else op.upper(), args, line)
        )

    def expand(self, name, args, loc, depth):
        if depth >= self.MAX_MACRO_DEPTH:
            raise AssemblyError(f"{loc}: macro {name} nests too deep")
        params, body, path = self.macros[name]
        values = _split_args(args)
        if len(values) != len(params):
            raise AssemblyError(
                f"{loc}: macro {name} takes {len(params)} arguments, got {len(values)}"
            )
        self.unique += 1
        lines = []
        for text in body:
            for p, v in sorted(zip(params, values), key=lambda pv: -len(pv[0])):
                text = text.replace("\\" + p, v)
            lines.append(text.replace("\\@", str(self.unique)))
        self.read_lines(lines, path, f"{loc}({name})", depth + 1)


# ---------------------------------------------------------------------------
# Operands
# ---------------------------------------------------------------------------


def _reg(text, aliases):
    t = text.strip().upper()
    t = aliases.get(t, t)
    if t not in REGISTERS:
        return None
    return REGISTERS[t]


def _parse_operands(form, args, aliases, evaluate):
    """Return {field: value} or None if `args` does not have this form's shape.
    `evaluate(text)` returns an int or None when the value is not yet known.
    Raises AssemblyError for a shape match with an out-of-range value."""
    templ = [t.strip() for t in form.operands.split(",")] if form.operands else []
    vals = _split_args(args) if args else []
    if len(templ) != len(vals):
        return None
    fields, unknown = {}, set()

    def put(name, v):
        if name in fields and fields[name] != v:
            raise _Mismatch()
        fields[name] = v

    def reg(t, text):
        kind, uf, rf = t.split(":")
        r = _reg(text, aliases)
        if r is None:
            raise _Mismatch()
        unit, idx = r
        if kind == "D":
            if unit not in ("D0", "D1"):
                raise _Mismatch()
            put(uf, int(unit[1]))
        elif kind == "A":
            if unit not in ("A0", "A1"):
                raise _Mismatch()
            put(uf, int(unit[1]))
        elif kind == "X":
            put(uf, XUNIT_CODE[unit])
        else:
            if unit not in UNIT_CODE:
                raise _Mismatch()
            put(uf, UNIT_CODE[unit])
        if idx >= 1 << form.widths[rf]:
            raise _Mismatch()
        put(rf, idx)

    try:
        for t, v in zip(templ, vals):
            if t == "PC":
                if v.strip().upper() != "PC":
                    raise _Mismatch()
            elif t[0] == "=":
                if _reg(v, aliases) != REGISTERS[t[1:].upper()]:
                    raise _Mismatch()
            elif t[0] in "DAUX":
                reg(t, v)
            elif t[0] == "#":
                if not v.startswith("#"):
                    raise _Mismatch()
                value = evaluate(v[1:])
                if value is None:
                    unknown.add(t[1:])
                put(t[1:], value)
            elif t[0] == "@":
                if v.startswith("#"):
                    raise _Mismatch()
                value = evaluate(v)
                if value is None:
                    unknown.add(t[1:])
                put(t[1:], value)
            elif t[0] == "[":
                m = re.fullmatch(r"\[\s*([\w.]+)\s*(?:([+-])\s*#(.+))?\]", v.strip())
                mt = re.fullmatch(r"\[(U:\w+:\w+)\+#(\w+)\*4\]", t)
                if not m:
                    raise _Mismatch()
                reg(mt.group(1), m.group(1))
                offset = 0
                if m.group(3) is not None:
                    offset = evaluate(m.group(3))
                    if offset is not None and m.group(2) == "-":
                        offset = -offset
                if offset is None:
                    unknown.add(mt.group(2))
                put(mt.group(2), offset)
    except _Mismatch:
        return None
    xunits = [XCODE_UNIT[fields[t.split(":")[1]]] for t in templ if t.startswith("X:")]
    if xunits and not any(u in CORE_REGS for u in xunits):
        return None
    return fields, unknown


class _Mismatch(Exception):
    pass


# ---------------------------------------------------------------------------
# Assembly
# ---------------------------------------------------------------------------


@dataclass
class Insn:
    """One placed instruction: its form, operand fields and address."""

    stmt: Stmt
    form: Form
    section: str
    offset: int
    address: int
    fields: dict = field(default_factory=dict)
    units: tuple = ()


@dataclass
class Image:
    text: bytes
    data: bytes
    data_base: int
    symbols: dict  # name -> (section, address)
    insns: list
    constants: dict
    aliases: dict = field(default_factory=dict)

    def text_words(self):
        """The text as 32-bit little-endian words, padded with a NOP unit."""
        text = self.text + (NOP_UNIT.to_bytes(2, "little") if len(self.text) % 4 else b"")
        return [int.from_bytes(text[i : i + 4], "little") for i in range(0, len(text), 4)]

    def data_words(self):
        data = self.data + bytes(-len(self.data) % 4)
        return [int.from_bytes(data[i : i + 4], "little") for i in range(0, len(data), 4)]

    def functions(self):
        """Text symbols that are not local labels, sorted by address: (address, name)."""
        return sorted(
            (addr, name)
            for name, (sec, addr) in self.symbols.items()
            if sec == "text" and LOCAL_MARK not in name
        )

    def function_at(self, address):
        name = None
        for addr, sym in self.functions():
            if addr > address:
                break
            name = sym
        return name

    def map_text(self):
        lines = ["# MSVDX firmware map: symbols, then the instruction listing", "# symbols"]
        for name, (sec, addr) in sorted(self.symbols.items(), key=lambda kv: (kv[1][1], kv[0])):
            lines.append(f"{addr:08x} {sec:<4} {name}")
        lines.append("# listing (execution address, units, source)")
        for insn in self.insns:
            units = " ".join(f"{u:04x}" for u in insn.units)
            if insn.section == "text":
                lines.append(
                    f"{insn.address:08x}  {units:<9}  {format_insn(insn.form, insn.fields, insn.address)}  ; {insn.stmt.loc}"
                )
        return "\n".join(lines) + "\n"


def _mangle(text, scope):
    return re.sub(r"(?<![\w.])\.L(\w+)", lambda m: f"{scope}{LOCAL_MARK}{m.group(1)}", text)


class Assembler:
    def __init__(self, defines=None):
        self.symbols = Symbols()
        self.aliases = {}
        for name, value in (defines or {}).items():
            self.symbols.define(name, str(value), "command line")

    def assemble_file(self, path):
        reader = Reader(self.symbols, self.aliases)
        reader.read_file(path)
        if reader.cond:
            raise AssemblyError(f"{path}: .if without .endif")
        return self.assemble_statements(reader.out)

    def evaluator(self, scope, loc, final):
        def evaluate(text):
            try:
                return self.symbols.evaluate(_mangle(text, scope), loc)
            except Unresolved as exc:
                if final:
                    raise AssemblyError(f"{loc}: undefined symbol {exc}") from exc
                return None

        return evaluate

    @staticmethod
    def split_mnemonic(op):
        """(table mnemonic, condition code or None): BEQ -> (B, 1), B -> (B, 0)."""
        if op == "B":
            return "B", 0
        if op.startswith("B") and op not in {f.mnemonic for f in FORMS}:
            name = CONDITION_ALIASES.get(op[1:], op[1:])
            if name in CONDITIONS:
                return "B", CONDITIONS.index(name)
        return op, None

    def parse(self, form, stmt, final):
        _, cc = self.split_mnemonic(stmt.op)
        parsed = _parse_operands(
            form, stmt.args, self.aliases, self.evaluator(stmt.scope, stmt.loc, final)
        )
        if parsed is not None and cc is not None:
            parsed[0]["cc"] = cc
        return parsed

    def choose_form(self, stmt):
        """Layout-time choice: the first table form whose shape and ranges fit. A value
        that is not known yet (a forward label) selects a form with a wide field."""
        mnemonic, _ = self.split_mnemonic(stmt.op)
        shape_seen = False
        for form in FORMS:
            if form.mnemonic != mnemonic:
                continue
            parsed = self.parse(form, stmt, final=False)
            if parsed is None:
                continue
            shape_seen = True
            if self.fits(form, *parsed):
                return form
        if shape_seen:
            raise AssemblyError(
                f"{stmt.loc}: {stmt.text}: value out of range for every {mnemonic} form"
            )
        raise AssemblyError(f"{stmt.loc}: {stmt.text}: not a supported instruction form")

    @staticmethod
    def fits(form, fields, unknown):
        for name, v in fields.items():
            width = form.widths.get(name)
            if width is None:
                continue
            if name in SIGNED_FIELDS:
                continue  # displacements and offsets are checked once addresses are known
            if name in unknown:
                if width < 16:  # a value not known yet takes a 16-bit immediate form
                    return False
                continue
            if not 0 <= v < (1 << width):
                return False
        return True

    def assemble_statements(self, stmts):
        # Layout: choose each instruction's form, place labels.
        sections = {"text": bytearray(), "data": bytearray()}
        offsets = {"text": 0, "data": 0}
        data_base = None
        section, scope = "text", ""
        insns, pending = [], []
        for stmt in stmts:
            if stmt.label:
                if not stmt.label.startswith(".L"):
                    scope = stmt.label
                name = _mangle(stmt.label, scope)
                if section == "data" and data_base is None:
                    raise AssemblyError(f"{stmt.loc}: .data_base must precede data labels")
                base = (
                    TEXT_BASE + 2 * offsets["text"]
                    if section == "text"
                    else data_base + offsets["data"]
                )
                self.symbols.define(name, base, stmt.loc, label=(section, base))
            stmt.scope = scope
            op = stmt.op
            if op is None:
                continue
            if op in (".text", ".data"):
                section = op[1:]
                continue
            if op == ".data_base":
                if data_base is not None or offsets["data"]:
                    raise AssemblyError(f"{stmt.loc}: .data_base given twice or after data")
                data_base = self.value(stmt.args, stmt)
                continue
            if op == ".assert":
                pending.append(stmt)
                continue
            if op in (".word", ".space", ".align"):
                n = self.directive_size(stmt, section, offsets[section])
                if op == ".word":
                    insns.append(Insn(stmt, None, section, offsets[section], 0))
                elif section == "text":  # NOP fill units are placed instructions
                    nop = Stmt(stmt.loc, None, "NOP", "", "NOP", stmt.scope)
                    for off in range(offsets["text"], offsets["text"] + n, 2):
                        insns.append(Insn(nop, FORM["nop"], "text", off, TEXT_BASE + 2 * off))
                offsets[section] += n
                if op != ".word":
                    fill = NOP_UNIT.to_bytes(2, "little") if section == "text" else b"\0\0"
                    sections[section].extend((fill * (n // 2 + 1))[:n])
                else:
                    sections[section].extend(bytes(n))
                continue
            if op.startswith("."):
                raise AssemblyError(f"{stmt.loc}: unknown directive {op}")
            if section != "text":
                raise AssemblyError(f"{stmt.loc}: instruction outside .text")
            form = self.choose_form(stmt)
            addr = TEXT_BASE + 2 * offsets["text"]
            insns.append(Insn(stmt, form, "text", offsets["text"], addr))
            offsets["text"] += form.size
            sections["text"].extend(bytes(form.size))
        if offsets["data"] and data_base is None:
            raise AssemblyError("data without .data_base")
        # Emit: encode with every symbol known.
        for insn in insns:
            stmt = insn.stmt
            if insn.form is None:
                words = [self.value(a, stmt) & 0xFFFFFFFF for a in _split_args(stmt.args)]
                blob = b"".join(w.to_bytes(4, "little") for w in words)
                sections[insn.section][insn.offset : insn.offset + len(blob)] = blob
                continue
            form = insn.form
            fields, _ = self.parse(form, stmt, final=True)
            fields = self.finish_fields(form, fields, insn.address, stmt)
            insn.fields = fields
            insn.units = form.encode(fields)
            blob = b"".join(u.to_bytes(2, "little") for u in insn.units)
            sections["text"][insn.offset : insn.offset + len(blob)] = blob
        for stmt in pending:
            scope_eval = self.evaluator(stmt.scope, stmt.loc, True)
            args = _split_args(stmt.args)
            if not args or not scope_eval(args[0]):
                msg = self_string(args[1]) if len(args) > 1 else stmt.args
                raise AssemblyError(f"{stmt.loc}: assertion failed: {msg}")
        consts = {}
        for name in list(self.symbols.exprs):
            try:
                consts[name] = self.symbols._value(name, "symbols", ())
            except (Unresolved, AssemblyError):
                continue
        return Image(
            bytes(sections["text"]),
            bytes(sections["data"]),
            data_base or 0,
            dict(self.symbols.labels),
            [i for i in insns if i.form is not None],
            consts,
            dict(self.aliases),
        )

    def value(self, text, stmt):
        return self.evaluator(stmt.scope, stmt.loc, True)(text)

    def directive_size(self, stmt, section, offset):
        if stmt.op == ".word":
            if section != "data":
                raise AssemblyError(f"{stmt.loc}: .word only in .data")
            if offset % 4:
                raise AssemblyError(f"{stmt.loc}: .word at an unaligned data offset")
            return 4 * len(_split_args(stmt.args))
        n = self.value(stmt.args, stmt)
        if stmt.op == ".space":
            if section != "data" or n < 0 or n % 4:
                raise AssemblyError(f"{stmt.loc}: .space takes a word multiple, in .data only")
            return n
        if n <= 0 or n & (n - 1) or (section == "text" and n % 2):
            raise AssemblyError(f"{stmt.loc}: .align takes a power of two")
        return -offset % n

    def finish_fields(self, form, fields, address, stmt):
        fields = dict(fields)
        templ = form.operands
        for name in list(fields):
            width = form.widths.get(name)
            if f"@{name}" in templ:
                target = fields[name]
                delta = target - address
                if delta % 4:
                    raise AssemblyError(
                        f"{stmt.loc}: branch target {target:#x} is not an instruction address"
                    )
                disp = delta // 4
                if not -(1 << (width - 1)) <= disp < (1 << (width - 1)):
                    raise AssemblyError(f"{stmt.loc}: branch displacement {disp} out of range")
                fields[name] = disp & ((1 << width) - 1)
            elif f"#{name}*4" in templ:
                off = fields[name]
                if off % 4:
                    raise AssemblyError(f"{stmt.loc}: memory offset {off} is not a word multiple")
                words = off // 4
                if not -(1 << (width - 1)) <= words < (1 << (width - 1)):
                    raise AssemblyError(f"{stmt.loc}: memory offset {off} out of range")
                fields[name] = words & ((1 << width) - 1)
            elif width is not None and not 0 <= fields[name] < (1 << width):
                raise AssemblyError(
                    f"{stmt.loc}: {stmt.text}: field {name}={fields[name]} out of range"
                )
        return fields


def self_string(text):
    m = re.fullmatch(r'\s*"([^"]*)"\s*', text)
    return m.group(1) if m else text


def assemble(path, defines=None):
    return Assembler(defines).assemble_file(path)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("source")
    parser.add_argument("--text", required=True, help="output: text bytes")
    parser.add_argument("--data", required=True, help="output: data bytes")
    parser.add_argument("--map", help="output: symbols and listing")
    parser.add_argument("-D", dest="defines", action="append", default=[], metavar="NAME=VALUE")
    args = parser.parse_args(argv)
    defines = {}
    for d in args.defines:
        name, _, value = d.partition("=")
        defines[name] = value or "1"
    try:
        image = assemble(args.source, defines)
    except AssemblyError as exc:
        print(f"mtx_assemble: {exc}", file=sys.stderr)
        return 1
    Path(args.text).write_bytes(image.text)
    Path(args.data).write_bytes(image.data)
    if args.map:
        Path(args.map).write_text(image.map_text())
    print(
        f"mtx_assemble: text {len(image.text)} B, data {len(image.data)} B at {image.data_base:#010x}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
