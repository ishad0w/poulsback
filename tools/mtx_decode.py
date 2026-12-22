#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""META MiniM instruction decoder for the MSVDX MTX firmware.

Decodes a raw MiniM text image (mtx_assemble.py --text output), a v2 firmware
container, or the generated C header (kernel/video/poulsback_msvdx_fw_image.h).
For containers and headers, text and data are split by the container header
and data words are not disassembled.

Usage:
  mtx_decode.py FILE [--base ADDR] [--map MAP.txt] [--around ADDR[:N]] [--stats]

Exit codes:
  0  decoded with no unknown units
  1  decoded, but one or more unknown or unframed units are present
  2  bad input (unreadable file, invalid format, odd length, or bad option)
"""

import argparse
import collections
from dataclasses import dataclass, field
from pathlib import Path
import re
import signal
import struct
import sys

TEXT_BASE = 0x80900000
NOP_UNIT = 0x93FE
# Local labels (.Lname) are stored as <enclosing label><LOCAL_MARK>name.
LOCAL_MARK = "__L_"
DATA_WINDOW_BASE = 0x82880000
MAX_REGION_BYTES = 32768
OURS_FW_VER = 0x5042

CONDITIONS = (
    "A", "EQ", "NE", "CS", "CC", "MI", "PL", "VS",
    "VC", "HI", "LS", "GE", "LT", "GT", "LE", "NV",
)  # fmt: skip

# Register files of the general-purpose subset: index = the register field value.
UNIT_REGS = {
    "D0": ("D0Re0", "D0Ar6", "D0Ar4", "D0Ar2", "D0FrT", "D0.5", "D0.6", "D0.7"),
    "D1": ("D1Re0", "D1Ar5", "D1Ar3", "D1Ar1", "D1RtP", "D1.5", "D1.6", "D1.7"),
    "A0": ("A0StP", "A0FrP", "A0.2", "A0.3"),
    "A1": ("A1GbP", "A1LbP", "A1.2", "A1.3"),
}
# 2-bit base-unit code used by memory, call and unit-to-unit forms.
UNIT_CODE = {"A1": 0, "D0": 1, "D1": 2, "A0": 3}
CODE_UNIT = {v: k for k, v in UNIT_CODE.items()}
# Core control (CT) and trigger (TR) registers, named for the subset in use
# (reference section 2.1 register tables); reachable only by the extended
# unit-to-unit MOV, which carries 4-bit unit codes.
CORE_REGS = {
    "CT": ("TXENABLE", "TXMODE", "TXSTATUS", "TXRPT"),
    "TR": ("TXSTAT", "TXMASK", "TXSTATI", "TXMASKI", "TXPOLL", "TR.5", "TXPOLLI", "TR.7"),
}
XUNIT_CODE = {"CT": 0, "D0": 1, "D1": 2, "A0": 3, "A1": 4, "TR": 7}
XCODE_UNIT = {v: k for k, v in XUNIT_CODE.items()}
REGISTERS = {}
for _unit, _names in {**UNIT_REGS, **CORE_REGS}.items():
    for _i, _name in enumerate(_names):
        REGISTERS[_name.upper()] = (_unit, _i)
        REGISTERS[f"{_unit}.{_i}"] = (_unit, _i)


class DecodeError(ValueError):
    """Unreadable or malformed input to the CLI."""


# ---------------------------------------------------------------------------
# Encoding table
#
# Each unit pattern lists its bits from 15 down to 0. A token is a literal bit
# run ("1011"), a whole field ("rd:3") or a slice of a wider field ("i[15:5]").
# Operand templates (comma-separated):
#   D:u:r  data register, 1-bit unit field u (0 = D0, 1 = D1), register field r
#   A:u:r  address register, 1-bit unit field u (0 = A0, 1 = A1)
#   U:u:r  any register, 2-bit unit code field u (UNIT_CODE)
#   X:u:r  core or general register, 4-bit unit code field u (XUNIT_CODE)
#   =Reg   fixed register operand (no encoded register field)
#   #f     unsigned immediate field f
#   @f     branch target; f = signed displacement in 16-bit units
#   [U:u:r+#f*4]  memory: base register and signed offset field f in words
#   PC     the program counter
# A field named twice in a template must receive the same value (tied operands).
# ---------------------------------------------------------------------------


@dataclass
class Form:
    key: str
    mnemonic: str
    kind: str  # "short", "ext" or "long"
    units: tuple
    operands: str
    fixed: dict = field(default_factory=dict)
    mask: list = field(default_factory=list)
    value: list = field(default_factory=list)
    slices: list = field(default_factory=list)  # (unit, field, hi, lo, bit position)
    widths: dict = field(default_factory=dict)

    def __post_init__(self):
        for u, pattern in enumerate(self.units):
            pos, mask, value = 16, 0, 0
            for tok in pattern.split():
                if re.fullmatch(r"[01]+", tok):
                    pos -= len(tok)
                    mask |= ((1 << len(tok)) - 1) << pos
                    value |= int(tok, 2) << pos
                    continue
                m = re.fullmatch(r"(\w+)(?::(\d+)|\[(\d+):(\d+)\])", tok)
                if not m:
                    raise ValueError(f"{self.key}: bad pattern token {tok!r}")
                name = m.group(1)
                hi, lo = (
                    (int(m.group(2)) - 1, 0) if m.group(2) else (int(m.group(3)), int(m.group(4)))
                )
                pos -= hi - lo + 1
                self.slices.append((u, name, hi, lo, pos))
                self.widths[name] = max(self.widths.get(name, 0), hi + 1)
            if pos != 0:
                raise ValueError(f"{self.key}: unit {u} pattern is {16 - pos} bits")
            self.mask.append(mask)
            self.value.append(value)
        for name in self.fixed:
            if name not in self.widths:
                raise ValueError(f"{self.key}: fixed field {name} not in pattern")

    @property
    def size(self):
        return 2 * len(self.units)

    def encode(self, fields):
        fields = {**fields, **self.fixed}
        units = list(self.value)
        for u, name, hi, lo, pos in self.slices:
            width = hi - lo + 1
            units[u] |= ((fields[name] >> lo) & ((1 << width) - 1)) << pos
        return tuple(units)

    def match(self, units):
        if len(units) != len(self.units):
            return None
        if any((x & m) != v for x, m, v in zip(units, self.mask, self.value)):
            return None
        fields = {}
        for u, name, hi, lo, pos in self.slices:
            width = hi - lo + 1
            fields[name] = fields.get(name, 0) | (((units[u] >> pos) & ((1 << width) - 1)) << lo)
        if any(fields[k] != v for k, v in self.fixed.items()):
            return None
        # Unit-to-unit operands: only the units and registers of the subset, and
        # one side a core (CT/TR) register; moves between D and A units stay out.
        xunits = []
        for t in (t.strip() for t in self.operands.split(",")) if self.operands else ():
            if t.startswith("X:"):
                _, uf, rf = t.split(":")
                unit = XCODE_UNIT.get(fields[uf])
                if unit is None or fields[rf] >= len({**UNIT_REGS, **CORE_REGS}[unit]):
                    return None
                xunits.append(unit)
        if xunits and not any(u in CORE_REGS for u in xunits):
            return None
        # A 3-bit register field can name A0/A1 registers 4-7, which the unit has not.
        for kind, uf, rf in _UNIT_OPERAND.findall(self.operands or ""):
            if fields[rf] >= len(UNIT_REGS[_operand_unit(kind, fields[uf])]):
                return None
        return fields


# Short (one unit). Facts: Meta HTP GP instruction set reference rev 2.1.235,
# section 3.2 MiniM core diagrams; see docs/hardware/video-firmware-isa.md.
_SHORT = "short"
_EXT = "ext"
_LONG = "long"
_PREFIX_ALU = "11 0 0 i[15:5] h:1"  # extended data/address ALU: high 11 immediate bits, H
_PREFIX_CMP = "11 0 i[15:5] 0 0"  # extended compare/test: high 11 immediate bits, M=0, H=0
_PREFIX_BRANCH = "11 o[18:5]"  # extended branch: high 14 displacement bits

FORMS = (
    Form("mov_d_i5", "MOV", _SHORT, ("0000 1 du:1 rd:3 i:5 1 0",), "D:du:rd, #i"),
    Form("add_d_i5", "ADD", _SHORT, ("0000 1 du:1 rd:3 i:5 0 0",), "D:du:rd, D:du:rd, #i"),
    Form("sub_d_i5", "SUB", _SHORT, ("0001 1 du:1 rd:3 i:5 0 0",), "D:du:rd, D:du:rd, #i"),
    Form("and_d_i5", "AND", _SHORT, ("0010 1 du:1 rd:3 i:5 0 0",), "D:du:rd, D:du:rd, #i"),
    Form("or_d_i5", "OR", _SHORT, ("0011 1 du:1 rd:3 i:5 0 0",), "D:du:rd, D:du:rd, #i"),
    Form("add_d_rr", "ADD", _SHORT, ("0000 0 du:1 rd:3 rs:3 rt:3 0",), "D:du:rd, D:du:rs, D:du:rt"),
    Form("sub_d_rr", "SUB", _SHORT, ("0001 0 du:1 rd:3 rs:3 rt:3 0",), "D:du:rd, D:du:rs, D:du:rt"),
    Form("mov_d_rr", "MOV", _SHORT, ("0000 0 du:1 rd:3 000 rt:3 1",), "D:du:rd, D:du:rt"),
    Form("lsl_d_i5", "LSL", _SHORT, ("0101 1 du:1 rd:3 i:5 0 0",), "D:du:rd, D:du:rd, #i"),
    Form("lsr_d_i5", "LSR", _SHORT, ("0101 1 du:1 rd:3 i:5 0 1",), "D:du:rd, D:du:rd, #i"),
    Form("cmp_d_i5", "CMP", _SHORT, ("0111 0 1 du:1 rs:3 i:5 0",), "D:du:rs, #i"),
    Form("tst_d_i5", "TST", _SHORT, ("0111 1 1 du:1 rs:3 i:5 0",), "D:du:rs, #i"),
    Form("cmp_d_rr", "CMP", _SHORT, ("0111 0 0 du:1 rs:3 00 rt:3 0",), "D:du:rs, D:du:rt"),
    Form("mov_pc", "MOV", _SHORT, ("1001 1100 00 rs:3 0 bu:2",), "PC, U:bu:rs"),
    Form("nop", "NOP", _SHORT, ("1001 0011 1111 1110",), ""),
    Form("rth", "RTH", _SHORT, ("1001 1100 1110 1111",), ""),
    # Extended (prefix + main), section 3.2 MiniM extended diagrams.
    Form("mov_d_i16", "MOV", _EXT, (_PREFIX_ALU, "0000 1 du:1 rd:3 i[4:0] 1 0"), "D:du:rd, #i", {"h": 0}),
    Form("movt_d_i16", "MOVT", _EXT, (_PREFIX_ALU, "0000 1 du:1 rd:3 i[4:0] 1 0"), "D:du:rd, #i", {"h": 1}),
    Form("add_d_i16", "ADD", _EXT, (_PREFIX_ALU, "0000 1 du:1 rd:3 i[4:0] 0 0"), "D:du:rd, D:du:rd, #i", {"h": 0}),
    Form("sub_d_i16", "SUB", _EXT, (_PREFIX_ALU, "0001 1 du:1 rd:3 i[4:0] 0 0"), "D:du:rd, D:du:rd, #i", {"h": 0}),
    Form("and_d_i16", "AND", _EXT, (_PREFIX_ALU, "0010 1 du:1 rd:3 i[4:0] 0 0"), "D:du:rd, D:du:rd, #i", {"h": 0}),
    Form("or_d_i16", "OR", _EXT, (_PREFIX_ALU, "0011 1 du:1 rd:3 i[4:0] 0 0"), "D:du:rd, D:du:rd, #i", {"h": 0}),
    Form("cmp_d_i16", "CMP", _EXT, (_PREFIX_CMP, "0111 0 1 du:1 rs:3 i[4:0] 0"), "D:du:rs, #i"),
    Form("tst_d_i16", "TST", _EXT, (_PREFIX_CMP, "0111 1 1 du:1 rs:3 i[4:0] 0"), "D:du:rs, #i"),
    Form("mov_a_i16", "MOV", _EXT, (_PREFIX_ALU, "1000 0 1 au:1 rd:2 i[4:0] 1 0"), "A:au:rd, #i", {"h": 0}),
    Form("movt_a_i16", "MOVT", _EXT, (_PREFIX_ALU, "1000 0 1 au:1 rd:2 i[4:0] 1 0"), "A:au:rd, #i", {"h": 1}),
    Form("add_a_i16", "ADD", _EXT, (_PREFIX_ALU, "1000 0 1 au:1 rd:2 i[4:0] 0 0"), "A:au:rd, A:au:rd, #i", {"h": 0}),
    Form("sub_a_i16", "SUB", _EXT, (_PREFIX_ALU, "1000 1 1 au:1 rd:2 i[4:0] 0 0"), "A:au:rd, A:au:rd, #i", {"h": 0}),
    Form("bcc", "B", _EXT, (_PREFIX_BRANCH, "1001 00 o[4:0] cc:4 0"), "@o"),
    Form("callr", "CALLR", _EXT, ("11 o[18:10] bu:2 rr:3", "1001 1 0 o[9:0]"), "U:bu:rr, @o"),
    Form("mov_uu", "MOV", _EXT, ("11 rs[4:2] rd[4:2] us:4 ud:4", "1001 1100 1000 rs[1:0] rd[1:0]"), "X:ud:rd, X:us:rs"),
    # Long (first unit 0xB + second unit), section 3.6; SETD sub-opcode is 0x5
    # (the reference prints 0x7, which is GETx's sub-opcode).
    Form("getd", "GETD", _LONG, ("1011 0111 rd:3 o[11:7]", "01 o[6:0] ba:2 bd:2 1 0 rb:1"), "U:bd:rd, [U:ba:rb+#o*4]"),
    Form("setd", "SETD", _LONG, ("1011 0101 rd:3 o[11:7]", "01 o[6:0] ba:2 bd:2 1 0 rb:1"), "[U:ba:rb+#o*4], U:bd:rd"),
    # Co-processor 0 port, the two fixed forms the SR_SETUP path uses: a 64-bit
    # write of {D0FrT, D1Ar5} and a 64-bit read of the read port into {D0Ar6,
    # D1Ar3}. "=Reg" is a fixed operand: these forms encode no register field.
    Form("cpwl", "CPWL", _LONG, ("1011 0100 1000 0001", "1100 0000 0000 0000"), "=D0FrT, =D1Ar5"),
    Form("cprl", "CPRL", _LONG, ("1011 0010 0000 0001", "0100 0100 0010 0000"), "=D0Ar6, =D1Ar3"),
)  # fmt: skip
FORM = {f.key: f for f in FORMS}
SIGNED_FIELDS = {"o"}


def _sext(v, width):
    return v - (1 << width) if v & (1 << (width - 1)) else v


# ---------------------------------------------------------------------------
# Decoding
# ---------------------------------------------------------------------------


_UNIT_OPERAND = re.compile(r"\b([DAU]):(\w+):(\w+)")


def _operand_unit(kind, u):
    return {"D": f"D{u}", "A": f"A{u}"}.get(kind) or CODE_UNIT[u]


def _unit_name(form, kind, ufield, rfield, fields):
    u = fields[ufield]
    if kind == "X":
        unit = XCODE_UNIT[u]
        names = {**UNIT_REGS, **CORE_REGS}[unit]
        idx = fields[rfield]
        return names[idx] if idx < len(names) else f"{unit}.{idx}"
    return UNIT_REGS[_operand_unit(kind, u)][fields[rfield]]


def format_insn(form, fields, address):
    """Canonical text of one decoded instruction; parses back to the same fields."""
    mnemonic = form.mnemonic
    if form.key == "bcc":
        mnemonic = "B" if fields["cc"] == 0 else "B" + CONDITIONS[fields["cc"]]
    if not form.operands:
        return mnemonic
    out = []
    for t in (t.strip() for t in form.operands.split(",")):
        if t == "PC":
            out.append("PC")
        elif t[0] == "=":
            out.append(t[1:])
        elif t[0] in "DAUX":
            out.append(_unit_name(form, *t.split(":"), fields))
        elif t[0] == "#":
            out.append(f"#{fields[t[1:]]:#x}")
        elif t[0] == "@":
            disp = _sext(fields[t[1:]], form.widths[t[1:]])
            out.append(f"{address + 4 * disp:#010x}")
        else:
            mt = re.fullmatch(r"\[(U:\w+:\w+)\+#(\w+)\*4\]", t)
            base = _unit_name(form, *mt.group(1).split(":"), fields)
            off = 4 * _sext(fields[mt.group(2)], form.widths[mt.group(2)])
            out.append(f"[{base}{'+' if off >= 0 else '-'}#{abs(off):#x}]")
    return f"{mnemonic} {', '.join(out)}"


def branch_target(form, fields, address):
    """Target execution address of a branch or call instruction, or None."""
    if form is None or form.key not in ("bcc", "callr"):
        return None
    return address + 4 * _sext(fields["o"], form.widths["o"])


def frame(text):
    """Split text bytes into instructions: yields (byte offset, kind, units)."""
    if len(text) % 2:
        raise ValueError("text is not a whole number of 16-bit units")
    units = [int.from_bytes(text[i : i + 2], "little") for i in range(0, len(text), 2)]
    i = 0
    while i < len(units):
        top = units[i] >> 12
        kind = _EXT if top >= 0xC else (_LONG if top == 0xB else _SHORT)
        n = 1 if kind == _SHORT else 2
        if i + n > len(units):
            raise ValueError(f"text offset {2 * i:#x}: {kind} instruction runs past the end")
        # An extended instruction's main unit never starts like a first unit; a
        # long one's second unit may (for example CPWL's 0xc000).
        if kind == _EXT and units[i + 1] >> 12 >= 0xB:
            raise ValueError(
                f"text offset {2 * i:#x}: {kind} second unit {units[i + 1]:#06x} is a framing unit"
            )
        yield 2 * i, kind, tuple(units[i : i + n])
        i += n


def frame_tolerant(text):
    """frame(), but a unit that does not frame is yielded alone with kind=None."""
    units = [int.from_bytes(text[i : i + 2], "little") for i in range(0, len(text) - 1, 2)]
    i = 0
    while i < len(units):
        top = units[i] >> 12
        n = 1 if top < 0xB else 2
        if n == 2 and (i + 1 >= len(units) or (top >= 0xC and units[i + 1] >> 12 >= 0xB)):
            yield 2 * i, None, (units[i],)
            i += 1
            continue
        kind = _SHORT if n == 1 else (_LONG if top == 0xB else _EXT)
        yield 2 * i, kind, tuple(units[i : i + n])
        i += n


def decode_units(kind, units):
    """(form, fields) of one framed instruction, or (None, None)."""
    hits = [(f, fl) for f in FORMS if f.kind == kind for fl in [f.match(units)] if fl is not None]
    if len(hits) > 1:
        raise ValueError(f"ambiguous units {units}: {[f.key for f, _ in hits]}")
    return hits[0] if hits else (None, None)


def decode(text, base=TEXT_BASE):
    """Decode a whole text: list of (address, units, form, fields); form None = unknown."""
    out = []
    for off, kind, units in frame(text):
        form, fields = decode_units(kind, units)
        out.append((base + 2 * off, units, form, fields))
    return out


def decode_tolerant(text, base=TEXT_BASE):
    """Tolerant decode: list of (address, kind, units, form, fields)."""
    out = []
    for off, kind, units in frame_tolerant(text):
        form, fields = decode_units(kind, units) if kind is not None else (None, None)
        out.append((base + 2 * off, kind, units, form, fields))
    return out


# ---------------------------------------------------------------------------
# Input loading (raw text, v2 container, generated C header) and map files
# ---------------------------------------------------------------------------


def _v2_header_valid(ver, text_words, data_words, data_addr):
    return (
        0 < ver <= 0xFFFF
        and text_words > 0
        and 4 * text_words <= MAX_REGION_BYTES
        and 4 * data_words <= MAX_REGION_BYTES
        and DATA_WINDOW_BASE <= data_addr < DATA_WINDOW_BASE + MAX_REGION_BYTES
        and data_addr % 4 == 0
    )


def _extract_container_text(words, label):
    if len(words) < 4:
        raise DecodeError(f"{label}: v2 container shorter than 4-word header")
    ver, text_words, data_words, data_addr = words[:4]
    if not _v2_header_valid(ver, text_words, data_words, data_addr):
        raise DecodeError(
            f"{label}: invalid v2 container header "
            f"(ver={ver:#x}, text={text_words}, data={data_words}, data_addr={data_addr:#x})"
        )
    need = 4 + text_words + data_words
    if len(words) != need:
        raise DecodeError(
            f"{label}: v2 container length mismatch (header expects {need} words, got {len(words)})"
        )
    return b"".join(w.to_bytes(4, "little") for w in words[4 : 4 + text_words])


def _extract_header_text(source, label):
    stripped = re.sub(r"/\*.*?\*/", " ", source, flags=re.S)
    stripped = re.sub(r"//[^\n]*", "", stripped)
    m = re.search(r"\buint32_t\s+[A-Za-z_]\w*\s*\[\s*\]\s*=\s*\{([^}]*)\}", stripped, re.S)
    if not m:
        raise DecodeError(f"{label}: no uint32_t firmware image array found")
    words = []
    for raw in m.group(1).split(","):
        tok = raw.strip()
        if not tok:
            continue
        try:
            value = int(tok, 0)
        except ValueError as exc:
            raise DecodeError(f"{label}: bad word {tok!r} in firmware array") from exc
        if not 0 <= value <= 0xFFFFFFFF:
            raise DecodeError(f"{label}: word {tok!r} outside 32-bit unsigned range")
        words.append(value)
    return _extract_container_text(words, label)


def load_text_bytes(path):
    """Load MiniM text bytes from a raw text file, v2 container, or C header."""
    path = Path(path)
    try:
        blob = path.read_bytes()
    except OSError as exc:
        raise DecodeError(f"{path}: {exc.strerror or exc}") from exc
    if path.suffix == ".h" or (b"uint32_t" in blob and b"{" in blob and b"}" in blob):
        try:
            source = blob.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise DecodeError(f"{path}: header is not valid UTF-8") from exc
        return _extract_header_text(source, path)
    if len(blob) >= 16:
        ver, text_words, data_words, data_addr = struct.unpack_from("<4I", blob, 0)
        if _v2_header_valid(ver, text_words, data_words, data_addr):
            need = 16 + 4 * (text_words + data_words)
            if len(blob) == need:
                return blob[16 : 16 + 4 * text_words]
            if ver == OURS_FW_VER:
                raise DecodeError(
                    f"{path}: v2 container length mismatch "
                    f"(header expects {need} B, got {len(blob)} B)"
                )
    if len(blob) % 2:
        raise DecodeError(f"{path}: odd length ({len(blob)} bytes; MiniM code is 16-bit units)")
    return blob


_SYM_LINE = re.compile(r"^([0-9a-fA-F]+)\s+(text|data)\s+(\S+)$")
_LIST_LINE = re.compile(r"^([0-9a-fA-F]+)\s+(?:[0-9a-fA-F]{4}(?:\s+[0-9a-fA-F]{4})?)\s+.*?; (.+)$")


def load_map(path):
    """Parse an Image.map_text() file into ({addr: [names]}, {addr: source_loc})."""
    path = Path(path)
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError) as exc:
        raise DecodeError(f"{path}: cannot read map file ({exc})") from exc
    symbols = {}
    locations = {}
    section = "symbols"
    for lineno, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            low = line.lower()
            if low.startswith("# listing"):
                section = "listing"
            elif low.startswith("# symbols"):
                section = "symbols"
            continue
        if section == "symbols":
            m = _SYM_LINE.match(line)
            if not m:
                raise DecodeError(f"{path}:{lineno}: malformed symbol entry {line!r}")
            addr, sec, name = int(m.group(1), 16), m.group(2), m.group(3)
            if sec == "text":
                symbols.setdefault(addr, []).append(name)
        else:
            m = _LIST_LINE.match(line)
            if not m:
                raise DecodeError(f"{path}:{lineno}: malformed listing entry {line!r}")
            locations[int(m.group(1), 16)] = m.group(2).strip()
    return symbols, locations


def _enclosing_function(symbols, address):
    best = None
    for addr in sorted(symbols):
        if addr > address:
            break
        for name in symbols[addr]:
            if LOCAL_MARK not in name:
                best = (addr, name)
    return best


def parse_around(spec):
    """Parse ADDR[:N] into (address, context_count)."""
    addr_s, sep, count_s = spec.partition(":")
    try:
        address = int(addr_s, 16)
    except ValueError as exc:
        raise DecodeError(f"--around: bad address {addr_s!r}") from exc
    if address < 0:
        raise DecodeError(f"--around: address must be non-negative ({addr_s!r})")
    if not sep:
        return address, 8
    try:
        count = int(count_s, 0)
    except ValueError as exc:
        raise DecodeError(f"--around: bad count {count_s!r}") from exc
    if count < 0:
        raise DecodeError(f"--around: count must be non-negative ({count_s!r})")
    return address, count


def format_listing(rows, symbols=None, locations=None, around=None):
    """Render decoded rows as a text listing (whole image or --around slice)."""
    symbols = symbols or {}
    locations = locations or {}
    around_idx = None
    lo, hi = 0, len(rows)
    if around is not None:
        target, count = around
        for i, (addr, _, units, _, _) in enumerate(rows):
            if addr <= target < addr + 4 * len(units):
                around_idx = i
                break
        if around_idx is None:
            raise DecodeError(f"--around: address {target:#010x} is outside decoded text")
        lo = max(0, around_idx - count)
        hi = min(len(rows), around_idx + count + 1)
    lines = []
    if around is not None and symbols and lo < hi:
        first_addr = rows[lo][0]
        has_top = any(LOCAL_MARK not in name for name in symbols.get(first_addr, ()))
        if not has_top:
            fn = _enclosing_function(symbols, first_addr)
            if fn is not None:
                lines.append(f"; in {fn[1]} ({fn[0]:#010x})")
    for i in range(lo, hi):
        addr, kind, units, form, fields = rows[i]
        for sym in symbols.get(addr, ()):
            if lines and LOCAL_MARK not in sym and not lines[-1].endswith(":"):
                lines.append("")
            lines.append(f"{sym}:")
        prefix = "" if around_idx is None else ("> " if i == around_idx else "  ")
        raw = " ".join(f"{u:04x}" for u in units)
        if form is not None:
            text = format_insn(form, fields, addr)
            notes = []
            tgt = branch_target(form, fields, addr)
            if tgt is not None and tgt in symbols:
                notes.append("-> " + ", ".join(symbols[tgt]))
            if addr in locations:
                notes.append(locations[addr])
            tail = f"  ; {'; '.join(notes)}" if notes else ""
            lines.append(f"{prefix}{addr:08x}  {raw:<9}  {text}{tail}")
        else:
            raw_hex = " ".join(f"{u:#06x}" for u in units)
            if kind is None:
                is_last = i == len(rows) - 1
                if is_last:
                    reason = "truncated ext" if (units[0] >> 12) >= 0xC else "truncated long"
                else:
                    reason = "invalid ext prefix"
            else:
                reason = f"unknown {kind}"
            lines.append(f"{prefix}{addr:08x}  {raw:<9}  ?? {raw_hex}  ; {reason}")
    return "\n".join(lines) + ("\n" if lines else "")


def format_stats(rows, label):
    """Render coverage statistics (known/unknown units and per-form counts)."""
    known_insns = 0
    known_units = 0
    unknown_units = 0
    by_form = collections.Counter()
    by_unknown = collections.Counter()
    for _, kind, units, form, _ in rows:
        if form is not None:
            known_insns += 1
            known_units += len(units)
            by_form[form.key] += 1
        else:
            unknown_units += len(units)
            by_unknown[kind or "unframed"] += len(units)
    total_units = known_units + unknown_units
    pct = 100.0 * known_units / total_units if total_units else 100.0
    unk_str = ", ".join(f"{k}={v}" for k, v in by_unknown.most_common()) or "none"
    lines = [
        f"{label}: insns={known_insns} units={total_units} known={known_units} "
        f"unknown={unknown_units} decoded={pct:.1f}%",
        f"  unknown: {unk_str}",
    ]
    if by_form:
        lines.append("  forms:")
        for key, count in sorted(by_form.items(), key=lambda kv: (-kv[1], kv[0])):
            lines.append(f"    {key:<12} {count}")
    return "\n".join(lines) + "\n"


def _int_arg(text):
    try:
        return int(text, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid integer: {text!r}") from exc


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "file",
        help="raw MiniM text image, v2 firmware container, or poulsback_msvdx_fw_image.h",
    )
    parser.add_argument(
        "--base",
        type=_int_arg,
        default=TEXT_BASE,
        help=f"execution address of the first unit (default {TEXT_BASE:#010x})",
    )
    parser.add_argument(
        "--map",
        dest="map_file",
        help="symbol map and listing from mtx_assemble.py --map / check-msvdx-fw.py --map",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--around",
        metavar="ADDR[:N]",
        help="show only N instructions before and after ADDR (default 8), marking ADDR",
    )
    mode.add_argument(
        "--stats",
        action="store_true",
        help="print coverage statistics (known/unknown units and per-form counts) only",
    )
    args = parser.parse_args(argv)
    try:
        text = load_text_bytes(args.file)
        symbols, locations = load_map(args.map_file) if args.map_file else ({}, {})
        around = parse_around(args.around) if args.around is not None else None
        rows = decode_tolerant(text, base=args.base)
        if args.stats:
            sys.stdout.write(format_stats(rows, args.file))
        else:
            sys.stdout.write(format_listing(rows, symbols, locations, around))
    except DecodeError as exc:
        print(f"mtx_decode: {exc}", file=sys.stderr)
        return 2
    unknown_units = sum(len(units) for _, _, units, form, _ in rows if form is None)
    return 1 if unknown_units else 0


if __name__ == "__main__":
    if hasattr(signal, "SIGPIPE"):
        signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    sys.exit(main())
