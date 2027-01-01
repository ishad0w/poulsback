#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Assemble the microkernel instruction subset for one of the cores in sgx_isa.py.

The input is mnemonic text in the companion decoder's vocabulary. Branches
also accept local labels. No directive injects instruction words.
"""

import argparse
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sgx_isa
import usse_decode as isa


class AssemblyError(ValueError):
    """Invalid syntax or an instruction outside the supported subset."""


def index(items, item, field):
    try:
        return items.index(item)
    except ValueError:
        raise AssemblyError(f"invalid {field}: {item}") from None


def number(text, prefix=""):
    if not text.startswith(prefix) or not re.fullmatch(
        r"[+-]?(?:0x[0-9a-f]+|[0-9]+)", text[len(prefix) :]
    ):
        raise AssemblyError(f"expected {prefix or 'an integer, got '}{text}")
    value = text[len(prefix) :]
    return int(value, 16 if "x" in value else 10)


def fit(value, bits, field, signed=False):
    limit = 1 << (bits - signed)
    if not (-limit if signed else 0) <= value < limit:
        raise AssemblyError(
            f"{field} {value} is outside its {'signed ' if signed else ''}{bits}-bit field"
        )
    return value & ((1 << bits) - 1)


def match(pattern, text, field):
    result = re.fullmatch(pattern, text)
    if result is None:
        raise AssemblyError(f"invalid {field}: {text}")
    return result


def split_operands(text):
    """Split on commas outside brackets and parentheses."""
    if not text.strip():
        return ()
    args, delimiters, start = [], [], 0
    for at, ch in enumerate(text):
        if ch in "[(":
            delimiters.append("]" if ch == "[" else ")")
        elif ch in "])":
            if not delimiters or delimiters.pop() != ch:
                raise AssemblyError("unbalanced operand")
        elif ch == "," and not delimiters:
            args.append(text[start:at].strip())
            start = at + 1
    args.append(text[start:].strip())
    if delimiters or not all(args):
        raise AssemblyError("missing or unbalanced operand")
    return tuple(args)


@dataclass(frozen=True)
class Instruction:
    predicate: str
    op: str
    modifiers: tuple
    args: tuple


def parse(line):
    # The listing's branch annotation is a comment, as are user notes.
    head = line.split(";", 1)[0].strip().split(maxsplit=1)
    if not head:
        raise AssemblyError("missing instruction")
    mnemonic, tail = head[0], head[1] if len(head) == 2 else ""
    predicate = ""
    if mnemonic + " " in isa.EPRED:
        predicate = mnemonic
        head = tail.split(maxsplit=1)
        if not head:
            raise AssemblyError("missing mnemonic after predicate")
        mnemonic, tail = head[0], head[1] if len(head) == 2 else ""
    op, *mods = mnemonic.split(".")
    if len(set(mods)) != len(mods):
        raise AssemblyError("duplicate modifier")
    return Instruction(predicate, op, tuple(mods), split_operands(tail))


class Encoding:
    """An instruction being built from bounded fields and consumed modifiers."""

    def __init__(self, core, ins):
        self.core = core
        self.ins = ins
        self.mods = set(ins.modifiers)
        self.words = [0, 0]
        self.predicate_used = False

    def field(self, word, offset, width, value, name, signed=False):
        self.words[word] |= fit(value, width, name, signed) << offset

    def lo(self, offset, width, value, name, signed=False):
        self.field(0, offset, width, value, name, signed)

    def hi(self, offset, width, value, name):
        self.field(1, offset, width, value, name)

    def opcode(self, major, category=None, minor=None, minor_bit=24):
        self.hi(27, 5, major, "opcode")
        if category is not None:
            self.hi(20, 2, category, "category")
        if minor is not None:
            self.hi(minor_bit, 3, minor, "minor opcode")

    def pred(self, short=False, offset=None):
        options = isa.SPRED if short else isa.EPRED
        name = self.ins.predicate
        value = index(options, name + " " if name else "", "predicate")
        self.hi(
            offset if offset is not None else (25 if short else 24),
            2 if short else 3,
            value,
            "predicate",
        )
        self.predicate_used = True

    def args(self, *counts):
        if len(self.ins.args) not in counts:
            raise AssemblyError(f"{self.ins.op} expects {' or '.join(map(str, counts))} operands")
        return self.ins.args

    def flag(self, name):
        if name in self.mods:
            self.mods.remove(name)
            return 1
        return 0

    def flags(self, **positions):
        for name, pos in positions.items():
            self.hi(pos, 1, self.flag(name), name)

    def nosched(self, pos):
        """NOSCHED where only some cores have it."""
        if self.core.nosched_all:
            self.flags(nosched=pos)

    def choice(self, options, default=None):
        present = self.mods.intersection(options)
        if len(present) > 1:
            raise AssemblyError(f"conflicting modifiers: {', '.join(sorted(present))}")
        if present:
            chosen = present.pop()
            self.mods.remove(chosen)
            return chosen
        if default is None:
            raise AssemblyError(f"expected one of {', '.join(options)}")
        return default

    def counted(self, prefix, base, low, high, default=None):
        found = [mod for mod in self.mods if mod.startswith(prefix)]
        if not found:
            return default
        if len(found) > 1:
            raise AssemblyError(f"multiple {prefix} modifiers")
        mod = found[0]
        try:
            value = int(mod[len(prefix) :], base)
        except ValueError:
            raise AssemblyError(f"invalid modifier: {mod}") from None
        if not low <= value <= high:
            raise AssemblyError(f"{mod} is outside {low}..{high}")
        self.mods.remove(mod)
        return value

    def repeat_or_mask(self):
        count = self.counted("rpt", 10, 1, 16)
        mask = self.counted("wm", 16, 0, 15)
        if count is not None and mask is not None:
            raise AssemblyError("repeat and write mask are mutually exclusive")
        self.hi(21, 1, mask is None, "repeat select")
        self.hi(12, 4, (count or 1) - 1 if mask is None else mask, "repeat or write mask")

    def repeat(self):
        self.hi(12, 3, self.counted("rpt", 10, 1, 8, 1) - 1, "repeat")

    def reg(self, text, slot, extension=None, signed=False):
        kind, n = register(text, signed)
        if kind == "r" and n >= 124:
            raise AssemblyError(f"{text} is reserved for internal register aliases in {slot}")
        if kind == "sp" and n & 64:
            global_index = n & 63
            # Special-register bank bit-layout rule.
            if global_index >= 46:
                raise AssemblyError(f"{text} is outside the global register bank")
            if 27 <= global_index <= 33 and slot not in ("d", "s2"):
                raise AssemblyError(f"{text} needs the src2 operand when read")
            if global_index in (19, 34, 38) and self.ins.op not in BITWISE:
                raise AssemblyError(f"{text} is available to bitwise instructions only")
        if slot == "d":
            banks, ext, w, pos, bits, regpos = isa.DST_STD, isa.DST_EXT, 1, 0, 2, 21
        elif slot == "s0":
            banks, ext, w, pos, bits, regpos = isa.S0_STD, isa.S0_EXT, 1, 2, 1, 14
        else:
            first = slot == "s1"
            banks, ext, w, pos, bits, regpos = (
                isa.SRC_STD,
                isa.SRC_EXT,
                0,
                30 if first else 28,
                2,
                7 if first else 0,
            )
        extended = kind not in banks
        if extended and extension is None:
            raise AssemblyError(f"{text} is unavailable in {slot}")
        self.field(
            w,
            pos,
            bits,
            index(ext if extended else banks, kind, f"{slot} register bank"),
            f"{slot} bank",
        )
        self.lo(regpos, 7, n, f"{slot} number")
        if extended:
            self.hi(extension, 1, 1, f"{slot} extension")

    def dest(self, text, *, writable=True):
        if writable and re.fullmatch(r"c[0-9]+", text):
            raise AssemblyError(f"{text} is a read-only constant register")
        self.reg(text, "d", 19)

    def src1(self, text, signed=False):
        self.reg(text, "s1", 17, signed)

    def src2(self, text, signed=False):
        self.reg(text, "s2", 16, signed)

    def memory_dest(self, text):
        kind, n = register(text)
        self.hi(7, 1, index(("r", "pa"), kind, "load destination bank"), "load destination bank")
        self.lo(21, 7, n, "load destination number")

    def result(self):
        if self.ins.predicate and not self.predicate_used:
            raise AssemblyError(f"{self.ins.op} does not take a predicate")
        if self.mods:
            raise AssemblyError(
                f"unsupported {self.ins.op} modifier: {', '.join(sorted(self.mods))}"
            )
        return tuple(self.words)


def register(text, signed=False):
    if text.startswith("#"):
        return "imm", fit(number(text, "#"), 7, "source immediate", signed)
    if text in ("idxl", "idxh", "idxlh"):
        return "idx", ("idxl", "idxh", "idxlh").index(text) + 1
    indirect = re.fullmatch(r"(r|o|pa|sa)\[idx(l|h)\+([0-9]+)\]", text)
    if indirect:
        bank, which, offset = indirect.groups()
        return "ix", isa.IX_BANK.index(bank) << 5 | (which == "h") << 4 | fit(
            int(offset), 4, "index offset"
        )
    bank, n = match(r"(pa|sa|r|o|i|c|g)([0-9]+)", text, "register").groups()
    n = int(n)
    if bank in ("c", "g"):
        return "sp", fit(n, 6, "special register") | (bank == "g") << 6
    if bank == "i":
        return "i", fit(n, 2, "internal register")
    return bank, fit(n, 7, "register")


def drc(text, bits=2):
    value = int(match(r"drc([01])", text, "dependency counter")[1])
    return fit(value, bits, "dependency counter")


def encode_flow(e, pc, labels):
    op = e.ins.op
    bits = e.core.pc_bits
    which = ("ba", "br", "lapc", "setl", "savl", "nop").index(op)
    e.opcode(31, 0, which, 6)
    if op == "nop":
        e.args(0)
        e.flags(syncs=23, end=18, nosched=11)
        e.lo(0, 1, e.flag("togglefiles"), "togglefiles")
        return
    e.pred()
    e.nosched(11)
    if op in ("ba", "br"):
        (arg,) = e.args(1)
        e.flags(syncend=23, link=9)
        destination = labels.get(arg)
        if destination is None:
            destination = number(arg, "#" if op == "ba" else "")
        elif op == "br":
            destination -= pc
            half = 1 << (bits - 1)
            destination = (destination + half) % (2 * half) - half
        if (
            e.core.syncend_even
            and "syncend" in e.ins.modifiers
            and (destination + (pc if op == "br" else 0)) % 2
        ):
            raise AssemblyError("syncend branch requires an even destination instruction")
        e.lo(0, bits, destination, "branch target", signed=op == "br")
    elif op == "lapc":
        e.args(0)
        e.flags(syncend=23)
    elif op == "setl":
        e.src1(e.args(1)[0])
    else:
        e.dest(e.args(1)[0])


def encode_phase(e):
    if not e.core.phases:
        raise AssemblyError(f"{e.core.name} has no phases")
    e.opcode(31, 0, 2)
    e.hi(22, 1, 1, "phase group")
    e.hi(18, 1, 1, "immediate form")
    e.flags(end=19, serial=13)
    e.hi(8, 3, e.counted("wait", 10, 1, 7, 0), "phase wait")
    e.hi(11, 2, e.counted("rate", 10, 1, 2, 0), "phase rate")
    target, temporaries = (number(arg, "#") for arg in e.args(2))
    e.lo(0, e.core.pc_bits, target, "next phase")
    quads, rest = divmod(temporaries, 4)
    if rest:
        raise AssemblyError("a phase's temporaries must be a multiple of four")
    e.hi(0, 8, quads, "phase temporaries")


def encode_move(e):
    if e.ins.op == "limm":
        dst, src = e.args(2)
        n = number(src, "#")
        if n < 0:
            n = fit(n, 32, "LIMM immediate", signed=True)
        n = fit(n, 32, "LIMM immediate")
        e.opcode(31, 2, 4)
        e.pred(offset=9)
        e.flags(skipinv=23, nosched=22, end=18)
        e.dest(dst)
        e.lo(0, 21, n & 0x1FFFFF, "low immediate")
        e.hi(4, 5, (n >> 21) & 31, "middle immediate")
        e.hi(12, 6, n >> 26, "high immediate")
        return
    e.opcode(5)
    e.pred()
    e.flags(skipinv=23, syncs=20, end=18, nosched=11)
    e.repeat_or_mask()
    dst, src = e.args(2)
    e.dest(dst)
    e.src1(src)
    e.src2("#0")


BITWISE = {name: fields for fields, name in isa.BITWISE.items()}
TEST_OPS = set(BITWISE) | {"isub16", "isubu16", "iaddu32"}
TEST_ALU = {
    name: (unit, code)
    for unit, ops in isa.TEST_ALU.items()
    for code, name in ops.items()
    if name in TEST_OPS
}
TEST_COND = {name: fields for fields, name in isa.TEST_COND.items() if name != "t"}
TEST_COND.update(t=(0, 0, 1), neg=(1, 0, 1), pos=(2, 0, 1), zero=(0, 1, 1), nz=(0, 2, 1))


def encode_bitwise(e):
    dst, lhs, rhs = e.args(3)
    major, minor = BITWISE[e.ins.op]
    e.opcode(major)
    e.hi(3, 1, minor, "bitwise subop")
    e.pred()
    e.flags(skipinv=23, syncs=20, end=18, partial=2)
    e.nosched(22)
    e.repeat_or_mask()
    e.dest(dst)
    e.src1(lhs)
    if rhs.startswith("~"):
        rhs = rhs[1:]
        e.hi(11, 1, 1, "invert source")
    if not rhs.startswith("#"):
        e.src2(rhs)
        return
    value = number(rhs, "#")
    if value < 0:
        value = fit(value, 32, "bitwise immediate", signed=True)
    value = fit(value, 32, "bitwise immediate")
    if "partial" in e.ins.modifiers and value > 0xFFFF:
        raise AssemblyError("partial bitwise immediate must fit in 16 bits")
    for rotation in range(32):
        compact = ((value >> rotation) | (value << (32 - rotation))) & 0xFFFFFFFF
        if compact <= 0xFFFF:
            break
    else:
        raise AssemblyError(f"{rhs} cannot be represented as a rotated unsigned 16-bit immediate")
    e.src2(f"#{compact & 127}")
    e.lo(14, 7, (compact >> 7) & 127, "middle immediate")
    e.hi(4, 2, compact >> 14, "high immediate")
    e.hi(6, 5, rotation, "immediate rotation")


def encode_test(e):
    args = e.args(3, 4)
    unit, subop = TEST_ALU[e.ins.op]
    conditions = {"t" + name: fields for name, fields in TEST_COND.items()}
    sign, zero, combine = conditions[e.choice(tuple(conditions))]
    e.opcode(9)
    e.pred()
    e.flags(skipinv=23, syncs=20, once=21)
    e.nosched(22)
    if unit == 3:
        e.flags(partial=18)
    elif e.core.nosched_all and e.ins.op.endswith("16"):
        e.flags(sat=18)
    e.hi(10, 2, sign, "sign test")
    e.hi(8, 2, zero, "zero test")
    e.hi(7, 1, combine, "sign/zero combination")
    e.hi(12, 4, e.counted("pm", 16, 0, 15, 1), "predicate mask")
    chan = e.choice(tuple(s[1:] for s in isa.CHANCC), default="")
    e.hi(4, 3, isa.CHANCC.index("." + chan if chan else ""), "channel condition")
    e.lo(18, 2, unit, "TEST ALU")
    e.lo(14, 4, subop, "TEST ALU subop")
    dst, pd, lhs, rhs = args if len(args) == 4 else ("nowb:c0", *args)
    if dst.startswith("nowb:"):
        e.dest(dst[5:], writable=False)
    else:
        e.dest(dst)
        e.lo(20, 1, 1, "writeback")
    e.hi(2, 2, int(match(r"p([0-3])", pd, "predicate destination")[1]), "predicate destination")
    e.src1(lhs)
    e.src2(rhs)


def half(text):
    operand, qualifier = match(r"(.+)\.(lo|hi)", text, "halfword operand").groups()
    return operand, qualifier == "hi"


def encode_multiply(e):
    e.pred(short=True)
    e.flags(skipinv=23, end=18, nosched=22)
    e.repeat()
    if e.ins.op == "imae":
        dst, src0, src1, src2, fmt, *carry = e.args(5, 6)
        e.opcode(21)
        e.flags(sat=10)
        signed = e.choice(("u", "s")) == "s"
        e.hi(11, 1, signed, "signed multiply")
        e.hi(3, 3, e.counted("rsh", 10, 0, 7, 0), "result shift")
        e.hi(6, 2, index(isa.IMAE_S2[:3], fmt, "source 2 format"), "source 2 format")
        src0, high0 = half(src0)
        src1, high1 = half(src1)
        e.hi(24, 1, high0, "source 0 half")
        e.hi(21, 1, high1, "source 1 half")
        if fmt != "u32":
            src2, high2 = half(src2)
            e.hi(20, 1, high2, "source 2 half")
        if carry:
            cin, cout, internal = match(
                r"(cin\+)?(cout)?:i([01])", carry[0], "carry operand"
            ).groups()
            if not (cin or cout):
                raise AssemblyError("carry operand requires cin or cout")
            e.hi(8, 1, bool(cout), "carry out")
            e.hi(9, 1, bool(cin), "carry in")
            e.hi(15, 1, int(internal), "carry register")
        e.src1(src1, signed)
        e.src2(src2, fmt != "z16")
    else:
        dst, src0, src1, src2, fmt1, fmt2 = e.args(6)
        e.opcode(20)
        modes = ("u", "usat", "s", "ssat")
        e.hi(10, 2, modes.index(e.choice(modes)), "IMA16 mode")
        e.hi(3, 2, e.counted("rsh", 10, 0, 3, 0), "result shift")
        if dst.endswith(".abs"):
            dst = dst[:-4]
            e.hi(24, 1, 1, "absolute result")
        if src2.startswith("-"):
            src2 = src2[1:]
            e.hi(21, 1, 1, "negate source 2")
        for fmt, bit, hi_bit, src in ((fmt1, 6, 20, src1), (fmt2, 8, 5, src2)):
            n = index(isa.IMA16_FORM, fmt, "IMA16 source format")
            e.hi(bit, 2, n, "IMA16 source format")
            if n:
                src, high = half(src)
                e.hi(hi_bit, 1, high, "byte half")
            if bit == 6:
                e.src1(src)
            else:
                e.src2(src)
    e.dest(dst)
    e.reg(src0, "s0")


LDST = re.compile(r"(ld|st)([alt])([dwb])")


def encode_memory(e):
    operation, mode, size = LDST.fullmatch(e.ins.op).groups()
    load = operation == "ld"
    if {"bpcache", "fcfill"} <= e.mods:
        raise AssemblyError("cache bypass and forced line fill cannot be combined")
    e.opcode(29 if load else 30)
    e.pred()
    e.flags(skipinv=23, syncs=20, incsgn=3, bpcache=e.core.bypass_bit, fcfill=e.core.fill_bit)
    e.hi(10, 2, isa.LDST_AM.index(mode), "address mode")
    e.hi(4, 2, isa.LDST_SIZE.index(size), "access size")
    increment = e.choice(("preinc", "postinc"), default="")
    e.hi(8, 2, ("", "preinc", "postinc").index(increment), "increment mode")
    repeat = e.counted("rpt", 10, 1, 16)
    fetch = e.counted("fetch", 10, 1, 16)
    if repeat is not None and fetch is not None:
        raise AssemblyError("repeat and fetch are mutually exclusive")
    e.hi(21, 1, fetch is None, "MOE expansion")
    e.hi(12, 4, (repeat or fetch or 1) - 1, "fetch/repeat count")
    if load:
        dest, address, *middle, dependency = e.args(3, 4)
        e.memory_dest(dest)
        e.hi(0, 1, drc(dependency, 1), "dependency counter")
        src = "#0"
        if middle:
            src = match(r"range=(.+)", middle[0], "range operand")[1]
            e.hi(6, 1, 1, "range enable")
    else:
        address, src = e.args(2)
        e.flags(range=6)
        if e.core.nosched_all:
            e.flags(nosched=22, noread=0)
    inside = match(r"\[(.+)\]", address, "memory address")[1]
    parts = split_operands(inside)
    if len(parts) != 2:
        raise AssemblyError("memory address requires a base and an offset")
    base, offset = parts
    if mode == "t" and (increment or offset.startswith("#")):
        raise AssemblyError("tiled addressing requires a register offset and no increment")
    if mode == "l" and e.core.local_increment and not increment and offset.startswith("#"):
        raise AssemblyError(f"{e.core.name} local immediate offset requires an increment")
    e.reg(base, "s0", 18)
    e.src1(offset)
    e.src2(src)


def encode_mmio(e):
    store = e.ins.op == "str"
    e.opcode(31, 2, 6)
    e.hi(19, 1, store, "register store")
    e.flags(skipinv=23)
    e.nosched(11)
    if store:
        addr, src = e.args(2)
        e.src1(src)
    else:
        dst, addr, dependency = e.args(3)
        e.memory_dest(dst)
        e.hi(0, 2, drc(dependency), "dependency counter")
    if addr.startswith("#"):
        addr, byte = match(
            r"(#[0-9]+|#0x[0-9a-f]+)(?:\[(0x[0-9a-f]+)\])?", addr, "register index"
        ).groups()
        n = fit(number(addr, "#"), 14, "register dword index")
        if byte and number(byte) != n * 4:
            raise AssemblyError("byte annotation does not match the register index")
        e.src2(f"#{n & 127}")
        e.lo(14, 7, n >> 7, "high register index")
    else:
        e.src2(addr)


def partition_step(e, text, prefix):
    step = number(text, prefix)
    if not 0 <= step <= e.core.partition_step:
        raise AssemblyError(f"partition step {step} is outside 0..{e.core.partition_step}")
    return step


def encode_emit(e):
    e.opcode(31, 2, 3)
    e.flags(end=18, tasks=13, taske=12)
    e.hi(14, 2, 2, "emit target PDS")
    e.lo(21, 1, e.flag("freep"), "free partitions")
    step, src0, src1, src2, sideband = e.args(5)
    e.nosched(11)
    partitions = partition_step(e, step, "incp=")
    e.hi(0, 2, partitions & 3, "partition increment")
    e.hi(9, 1, partitions >> 2, "partition increment")
    sb = fit(number(sideband, "sb="), 14, "PDS sideband")
    e.lo(22, 6, sb & 63, "sideband low")
    e.hi(3, 6, (sb >> 6) & 63, "sideband middle")
    e.hi(22, 2, sb >> 12, "sideband high")
    e.reg(src0, "s0", 19)
    e.src1(src1)
    e.src2(src2)


def encode_control(e):
    op = e.ins.op
    subop = {"idf": 0, "wdf": 1, "lock": 5, "release": 5, "wop": 7}[op]
    e.opcode(31, 2, subop)
    e.nosched(11)
    if op == "idf":
        dep, path = e.args(2)
        if path == "pixelbe" and dep != "drc0":
            raise AssemblyError("pixel backend fence uses drc0")
        e.hi(0, 2, drc(dep), "dependency counter")
        e.hi(14, 2, index(("st", "pixelbe"), path, "fence path"), "fence path")
    elif op == "wdf":
        e.hi(0, 2, drc(e.args(1)[0]), "dependency counter")
    elif op == "wop":
        e.lo(0, 3, partition_step(e, e.args(1)[0], "#"), "output partition")
    else:
        if e.core.mutexes > 1:
            mutex = number(e.args(1)[0], "#")
            if mutex >= e.core.mutexes:
                raise AssemblyError(f"{e.core.name} has {e.core.mutexes} mutexes")
            e.lo(4, 4, mutex, "mutex")
        else:
            e.args(0)
        e.lo(0, 1, op == "release", "release mutex")


def encode_smlsi(e):
    e.opcode(31, 1, 2)
    e.nosched(18)
    parts = e.args(4)
    last, t, p, s = match(
        r"(.+?)\s+lim\(t=([0-9]+),p=([0-9]+),s=([0-9]+)\)", parts[-1], "MOE limits"
    ).groups()
    for pos, n in zip((12, 8, 4), (t, p, s)):
        quads, rem = divmod(int(n), 4)
        if rem:
            raise AssemblyError("MOE limits must be multiples of four")
        e.hi(pos, 4, quads, "MOE limit")
    for slot, name, arg in zip(range(3, -1, -1), ("d", "s0", "s1", "s2"), (*parts[:3], last)):
        v = match(rf"{name}=(.+)", arg, "MOE increment")[1]
        swizzle = re.fullmatch(r"swz\(([0-3]),([0-3]),([0-3]),([0-3])\)", v)
        if swizzle:
            e.hi(slot, 1, 1, "MOE swizzle selector")
            e.lo(
                slot * 8,
                8,
                sum(int(n) << (2 * i) for i, n in enumerate(swizzle.groups())),
                "MOE swizzle",
            )
        else:
            e.lo(slot * 8, 8, number(v), "MOE increment", signed=True)


def encode_padding(e):
    if e.core.float_steps:
        raise AssemblyError(f"{e.core.name} has no write mask on fmad")
    if e.ins.predicate or e.args(4) != ("r0",) * 4 or e.mods != {"wm0"}:
        raise AssemblyError("only fmad.wm0 r0, r0, r0, r0 is supported as MK padding")
    e.flag("wm0")


def encode(core, ins, pc=0, labels=None):
    """Encode one parsed instruction into its two little-endian u32 words."""
    fit(pc, core.pc_bits, "instruction index")
    e = Encoding(core, ins)
    op = ins.op
    if op in ("ba", "br", "lapc", "setl", "savl", "nop"):
        encode_flow(e, pc, labels or {})
    elif op == "phas":
        encode_phase(e)
    elif op in ("limm", "mov"):
        encode_move(e)
    elif op in TEST_ALU and any(mod.startswith("t") for mod in ins.modifiers):
        encode_test(e)
    elif op in BITWISE:
        encode_bitwise(e)
    elif op in ("imae", "ima16"):
        encode_multiply(e)
    elif LDST.fullmatch(op):
        encode_memory(e)
    elif op in ("ldr", "str"):
        encode_mmio(e)
    elif op == "emitpds":
        encode_emit(e)
    elif op in ("idf", "wdf", "lock", "release", "wop"):
        encode_control(e)
    elif op == "smlsi":
        encode_smlsi(e)
    elif op == "fmad":
        encode_padding(e)
    else:
        raise AssemblyError(f"unsupported microkernel mnemonic: {op}")
    return e.result()


def assemble(core, source, base=0):
    """Assemble a program from mnemonic text, with branches in instruction units."""
    fit(base, core.pc_bits, "program base")
    labels, lines = {}, []
    for lineno, original in enumerate(source.splitlines(), 1):
        line = original.split(";", 1)[0].strip()
        label = re.match(r"([A-Za-z_][A-Za-z0-9_]*):\s*", line)
        if label:
            name = label[1]
            if name in labels:
                raise AssemblyError(f"line {lineno}: duplicate label {name}")
            labels[name] = base + len(lines)
            line = line[label.end() :]
        if line:
            lines.append((lineno, line))
    if base + len(lines) > 1 << core.pc_bits:
        raise AssemblyError(f"program crosses the {1 << core.pc_bits}-instruction window")
    result = bytearray()
    for pc, (lineno, line) in enumerate(lines, base):
        try:
            result.extend(struct.pack("<II", *encode(core, parse(line), pc, labels)))
        except AssemblyError as error:
            raise AssemblyError(f"line {lineno}: {error}") from None
    return bytes(result)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sgx_isa.add_core_argument(parser)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--base", type=lambda value: int(value, 0), default=0)
    args = parser.parse_args(argv)
    try:
        args.output.write_bytes(
            assemble(sgx_isa.CORES[args.core], args.source.read_text(), args.base)
        )
    except (AssemblyError, OSError) as error:
        parser.exit(1, f"{args.source}: {error}\n")


if __name__ == "__main__":
    main()
