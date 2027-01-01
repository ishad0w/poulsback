#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Assemble PDS programs with explicit data-store slots for one of the cores in sgx_isa.py."""

import argparse
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pds_decode as isa
import sgx_isa
from usse_assemble import AssemblyError, fit, index, match, number, split_operands


@dataclass(frozen=True)
class Instruction:
    condition: str
    op: str
    args: tuple


def parse(line):
    stripped = line.split(";", 1)[0].strip()
    tokens = stripped.split(maxsplit=1)
    if not tokens:
        raise AssemblyError("missing PDS instruction")
    op = tokens[0]
    remainder = tokens[1] if len(tokens) > 1 else ""
    condition = ""
    if op + " " in isa.CC:
        condition = op
        fields = remainder.split(maxsplit=1)
        if not fields:
            raise AssemblyError("missing PDS mnemonic after condition")
        op, remainder = fields[0], fields[1] if len(fields) > 1 else ""
    return Instruction(condition, op, split_operands(remainder))


def ds(text, bits=6):
    bank, num = match(r"ds([01])\[([0-9]+)\]", text, "PDS data-store operand").groups()
    return int(bank), fit(int(num), bits, "PDS data-store slot")


def writable_slot(text):
    bank, slot = ds(text)
    if slot < isa.TEMPSTART:
        raise AssemblyError(f"PDS destination {text} is before the writable temporary region")
    return bank, slot


def field(value, offset, width, name):
    return fit(value, width, name) << offset


def arity(ins, n):
    if len(ins.args) != n:
        raise AssemblyError(f"{ins.op} expects {n} operands")
    return ins.args


