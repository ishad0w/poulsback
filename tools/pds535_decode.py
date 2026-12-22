#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""SGX535 rev 121 PDS instruction decoder and abstract machine."""

ROW = 8  # dwords per data-store row; DS0 and DS1 rows alternate
TEMPSTART = 48

GROUP = ("mov", "arith", "flow", "logic")
CC = ("p0 ", "p1 ", "p2 ", "if0 ", "if1 ", "aluz ", "alun ", "")
REG = ("ir0", "ir1", "tim")
MOVS_DEST = {
    0: "mr",
    1: "slc",
    2: "douti",
    3: "doutd",
    4: "doutt",
    5: "doutu",
    6: "douta",
    7: "tim",
}

SWZ = ("s1l", "s1h", "s2l", "s2h")
MOV_TYPE = {0: "movs", 1: "mov16", 2: "mov32", 3: "mov64", 4: "mov128", 5: "movsa"}
ARITH_TYPE = {0: "add", 1: "sub", 2: "adc", 3: "sbc", 4: "mul", 5: "abs"}
FLOW_TYPE = ("tstz", "tstn", "bra", "call", "rtn", "halt", "nop", "alum")
LOGIC_TYPE = ("or", "and", "xor", "not", "nor", "nand", "shl", "shr")


class Unknown(Exception):
    """Reserved value or a form SGX535 does not have."""


class Word:
    """Field reader that records which bits a decoder explained."""

    def __init__(self, w):
        self.w, self.used = w, 0

    def f(self, pos, n=1):
        m = (1 << n) - 1
        self.used |= m << pos
        return (self.w >> pos) & m


def ds(bank, i):
    return "ds%d[%d]" % (bank, i)


def reg(i):
    if i >= len(REG):
        raise Unknown("register source %d reserved" % i)
    return REG[i]


def movs_src(sel, src1, src2, s):
    """Source S (0-3 = src1 lo/hi, src2 lo/hi) of MOVS/MOVSA. Each source is a 64-bit pair: src1 is DS0 dwords
    2n, 2n+1 or a register; src2 is DS1 dwords 2n, 2n+1."""
    if s < 2:
        if sel:
            return reg(src1) + (
                ".h" if s & 1 else ""
            )  # inferred: the high half of a 32-bit register
        return ds(0, 2 * src1 + (s & 1))
    return ds(1, 2 * src2 + (s & 1))


def d_mov(w, t):
    cc = CC[w.f(24, 3)]
    if t in (0, 5):
        sel, src1, src2 = w.f(23), w.f(18, 5), w.f(13, 5)
        sw = [w.f(11, 2), w.f(9, 2), w.f(7, 2), w.f(5, 2)]
        dest = w.f(0, 4)
        if dest not in MOVS_DEST:
            raise Unknown("movs dest %d reserved on SGX535" % dest)
        srcs = [movs_src(sel, src1, src2, s) for s in sw]
        return "%s%s %s, %s" % (cc, MOV_TYPE[t], MOVS_DEST[dest], ", ".join(srcs))
    if t in (1, 2, 3):
        ssel, dsel = w.f(15, 2), w.f(7)
        if t == 1:
            src, dst, unit = w.f(8, 7), w.f(0, 7), "h"
        elif t == 2:
            src, dst, unit = w.f(9, 6), w.f(1, 6), ""
        else:
            src, dst, unit = w.f(10, 5), w.f(2, 5), "q"
        if ssel == 3:
            raise Unknown("mov srcsel 3 reserved")
        if ssel == 2:
            names = {
                1: (
                    "ir0.l",
                    "?",
                    "ir0.h",
                    "?",
                    "ir1.l",
                    "?",
                    "ir1.h",
                    "?",
                    "pc.l",
                    "?",
                    "pc.h",
                    "?",
                    "tim.l",
                    "?",
                    "tim.h",
                ),
                2: ("ir0", "?", "ir1", "?", "pc", "?", "tim"),
                3: ("mr01", "mr23"),
            }[t]
            s = names[src] if src < len(names) and names[src] != "?" else None
            if s is None:
                raise Unknown("mov register source %d reserved" % src)
        else:
            s = "ds%d%s[%d]" % (ssel, unit, src)
        return "%s%s ds%d%s[%d], %s" % (cc, MOV_TYPE[t], dsel, unit, dst, s)
    if t == 4:
        # Unverified mov128 bit layout (no image uses this form).
        sel, src, swap, dst = w.f(14), w.f(10, 5), w.f(8), w.f(2, 5)
        return "%smov128%s dsq[%d], %s[%d]  ; layout unverified" % (
            cc,
            ".swap" if swap else "",
            dst,
            ("ds", "mr")[sel],
            src,
        )
    raise Unknown("mov type %d: LOAD/STORE unsupported on SGX535" % t)


def src12(w, s1pos, s1n, s2pos, s2n):
    """SRC1SEL 23 + SRC1 (DS0 or register), SRC2 (DS1 only on SGX535)."""
    sel, s1, s2 = w.f(23), w.f(s1pos, s1n), w.f(s2pos, s2n)
    return (reg(s1) if sel else ds(0, s1)), ds(1, s2)


def d_arith(w, t):
    cc = CC[w.f(24, 3)]
    if t not in ARITH_TYPE:
        raise Unknown("arith type %d reserved on SGX535" % t)
    name = ARITH_TYPE[t]
    dsel, dst = w.f(6), w.f(0, 6)
    if t == 4:
        sel, s1, s2 = w.f(23), w.f(16, 7), w.f(9, 7)
        a = (reg(s1 >> 1) if sel else ds(0, s1 >> 1)) + (".l", ".h")[s1 & 1]
        b = ds(1, s2 >> 1) + (".l", ".h")[s2 & 1]
        return "%smul %s, %s, %s" % (cc, ds(dsel, dst), a, b)
    if t == 5:
        sel, s1, s2, which = w.f(23), w.f(17, 6), w.f(10, 5), w.f(8)
        if which:
            w.used &= ~(0x3F << 17 | 1 << 23)
            src = ds(1, s2)
        else:
            w.used &= ~(0x1F << 10)
            src = reg(s1) if sel else ds(0, s1)
        return "%sabs %s, %s" % (cc, ds(dsel, dst), src)
    a, b = src12(w, 17, 6, 10, 6)
    return "%s%s %s, %s, %s" % (cc, name, ds(dsel, dst), a, b)


def d_flow(w, t, pc):
    cc = CC[w.f(24, 3)]
    name = FLOW_TYPE[t]
    if t in (0, 1):
        which, p = w.f(8), w.f(0, 3)
        if p > 2:
            raise Unknown("tst dest p%d reserved" % p)
        if which:
            src = ds(1, w.f(10, 6))
        else:
            sel, s1 = w.f(23), w.f(17, 6)
            src = reg(s1) if sel else ds(0, s1)
        return "%s%s p%d, %s" % (cc, name, p, src)
    if t in (2, 3):
        # BRA/CALL: DEST 18:0 = instruction index from the first code word (code words only).
        dest = w.f(0, 19)
        return "%s%s %d  ; -> i%03d" % (cc, name, dest, dest)
    if t == 7:
        return "%salum%s" % (cc, ".s" if w.f(0) else ".u")
    return cc + name


def d_logic(w, t):
    cc = CC[w.f(24, 3)]
    dsel, dst = w.f(6), w.f(0, 6)
    if t in (6, 7):
        ssel, src, sh = w.f(22, 2), w.f(16, 6), w.f(8, 7)
        if ssel == 3:
            raise Unknown("shift srcsel 3 reserved")
        s = reg(src) if ssel == 2 else ds(ssel, src)

        n = sh - 128 if sh & 64 else sh
        return "%s%s %s, %s, #%d" % (cc, LOGIC_TYPE[t], ds(dsel, dst), s, n)
    if t == 3:
        which = w.f(8)
        if which:
            src = ds(1, w.f(10, 6))
        else:
            sel, s1 = w.f(23), w.f(17, 6)
            src = reg(s1) if sel else ds(0, s1)
        return "%snot %s, %s" % (cc, ds(dsel, dst), src)
    a, b = src12(w, 17, 6, 10, 6)
    return "%s%s %s, %s, %s" % (cc, LOGIC_TYPE[t], ds(dsel, dst), a, b)


def decode(word, pc=0):
    """Returns (status, text): status 'ok', 'residue' or 'unknown'."""
    w = Word(word)
    g, t = w.f(30, 2), w.f(27, 3)
    try:
        if g == 0:
            text = d_mov(w, t)
        elif g == 1:
            text = d_arith(w, t)
        elif g == 2:
            text = d_flow(w, t, pc)
        else:
            text = d_logic(w, t)
    except Unknown as e:
        return "unknown", "?? %08x  ; %s" % (word, e)
    r = word & ~w.used & 0xFFFFFFFF
    if r:
        return "residue", "%s  {+%08x}" % (text, r)
    return "ok", text