def movs(ins):
    dest, *lanes = arity(ins, 5)
    if dest in ("mr", "slc") or (ins.op == "movsa" and dest != "doutd"):
        raise AssemblyError(f"{ins.op} to {dest} is outside the PDS MK subset")
    output = index(tuple(isa.MOVS_DEST.values()), dest, "PDS MOVS destination")
    choices = [None, None]
    word = output
    for shift, name in zip((11, 9, 7, 5), lanes):
        reg = re.fullmatch(r"(ir[01]|tim)(\.h)?", name)
        if reg:
            bank, src, lane = 0, (True, isa.REG.index(reg[1])), int(bool(reg[2]))
        else:
            bank, slot = ds(name)
            src, lane = (False, slot // 2), slot % 2
        if choices[bank] is not None and choices[bank] != src:
            raise AssemblyError(f"{ins.op} reads at most one pair from each source")
        choices[bank] = src
        word |= (bank * 2 + lane) << shift
    special, src0 = choices[0] or (False, 0)
    _, src1 = choices[1] or (False, 0)
    return word | int(special) << 23 | src0 << 18 | src1 << 13


MOVE_REGISTERS = {name: 2 * i for i, name in enumerate(("ir0", "ir1", "pc", "tim"))}


def move(ins):
    if ins.op in ("movs", "movsa"):
        return movs(ins)
    dest, src = arity(ins, 2)
    dest_bank, dst = writable_slot(dest)
    if src in MOVE_REGISTERS:
        source_bank, num = 2, MOVE_REGISTERS[src]
    else:
        source_bank, num = ds(src)
    return source_bank << 15 | dest_bank << 7 | num << 9 | dst << 1


def source0(text, offset=17, half=False):
    source = text
    hi = False
    if half:
        source, suffix = match(r"(.+)\.(l|h)", text, "PDS multiply lane").groups()
        hi = suffix == "h"
    if source in isa.REG:
        selector, num = 1, isa.REG.index(source)
    else:
        selector, num = ds(source)
        if selector:
            raise AssemblyError(f"expected PDS source from DS0 or an input register, got {text}")
    if half:
        num = num * 2 + hi
    return selector << 23 | num << offset


def source1(text, offset=10, half=False, bits=6):
    source = text
    hi = False
    if half:
        source, suffix = match(r"(.+)\.(l|h)", text, "PDS multiply lane").groups()
        hi = suffix == "h"
    bank, num = ds(source, bits=bits)
    if bank != 1:
        raise AssemblyError(f"expected PDS source from DS1, got {text}")
    if half:
        num = num * 2 + hi
    return num << offset


def select_source(text, bank1_bits=6):
    if text.startswith("ds1["):
        return 1 << 8 | source1(text, bits=bank1_bits)
    return source0(text)


def arith_logic(ins):
    op = ins.op
    if op == "mul":
        dest, a, b = arity(ins, 3)
        src = source0(a, 16, half=True) | source1(b, 9, half=True)
    elif op in ("abs", "not"):
        dest, source = arity(ins, 2)
        src = select_source(source, bank1_bits=5 if op == "abs" else 6)
    elif op in ("shl", "shr"):
        dest, source, shift = arity(ins, 3)
        if source in isa.REG:
            source_bank, reg = 2, isa.REG.index(source)
        else:
            source_bank, reg = ds(source)
        src = source_bank << 22 | reg << 16 | fit(number(shift, "#"), 6, "PDS shift") << 8
    else:
        dest, a, b = arity(ins, 3)
        src = source0(a) | source1(b)
    bank, slot = writable_slot(dest)
    return src | bank << 6 | slot


def flow(ins, labels):
    if ins.op in ("tstz", "tstn"):
        dest, src = arity(ins, 2)
        pred = int(match(r"p([0-2])", dest, "PDS predicate destination")[1])
        return pred | select_source(src)
    if ins.op in ("bra", "call"):
        (target,) = arity(ins, 1)
        address = labels[target] if target in labels else number(target)
        return field(address, 0, 19, "PDS branch target")
    arity(ins, 0)
    return int(ins.op == "alum.s")


MOVE = {name: subop for subop, name in isa.MOV_TYPE.items() if name in ("movs", "movsa", "mov32")}
ARITH = {name: subop for subop, name in isa.ARITH_TYPE.items()}
FLOW = {name: subop for subop, name in enumerate(isa.FLOW_TYPE) if name != "alum"}
FLOW.update({"alum.u": 7, "alum.s": 7})
LOGIC = {name: subop for subop, name in enumerate(isa.LOGIC_TYPE)}


def encode(ins, labels=None):
    op = ins.op
    condition = index(isa.CC, ins.condition + " " if ins.condition else "", "PDS condition")
    if op in MOVE:
        group, subop, payload = 0, MOVE[op], move(ins)
    elif op in ARITH:
        group, subop, payload = 1, ARITH[op], arith_logic(ins)
    elif op in FLOW:
        group, subop, payload = 2, FLOW[op], flow(ins, labels or {})
    elif op in LOGIC:
        group, subop, payload = 3, LOGIC[op], arith_logic(ins)
    else:
        raise AssemblyError(f"unsupported PDS mnemonic: {op}")
    return group << 30 | subop << 27 | condition << 24 | payload


def assemble(core, source):
    """Return (data words, instruction words) without any host patching."""
    values, labels, lines = {}, {}, []
    size = None
    for lineno, original in enumerate(source.splitlines(), 1):
        line = original.split(";", 1)[0].strip()
        if not line:
            continue
        try:
            if line.startswith(".datawords "):
                if size is not None:
                    raise AssemblyError("duplicate .datawords")
                size = number(line.split()[1])
                if len(line.split()) != 2 or size < 0 or size > 2 * isa.TEMPSTART or size % 4:
                    raise AssemblyError(".datawords must be a multiple of four from 0 through 96")
                continue
            if line.startswith(".data "):
                lhs, rhs = match(r"\.data\s+([^=]+)=(.+)", line, "PDS data initializer").groups()
                bank, num = ds(lhs.strip())
                if num >= isa.TEMPSTART:
                    raise AssemblyError("PDS data initializer targets a temporary")
                slot = isa.slot_index(core, bank, num)
                if slot in values:
                    raise AssemblyError(f"duplicate PDS data slot: {lhs.strip()}")
                values[slot] = fit(number(rhs.strip()), 32, "PDS initial value")
                continue
            label = re.match(r"([A-Za-z_][A-Za-z0-9_]*):\s*", line)
            if label:
                if label[1] in labels:
                    raise AssemblyError(f"duplicate label {label[1]}")
                labels[label[1]] = len(lines)
                line = line[label.end() :]
            if line:
                lines.append((lineno, parse(line)))
        except AssemblyError as error:
            raise AssemblyError(f"line {lineno}: {error}") from None
    used = max(values, default=-1) + 1
    if size is None:
        size = (used + 3) & ~3
    if size < used:
        raise AssemblyError("PDS data segment does not cover every initializer")
    data = tuple(values.get(slot, 0) for slot in range(size))
    code = []
    for lineno, ins in lines:
        try:
            if core.pds_forms is not None and not {ins.condition, ins.op} <= core.pds_forms:
                raise AssemblyError(f"not known on {core.name}: {ins.condition} {ins.op}".rstrip())
            code.append(encode(ins, labels))
        except AssemblyError as error:
            raise AssemblyError(f"line {lineno}: {error}") from None
    return data, tuple(code)


def binary(data, code):
    return struct.pack(f"<{len(data) + len(code)}I", *data, *code)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sgx_isa.add_core_argument(parser)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args(argv)
    try:
        args.output.write_bytes(
            binary(*assemble(sgx_isa.CORES[args.core], args.source.read_text()))
        )
    except (AssemblyError, OSError) as error:
        parser.exit(1, f"{args.source}: {error}\n")


if __name__ == "__main__":
    main()