# --- data words --------------------------------------------------------------------------------------
def data_slot(i):
    """Data word I of a program -> (bank, dword) in 8-dword alternating DS0/DS1 rows."""
    row, col = divmod(i, ROW)
    return row % 2, (row // 2) * ROW + col


def slot_index(bank, k):
    return (2 * (k // ROW) + bank) * ROW + k % ROW


def doutu0_text(v):
    """DOUTU word 0 on SGX535 (limited phases): CBASE 3:0, COFF 7:4, EXE 18:8 (16-byte units),
    dependencies 19-21. The code offset from the USE code heap base is (CBASE - 15) & 15 : COFF : EXE
    ."""
    cb, coff, exe = v & 15, (v >> 4) & 15, (v >> 8) & 0x7FF
    off = ((cb - 15) & 15) << 19 | coff << 15 | exe << 4
    deps = "".join(n for b, n in ((19, " iter"), (20, " tex"), (21, " pdsdma")) if v >> b & 1)
    return "code+0x%x%s" % (off, deps)


# --- route tracer -----------------------------------------------------------------------------------
class Machine:
    """Executes the subset of PDS used by the event/loopback templates: MOVS/MOVSA, logic (or..nand),
    TSTZ/TSTN, BRA, HALT, NOP; anything else (ADD/SUB/MUL, shifts) raises Unknown. Semantics: TSTZ sets the predicate when the source is zero; TSTN when bit 31 is set (inferred from the name); a CC other than
    p0-p2/always stops the trace."""

    def __init__(self, code, data, ir0=0, ir1=0, tim=0):
        self.code = code
        self.ds = [[0] * 64, [0] * 64]
        for i, v in enumerate(data):
            b, k = data_slot(i)
            self.ds[b][k] = v
        self.reg = [ir0, ir1, tim]
        self.p = [0, 0, 0]
        self.out = []

    def src_val(self, word, pos, n, sel):
        v = (word >> pos) & ((1 << n) - 1)
        return self.reg[v] if sel else self.ds[0][v]

    def run(self, limit=500):
        pc = 0
        for _ in range(limit):
            if pc >= len(self.code):
                raise Unknown("ran past the code at i%d" % pc)
            w = self.code[pc]
            g, t, c = w >> 30, (w >> 27) & 7, (w >> 24) & 7
            pc += 1
            if c in (3, 4, 5, 6):
                raise Unknown("condition %s not modelled" % CC[c].strip())
            if c < 3 and not self.p[c]:
                continue
            if g == 0 and t in (0, 5):
                sel, s1, s2 = w >> 23 & 1, w >> 18 & 31, w >> 13 & 31
                vals = []
                for s in ((w >> 11) & 3, (w >> 9) & 3, (w >> 7) & 3, (w >> 5) & 3):
                    if s < 2:
                        vals.append(
                            self.reg[s1]
                            if sel and not s & 1
                            else 0
                            if sel
                            else self.ds[0][2 * s1 + s]
                        )
                    else:
                        vals.append(self.ds[1][2 * s2 + (s & 1)])
                if t == 5:  # MOVSA adds lane 3 into lane 0.
                    if isinstance(vals[0], str) or isinstance(vals[3], str):
                        raise Unknown("MOVSA addition on a symbolic word")
                    vals[0] = (vals[0] + vals[3]) & 0xFFFFFFFF
                self.out.append((MOVS_DEST.get(w & 15, "?"), vals))
            elif g == 3 and t <= 5:
                b = self.ds[1][(w >> 10) & 63]
                a = self.src_val(w, 17, 6, w >> 23 & 1)
                if t == 3:
                    a = b if w >> 8 & 1 else a
                if isinstance(a, str) or isinstance(b, str):
                    raise Unknown("logic on a symbolic word")
                r = (a | b, a & b, a ^ b, ~a, ~(a | b), ~(a & b))[t] & 0xFFFFFFFF
                self.ds[w >> 6 & 1][w & 63] = r
            elif g == 2 and t in (0, 1):
                v = (
                    self.ds[1][(w >> 10) & 63]
                    if w >> 8 & 1
                    else self.src_val(w, 17, 6, w >> 23 & 1)
                )
                self.p[w & 7] = int(v == 0) if t == 0 else int(v >> 31 & 1)
            elif g == 2 and t == 2:
                pc = w & 0x7FFFF
            elif g == 2 and t == 5:
                return self.out
            elif g == 2 and t == 6:
                pass
            else:
                raise Unknown("instruction %08x not modelled" % w)
        raise Unknown("no HALT within %d steps" % limit)
