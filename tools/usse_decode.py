#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""USSE instruction decoder for the cores in sgx_isa.py."""

import argparse
import collections
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sgx_isa

# --- register banks ------------------------------------------------------------------------------
DST_STD = ("r", "o", "pa", "ix")
DST_EXT = ("sa", "sp", "idx", "i")
SRC_STD = ("r", "o", "pa", "sa")
SRC_EXT = ("ix", "sp", "imm", "i")
S0_STD = ("r", "pa")
S0_EXT = ("o", "sa")
IX_BANK = ("r", "o", "pa", "sa")
SRCMOD = ("", ".neg", ".abs", ".negabs")
EPRED = ("", "p0 ", "p1 ", "p2 ", "p3 ", "!p0 ", "!p1 ", "pn ")
SPRED = ("", "p0 ", "p1 ", "!p0 ")


class Unknown(Exception):
    """The word does not decode: reserved value, or a class this decoder does not implement."""


class Word:
    """Field reader that records which bits a decoder explained."""

    def __init__(self, core, w0, w1, pc):
        self.core = core
        self.w0, self.w1, self.pc = w0, w1, pc
        self.u0 = self.u1 = 0
        self.marks = False  # bit 6 of a register number marks an F16 operand

    def lo(self, pos, n=1):
        m = (1 << n) - 1
        self.u0 |= m << pos
        return (self.w0 >> pos) & m

    def hi(self, pos, n=1):
        m = (1 << n) - 1
        self.u1 |= m << pos
        return (self.w1 >> pos) & m

    def peek_hi(self, pos, n=1):
        return (self.w1 >> pos) & ((1 << n) - 1)

    def peek_lo(self, pos, n=1):
        return (self.w0 >> pos) & ((1 << n) - 1)


def reg(kind, num):
    """Name of register NUM in bank KIND."""
    if kind == "r" and num >= 124:
        return "i%d" % (num - 124)
    if kind == "sp":
        return "g%d" % (num & 63) if num & 0x40 else "c%d" % num
    if kind == "imm":
        return "#%d" % num
    if kind == "ix":
        return "%s[idx%s+%d]" % (IX_BANK[(num >> 5) & 3], "h" if num & 0x10 else "l", num & 15)
    if kind == "idx":
        return (
            "idx"
            + ("l" if num & 1 else "")
            + ("h" if num & 2 else "")
            + ("" if num & 3 and not num & ~3 else "?%d" % num)
        )
    return "%s%d" % (kind, num)


def operand(w, kind, num):
    """reg(), or under format select a six-bit number; one marked F16 counts halves of registers."""
    if not w.marks or kind in ("ix", "sp", "idx", "imm"):
        return reg(kind, num)
    n = num & 63
    internal = kind == "i" or (kind == "r" and n >= 60)
    if num & 64:
        if internal:
            raise Unknown("half of an internal register: numbering not known")
        return "%s%d.f16.%s" % (kind, n >> 1, "hi" if n & 1 else "lo")
    return "i%d" % (n - 60) if kind == "r" and internal else "%s%d" % (kind, n)


def dst(w, ext=True):
    """Destination: number w0 27:21, bank w1 1:0, extension w1 19."""
    n = w.lo(21, 7)
    b = w.hi(0, 2)
    e = w.hi(19) if ext else 0
    return operand(w, (DST_EXT if e else DST_STD)[b], n)


def src(w, k, ext=True, extpos=None):
    """src1: number w0 13:7, bank w0 31:30, ext w1 17; src2: w0 6:0, bank w0 29:28, ext w1 16 or EXTPOS."""
    if k == 1:
        n, b = w.lo(7, 7), w.lo(30, 2)
        e = w.hi(17) if ext else 0
    else:
        n, b = w.lo(0, 7), w.lo(28, 2)
        e = w.hi(extpos or 16)
    return operand(w, (SRC_EXT if e else SRC_STD)[b], n)


def src2_raw(w):
    return (w.peek_lo(28, 2), w.peek_hi(16), w.peek_lo(0, 7))


def src0(w, extpos=None):
    """src0: number w0 20:14, bank w1 2, extension bit per class."""
    n = w.lo(14, 7)
    b = w.hi(2)
    e = w.hi(extpos) if extpos is not None else 0
    return operand(w, (S0_EXT if e else S0_STD)[b], n)


def canonical_unused_src2(w):
    """Canonical '#0' encoding for an unused src2: bank 2 + extension, number 0.
    Marked explained only when it has exactly this value."""
    if src2_raw(w) == (2, 1, 0):
        w.lo(28, 2), w.hi(16), w.lo(0, 7)
        return True
    return False


def unused_src2(w):
    """The unused src2 of a sample or load; a core with phases takes nothing but #0 there."""
    if not canonical_unused_src2(w) and w.core.phases:
        raise Unknown("unused src2 is not #0")


def rm(w):
    """RMSKCNT w1 15:12 with RCNTSEL w1 21: repeat count - 1, or a write mask."""
    cnt = w.hi(12, 4)
    if w.hi(21):
        return ".rpt%d" % (cnt + 1) if cnt else ""
    return ".wm%x" % cnt


def flags(w, spec):
    """spec: list of (word, bit, name); word 'h' or 'l'."""
    out = ""
    for word, pos, name in spec:
        if w.hi(pos) if word == "h" else w.lo(pos):
            out += name
    return out


def nosched(w, pos):
    """NOSCHED where only some cores have it."""
    return flags(w, [("h", pos, ".nosched")]) if w.core.nosched_all else ""


def mod(w, pos):
    return SRCMOD[w.hi(pos, 2)]


# --- classes --------------------------------------------------------------------------------------


def steps(w, sources, every):
    """The sources that move on with a repeat: EVERY one (w1 21), or those whose own bit is set."""
    own = "".join(str(k) for k, pos in enumerate(sources) if w.hi(pos))
    if every and own:
        raise Unknown("float steps a source twice")
    return "" if every else ".step" + (own or "n")


def d_float_steps(w, op):
    op2 = w.hi(9, 2)
    if (op, op2) not in w.core.float_ops:
        raise Unknown("float op2 %d reserved" % op2)
    name, nsrc = w.core.float_ops[(op, op2)]
    planes = (op, op2) == (2, 2)
    pred = EPRED[w.hi(24, 3)]
    w.marks = bool(w.peek_hi(22))
    fl = flags(
        w,
        [
            ("h", 22, ".fmtsel"),
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", 18, ".end"),
            ("h", 11, ".nosched"),
        ],
    )
    count = w.hi(12, 2) + 1
    if op == 2 and count < 3:
        raise Unknown("dot product of %d lanes" % count)
    if count > 1:
        fl += ".rpt%d" % count
    fl += steps(w, (15, 14) if planes else (15, 14, 8), w.hi(21))
    if op == 2 and op2:
        args = [dst(w, ext=False), "i%d" % w.hi(19)]
    else:
        args = [dst(w)]
    if (op, op2) == (2, 0) and w.lo(14):
        name = "fdpc"
        args.append("cp%d" % w.lo(15, 3))
    if planes:
        args += ["cp%d" % w.hi(3, 3), "cp%d" % w.hi(6, 3), src0(w), src(w, 1), src(w, 2)]
    else:
        if nsrc == 3:
            args.append(src0(w) + (".abs" if w.hi(7) else ""))
        args += [src(w, 1) + mod(w, 5), src(w, 2) + mod(w, 3)]
    return "%s%s%s %s" % (pred, name, fl, ", ".join(args))


HALVES = ("", ".ll", ".hh", ".f32")


def d_fmad16_steps(w):
    pred = EPRED[w.hi(24, 3)]
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 20, ".syncs"), ("h", 11, ".nosched")])
    if w.hi(12):
        fl += ".rpt2"
    fl += steps(w, (15, 14, 8), not (w.peek_hi(14, 2) or w.peek_hi(8)))
    halves = w.hi(9, 2), w.hi(18) << 1 | w.hi(13), w.hi(21, 2)
    args = [
        dst(w),
        src0(w) + HALVES[halves[0]] + (".abs" if w.hi(7) else ""),
        src(w, 1) + HALVES[halves[1]] + mod(w, 5),
        src(w, 2) + HALVES[halves[2]] + mod(w, 3),
    ]
    return "%sfmad16%s %s" % (pred, fl, ", ".join(args))


def d_float(w, op):
    if w.core.float_steps:
        return d_fmad16_steps(w) if op == 6 else d_float_steps(w, op)
    op2 = w.hi(9, 2)
    if (op, op2) not in w.core.float_ops:
        raise Unknown("float op2 %d reserved" % op2)
    name, nsrc = w.core.float_ops[(op, op2)]
    pred = EPRED[w.hi(24, 3)]
    fl = flags(
        w,
        [
            ("h", 22, ".fmtsel"),
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", 18, ".end"),
            ("h", 11, ".nosched"),
        ],
    ) + rm(w)
    args = []
    if op == 2 and op2 == 0:
        upd = w.hi(19)
        args.append(dst(w, ext=False))
        if w.lo(14):
            name = "fdpc"
            args.append("cp%d" % w.lo(15, 3))
        if upd:
            fl += ".updi1"
    elif op == 2:
        args.append(dst(w, ext=False))
        args.append("i%d" % w.hi(19))
        if op2 == 2:
            args.append("cp%d" % w.hi(3, 6))
    else:
        args.append(dst(w))
    if nsrc == 3:
        # src0 has no bank extension in the float classes: w1 18 is END.
        args.append(src0(w) + mod(w, 7))
    args.append(src(w, 1) + mod(w, 5))
    if not (op == 2 and op2 == 2):
        args.append(src(w, 2) + mod(w, 3))
    else:
        args.append(src(w, 2))
    return "%s%s%s %s" % (pred, name, fl, ", ".join(args))


FSC_DTYPE = ("", ".f16", ".c10", None)


def d_fscalar(w, op):
    names = w.core.scalar_ops
    which = w.hi(9, 2) | (w.hi(16) << 2 if len(names) > 4 else 0)
    if which >= len(names):
        raise Unknown("fscalar op %d reserved" % which)
    name = names[which]
    dt = FSC_DTYPE[w.hi(7, 2)]
    if dt is None:
        raise Unknown("fscalar dtype reserved")
    pred = EPRED[w.hi(24, 3)]
    fl = flags(
        w,
        [
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", 18, ".end"),
            ("h", 11, ".nosched"),
            ("h", 2, ".typepreserve"),
        ],
    ) + rm(w)
    s1 = src(w, 1) + mod(w, 5)  # scalar source in src1 slot
    if dt:
        s1 += "%s.ch%d" % (dt, w.hi(3, 2))
    return "%s%s%s %s, %s" % (pred, name, fl, dst(w), s1)


EFO_DEST = ("i0", "i1", "a0", "a1")
EFO_INTERNAL = (("a0", "a1"), ("a1", "a0"), ("m0", "m1"), ("a0", "m1"))


def d_efo(w, op):
    """Two products m0, m1 and two sums a0, a1; the destination, i0 and i1 each take one of them."""
    if w.core.efo is None:
        raise Unknown("class efo not implemented")
    products, sums = w.core.efo
    pred = SPRED[w.hi(24, 2)]
    fl = flags(
        w,
        [("h", 23, ".skipinv"), ("h", 11, ".nosched"), ("h", 10, ".wi0"), ("h", 9, ".wi1")],
    )
    count = w.hi(12, 2) + 1
    if count > 1:
        fl += ".rpt%d" % count
    m0, m1 = products[w.hi(14, 2)]
    a, b, c, d = sums[w.hi(16, 2)]
    args = [
        "%s=%s" % (dst(w, ext=False), EFO_DEST[w.hi(20, 2)]),
        "i0=%s, i1=%s" % EFO_INTERNAL[w.hi(18, 2)],
        "a0=%s%s%s" % (a, "-" if w.hi(26) else "+", b),
        "a1=%s%s+%s" % ("-" if w.hi(22) else "", c, d),
        "m0=" + m0,
        "m1=" + m1,
        src0(w, 6) + (".neg" if w.hi(5) else ""),
        src(w, 1, ext=False) + (".neg" if w.hi(4) else ""),
        src(w, 2, extpos=7) + (".neg" if w.hi(3) else ""),
    ]
    return "%sefo%s %s" % (pred, fl, ", ".join(args))


MOVC_TYPE = (None, "i8", "i16", "i32", "f32", "i10", None, None)


def d_movc(w, op):
    t = w.hi(8, 3)
    pred = EPRED[w.hi(24, 3)]
    fl = flags(
        w, [("h", 23, ".skipinv"), ("h", 20, ".syncs"), ("h", 18, ".end"), ("h", 11, ".nosched")]
    ) + rm(w)
    d = dst(w)
    if t == 0:
        s1 = src(w, 1)
        extra = ""
        if not canonical_unused_src2(w):
            extra = "  ; src2=%s" % src(w, 2)
        return "%smov%s %s, %s%s" % (pred, fl, d, s1, extra)
    if MOVC_TYPE[t] is None:
        raise Unknown("movc data type %d reserved" % t)
    cc, ccext = w.hi(7), w.hi(22)
    cond = ("lt0", "ge0")[cc] if ccext else ("eq0", "ne0")[cc]
    return "%smovc.%s.%s%s %s, %s, %s, %s" % (
        pred,
        MOVC_TYPE[t],
        cond,
        fl,
        d,
        src0(w),
        src(w, 1),
        src(w, 2),
    )


PCK_FMT = ("u8", "s8", "o8", "u16", "s16", "f16", "f32", "c10")
PCK_ROUND = ("", ".down", ".up", ".zero")


def d_pck(w, op):
    sf, df = PCK_FMT[w.hi(9, 3)], PCK_FMT[w.hi(6, 3)]
    mask = w.hi(2, 4)
    pred = EPRED[w.hi(24, 3)]
    rounds = w.core.pack_rounds and {sf, df} <= {"f16", "f32"}
    fl = flags(
        w,
        [
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", 18, ".end"),
            ("h", 22, ".nosched"),
            ("l", 18, ".round" if rounds else ".scale"),
        ],
    ) + rm(w)
    if w.core.pack_rounds:
        fl += PCK_ROUND[w.lo(19, 2)]
    l1, l2 = w.lo(16, 2), w.lo(14, 2)
    unpack = df in ("f32", "f16") and sf not in ("f32", "f16")
    name = ("unpck" if unpack else "pck") + df + sf
    args = ["%s.dm%x" % (dst(w), mask), "%s.%d" % (src(w, 1), l1)]
    if canonical_unused_src2(w):
        pass
    else:
        args.append("%s.%d" % (src(w, 2), l2))
    return "%s%s%s %s" % (pred, name, fl, ", ".join(args))


TEST_ALU = {
    0: {
        0: "fadd",
        3: "fsubflr",
        4: "frcp",
        5: "frsq",
        6: "flog",
        7: "fexp",
        8: "fdp",
        9: "fmin",
        10: "fmax",
        11: "fdsx",
        12: "fdsy",
        13: "fmul",
        14: "fsub",
    },
    1: {
        6: "iadd16",
        7: "isub16",
        8: "imul16",
        9: "iaddu16",
        10: "isubu16",
        11: "imulu16",
        12: "iadd32",
        13: "iaddu32",
    },
    2: {
        0: "iadd8",
        1: "isub8",
        2: "iaddu8",
        3: "isubu8",
        4: "imul8",
        5: "fpmul8",
        6: "imulu8",
        7: "fpadd8",
        8: "fpsub8",
    },
    3: {0: "and", 1: "or", 2: "xor", 3: "shl", 4: "shr", 5: "rol", 7: "asr"},
}

TEST_COND = {
    (2, 2, 1): "gt",
    (2, 1, 0): "ge",
    (0, 1, 1): "eq",
    (1, 2, 1): "lt",
    (1, 1, 0): "le",
    (0, 2, 1): "ne",
    (0, 0, 0): "t",
    (0, 0, 1): "t",
}
STST = ("", "neg", "pos", None)
ZTST = ("", "zero", "nz", None)
CHANCC = ("", ".c1", ".c2", ".c3", ".sel4", ".sel5", ".and02", ".or02")
TESTMASK_T = (".byte", ".word", ".dword", None)


def d_test(w, op):
    sel, aop = w.lo(18, 2), w.lo(14, 4)
    alu = TEST_ALU[sel].get(aop)
    if alu is None:
        raise Unknown("test alu %d/%d reserved" % (sel, aop))
    st, zt, comb = w.hi(10, 2), w.hi(8, 2), w.hi(7)
    if STST[st] is None or ZTST[zt] is None:
        raise Unknown("test sign/zero test reserved")
    cond = TEST_COND.get((st, zt, comb))
    if cond is None:
        cond = (
            STST[st]
            if not zt
            else ZTST[zt]
            if not st
            else "%s%s%s" % (STST[st], "&" if comb else "|", ZTST[zt])
        )
    pred = EPRED[w.hi(24, 3)]
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 20, ".syncs"), ("h", 21, ".once")])
    i8fp = sel == 2 and alu in ("fpmul8", "fpadd8", "fpsub8")

    # Without NOSCHED, w1 bit 22 is saturation for 8-bit integer non-FP ALU ops only;
    # elsewhere it is unassigned and stays residue.
    if w.core.nosched_all:
        fl += nosched(w, 22)
    elif sel == 2 and not i8fp and w.hi(22):
        fl += ".sat"
    # w1 bit 18: partial for bitwise, f16 format for F32, c10 format for I8 FP ops, saturation for
    # 16-bit ops of a core with NOSCHED; otherwise unassigned (stays residue).
    if sel == 3 and w.hi(18):
        fl += ".partial"
    elif sel == 0 and w.hi(18):
        fl += ".fmtf16"
    elif i8fp and w.hi(18):
        fl += ".fmtc10"
    elif w.core.nosched_all and alu.endswith("16") and w.hi(18):
        fl += ".sat"
    pm = w.hi(12, 4)
    if pm != 1:
        fl += ".pm%x" % pm
    args = []
    if op == 9:
        fl += CHANCC[w.hi(4, 3)]
        args.append("p%d" % w.hi(2, 2))
    else:
        t = TESTMASK_T[w.hi(4, 2)]
        if t is None:
            raise Unknown("testmask type reserved")
        fl += t
    wb = w.lo(20)
    d = dst(w)
    if wb:
        args.insert(0, d)
    elif d != "c0":  # c0 sink when writeback is disabled
        args.insert(0, "nowb:" + d)
    args += [src(w, 1), src(w, 2)]
    return "%s%s.t%s%s %s" % (pred, alu if op == 9 else "tm." + alu, cond, fl, ", ".join(args))


BITWISE = {
    (10, 0): "and",
    (10, 1): "or",
    (11, 0): "xor",
    (12, 0): "shl",
    (12, 1): "rol",
    (13, 0): "shr",
    (13, 1): "asr",
}


def d_bitwise(w, op):
    name = BITWISE.get((op, w.hi(3)))
    if name is None:
        raise Unknown("xor op2 1 reserved")
    pred = EPRED[w.hi(24, 3)]
    fl = flags(
        w, [("h", 23, ".skipinv"), ("h", 20, ".syncs"), ("h", 18, ".end"), ("h", 2, ".partial")]
    ) + rm(w)
    fl += nosched(w, 22)
    d, s1 = dst(w), src(w, 1)
    b2, e2 = w.peek_lo(28, 2), w.peek_hi(16)
    if e2 and b2 == 2:
        w.lo(28, 2), w.hi(16)
        v = w.lo(0, 7) | w.lo(14, 7) << 7 | w.hi(4, 2) << 14
        rot = w.hi(6, 5)
        v = ((v << rot) | (v >> (32 - rot))) & 0xFFFFFFFF if rot else v
        s2 = "#0x%x" % v
    else:
        s2 = src(w, 2)
    if w.hi(11):
        s2 = "~" + s2
    return "%s%s%s %s, %s, %s" % (pred, name, fl, d, s1, s2)


IMA16_FORM = ("u16", "u8", "s8", "o8")


def d_ima16(w, op):
    pred = SPRED[w.hi(25, 2)]
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 18, ".end"), ("h", 22, ".nosched")])
    rc = w.hi(12, 3)
    if rc:
        fl += ".rpt%d" % (rc + 1)
    m = w.hi(10, 2)
    fl += (".u", ".usat", ".s", ".ssat")[m]
    sh = w.hi(3, 2)
    if sh:
        fl += ".rsh%d" % sh
    f1, f2 = w.hi(6, 2), w.hi(8, 2)
    d = dst(w) + (".abs" if w.hi(24) else "")
    s1 = src(w, 1) + ("" if f1 == 0 else (".hi" if w.hi(20) else ".lo"))
    s2 = src(w, 2) + ("" if f2 == 0 else (".hi" if w.hi(5) else ".lo"))
    if w.hi(21):
        s2 = "-" + s2
    return "%sima16%s %s, %s, %s, %s, %s, %s" % (
        pred,
        fl,
        d,
        src0(w),
        s1,
        s2,
        IMA16_FORM[f1],
        IMA16_FORM[f2],
    )


IMAE_S2 = ("z16", "s16", "u32", None)


def simm(w, k, signed):
    """src1/src2 as src(); a 7-bit immediate is printed sign-extended when SIGNED."""
    s = src(w, k)
    if signed and s.startswith("#"):
        v = int(s[1:])
        s = "#%d" % (v - 128 if v & 64 else v)
    return s


def d_imae(w, op):
    pred = SPRED[w.hi(25, 2)]
    t = IMAE_S2[w.hi(6, 2)]
    if t is None:
        raise Unknown("imae src2 type reserved")
    fl = flags(
        w, [("h", 23, ".skipinv"), ("h", 18, ".end"), ("h", 22, ".nosched"), ("h", 10, ".sat")]
    )
    fl += ".s" if w.hi(11) else ".u"
    rc = w.hi(12, 3)
    if rc:
        fl += ".rpt%d" % (rc + 1)
    sh = w.hi(3, 3)
    if sh:
        fl += ".rsh%d" % sh
    s0 = src0(w) + (".hi" if w.hi(24) else ".lo")
    signed = w.peek_hi(11)
    # Immediates: signed 7-bit for .s src1 and for u32/s16 src2 (so #127 is -1).
    s1 = simm(w, 1, signed) + (".hi" if w.hi(21) else ".lo")
    if t == "u32":
        s2 = simm(w, 2, True)  # SRC2H (w1 bit 20) is unused for 32-bit src2 (stays residue)
    else:
        s2 = simm(w, 2, t == "s16") + (".hi" if w.hi(20) else ".lo")
    args = [dst(w), s0, s1, s2, t]
    cout, cin = w.hi(8), w.hi(9)
    if cin or cout:  # w1 bit 15 (the carry register) only then; otherwise it is residue
        args.append(("cin+" if cin else "") + ("cout" if cout else "") + ":i%d" % w.hi(15))
    return "%simae%s %s" % (pred, fl, ", ".join(args))


def d_int32(w, op):
    """Opcode 26: 32-bit multiply-add, or a divide that returns through a dependency counter."""
    if w.hi(24, 3):
        raise Unknown("opcode 26 with a predicate: its place is not known")
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 18, ".end"), ("h", 22, ".nosched")])
    rc = w.hi(12, 3)
    if rc:
        fl += ".rpt%d" % (rc + 1)
    if w.hi(20):
        d = ("pa" if w.hi(7) else "r") + str(w.lo(21, 7))
        return "idiv%s %s, %s, %s, drc%d" % (fl, d, src(w, 1), src(w, 2), w.hi(0, 2))
    signed = w.hi(9)
    fl += ".s" if signed else ".u"
    args = [
        dst(w),
        src0(w, 15) + (".neg" if w.hi(8) else ""),
        simm(w, 1, signed),
        simm(w, 2, signed) + (".neg" if w.hi(7) else ""),
    ]
    carry = w.hi(10, 2)
    if carry:
        args.append("cin:i%d" % (carry - 1))
    if w.hi(6):
        high = w.hi(4, 2)
        if high == 3:
            raise Unknown("ima32 high word to i3 reserved")
        args.append("high:i%d" % high)
    return "ima32%s %s" % (fl, ", ".join(args))


# FDUAL: the first operation by w1 26 and 19:18, the second by w1 9:6, and the seconds that each
# first refuses.
DUAL_FIRST = (
    ("fmad", {1, 2, 4}),
    ("mov", set()),
    ("fadm", {0, 1, 2, 4, 13}),
    ("fmsa", {0, 1, 2, 4, 13}),
    ("fddp", {0, 1, 2, 3, 4, 11, 12, 13}),
    ("fmad16", {0, 1, 2, 3, 4, 11, 12, 14}),
    ("ima32", {4, 14}),
    ("fssq", {0, 1, 2, 4, 13}),
)
DUAL_SECOND = (
    ("fmad", 3),
    ("fmad16", 3),
    ("fmsa", 3),
    ("fsubflr", 2),
    ("fmaxmin", 3),
    ("frcp", 1),
    ("frsq", 1),
    ("fexp", 1),
    ("flog", 1),
    ("fsin", 1),
    ("fcos", 1),
    ("fadd", 2),
    ("fsub", 2),
    ("fmul", 2),
    (None, 0),
    ("mov", 0),
)


def d_fdual(w, op):
    """The first operation lists its three source slots, as the second may read any of them."""
    pred = SPRED[w.hi(24, 2)]
    w.marks = bool(w.peek_hi(22))
    fl = flags(
        w,
        [
            ("h", 22, ".fmtsel"),
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", 11, ".nosched"),
            ("h", 12, ".rpt2"),
        ],
    )
    first, refused = DUAL_FIRST[w.hi(26) << 2 | w.hi(18, 2)]
    code = w.hi(6, 4)
    second, nsrc = DUAL_SECOND[code]
    if second is None or code in refused:
        raise Unknown("fdual pair %s, %d reserved" % (first, code))
    if w.peek_hi(0, 2) == 3:
        raise Unknown("fdual destination bank reserved")
    slots = [src0(w), src(w, 1), src(w, 2)]
    sources = [
        slots[0],
        slots[1] + (".neg" if w.hi(4) else ""),
        slots[2] + (".neg" if w.hi(3) else ""),
    ]
    pick = w.hi(13) << 1 | w.hi(5)
    if pick == 3 and nsrc < 3:
        raise Unknown("fdual src0 of an operation without one")
    args = ["i%d" % (pick % 3)]
    if second == "mov":
        which = w.hi(14, 2)
        if which == 3:
            raise Unknown("fdual move source reserved")
        args.append("s%d" % which if w.hi(21) else "i%d" % which)
    else:
        if nsrc == 3:
            args.append("s0" if pick == 3 else "i%d" % pick)
        args.append(("i0", "i1", "i2", "s1")[w.hi(14, 2)])
        if nsrc > 1:
            args.append(("i0", "i1", "i2", "s2")[w.hi(21) << 1 | w.hi(10)])
    return "%sfdual%s %s %s, %s + %s %s" % (
        pred,
        fl,
        first,
        dst(w, ext=False),
        ", ".join(sources),
        second,
        ", ".join(args),
    )


SMP_DIM = ("1d", "2d", "3d", None)
SMP_LOD = ("", "bias", "replace", "grad")
SMP_CT = ("", ".f16", ".c10", None)
SMP_COMPARE = ("", ".cmpf32", ".cmpf16", None)
SMP_RETURN = ("", ".raw", ".info", None)


def sample_query(w, ct):
    """The modifiers of a core with sample queries; its repeat and mask have two bits, w1 13:12."""
    compare, back = SMP_COMPARE[w.hi(5, 2)], SMP_RETURN[w.hi(14, 2)]
    count = w.hi(12, 2)
    if compare is None or back is None or (compare and ct == ".c10"):
        raise Unknown("smp compare/return reserved")
    if w.hi(21):
        size = ".rpt%d" % (count + 1) if count else ""
    elif count:
        size = ".wm%x" % count
    else:
        raise Unknown("smp mask 0 reserved")
    return size + compare + back + nosched(w, 22)


def d_smp(w, op):
    dim, lod, ct = SMP_DIM[w.hi(10, 2)], w.hi(8, 2), SMP_CT[w.hi(3, 2)]
    if dim is None or ct is None:
        raise Unknown("smp dim/ctype reserved")
    pred = EPRED[w.hi(24, 3)]
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 20, ".syncs")])
    fl += sample_query(w, ct) if w.core.sample_queries else rm(w)
    d = ("pa" if w.hi(7) else "r") + str(w.lo(21, 7))
    args = [d, src0(w, 18) + ct, src(w, 1)]  # src0 bank extension at w1 bit 18
    if lod:
        args.append(src(w, 2))
    else:
        unused_src2(w)  # all bits zero leaves no residue
    args.append("drc%d" % w.hi(0, 2))
    return "%ssmp%s%s%s %s" % (pred, dim, SMP_LOD[lod], fl, ", ".join(args))


LDST_SIZE = ("d", "w", "b", None)
LDST_AM = ("a", "l", "t", None)
LDST_IM = ("", ".preinc", ".postinc", None)


def d_ldst(w, op):
    am, sz, im = LDST_AM[w.hi(10, 2)], LDST_SIZE[w.hi(4, 2)], LDST_IM[w.hi(8, 2)]
    if am is None or sz is None or im is None:
        raise Unknown("ld/st amode/size/imode reserved")
    pred = EPRED[w.hi(24, 3)]
    fl = flags(
        w,
        [
            ("h", 23, ".skipinv"),
            ("h", 20, ".syncs"),
            ("h", w.core.bypass_bit, ".bpcache"),
            ("h", w.core.fill_bit, ".fcfill"),
            ("h", 3, ".incsgn"),
        ],
    )
    fl += im
    if w.core.nosched_all:
        if op == 30:
            fl += flags(w, [("h", 22, ".nosched"), ("h", 0, ".noread")])
        elif w.peek_hi(22):
            raise Unknown("short load not implemented")
    fetch = not w.hi(21)
    cnt = w.hi(12, 4) + 1
    if fetch:
        fl += ".fetch%d" % cnt
    elif cnt > 1:
        fl += ".rpt%d" % cnt
    rng = w.hi(6)
    base = src0(w, 18)
    off = src(w, 1)
    if op == 29:
        d = ("pa" if w.hi(7) else "r") + str(w.lo(21, 7))
        args = [d, "[%s, %s]" % (base, off)]
        if rng:
            args.append("range=" + src(w, 2))
        else:
            unused_src2(w)
        args.append("drc%d" % w.hi(0))
        name = "ld"
    else:
        args = ["[%s, %s]" % (base, off), src(w, 2)]
        name = "st"
        if rng:
            fl += ".range"
    return "%s%s%s%s%s %s" % (pred, name, am, sz, fl, ", ".join(args))


CACHE_OP = (None, "inv", "flush", "flushinv")


def d_phase(w):
    """The forms with w1 22: PHAS, and the control of the caches."""
    form = w.hi(24, 3)
    if form == 0:
        op2 = CACHE_OP[w.hi(12, 2)]
        if op2 is None:
            raise Unknown("cache operation 0 reserved")
        fl = flags(w, [("h", 15, ".global"), ("h", 14, ".alldm")]) + nosched(w, 11)
        return "cache.%s%s #%d, %s, %s" % (op2, fl, w.hi(8, 2), src(w, 1), src(w, 2))
    if form != 2:
        raise Unknown("flow form %d with w1 22 reserved" % form)
    fl = flags(w, [("h", 19, ".end")])  # the phase that this word opens has nothing else
    if not w.hi(18):
        return "phas%s %s, %s" % (fl + nosched(w, 11), src(w, 1), src(w, 2))
    wait, rate = w.hi(8, 3), w.hi(11, 2)
    if wait not in (0, 1, 2, 7) or rate == 3:
        raise Unknown("phase wait %d or rate %d reserved" % (wait, rate))
    if wait:
        fl += ".wait%d" % wait
    if rate:
        fl += ".rate%d" % rate
    fl += flags(w, [("h", 13, ".serial")])
    return "phas%s #0x%x, #%d" % (fl, w.lo(0, w.core.pc_bits), w.hi(0, 8) * 4)


def link_flags(w):
    """What ends a branch or return: a sync, on a core with phases also with an entry (w1 12)."""
    if not w.core.phases:
        return flags(w, [("h", 23, ".syncend")])
    if w.hi(12) and not w.peek_hi(23):
        raise Unknown("sync entry without sync end")
    return flags(w, [("h", 23, ".syncend"), ("h", 12, ".entry"), ("h", 11, ".nosched")])


def d_flow(w):
    if w.core.phases and w.peek_hi(19) and not w.peek_hi(22):
        if w.w0 or w.w1 & ~(1 << 11) != 0xF8080200:
            raise Unknown("flow with w1 19: only the exception barrier has it")
        w.hi(0, 27)
        return "barrier" + nosched(w, 11)
    if w.hi(22):
        if w.core.phases:
            return d_phase(w)
        raise Unknown(f"flow: not an {w.core.name.upper()} form")
    op2 = w.hi(6, 3)
    pred = EPRED[w.hi(24, 3)]
    if op2 == 5:
        fl = flags(
            w,
            [
                ("h", 23, ".syncs"),
                ("h", 18, ".end"),
                ("h", 11, ".nosched"),
                ("l", 0, ".togglefiles"),
            ],
        )
        if w.core.phases:
            fl += flags(w, [("l", 1, ".trigger")])
        return pred + "nop" + fl
    if op2 in (0, 1):
        fl = link_flags(w) + flags(w, [("h", 9, ".link")])
        if w.core.phases:
            if pred == "pn ":
                raise Unknown("branch with a predicate per lane")
            fl += flags(w, [("h", 10, ".monitor")])
        bits = w.core.pc_bits
        t = w.lo(0, bits)
        if op2 == 0:
            return "%sba%s #0x%03x" % (pred, fl, t)
        off = t - (1 << bits) if t & (1 << (bits - 1)) else t
        # PC-relative offset from the branch instruction itself (immediate = target - pc).
        return "%sbr%s %+d  ; -> 0x%04x" % (pred, fl, off, (w.pc + off) & ((1 << bits) - 1))
    if op2 == 2:
        return "%slapc%s" % (pred, link_flags(w))
    if op2 == 3:
        return "%ssetl%s %s" % (pred, nosched(w, 11), src(w, 1))
    if op2 == 4:
        return "%ssavl%s %s" % (pred, nosched(w, 11), dst(w))
    raise Unknown("flow op2 %d reserved" % op2)


MOE_OPS = ("smoa", "smr", "smlsi", "smbo", "imo", "setfc")


def d_moe(w):
    op2 = w.hi(24, 3)
    fl = nosched(w, 18)
    if op2 == 6 and w.core.phases:
        state = w.hi(11, 4)
        if state > 8:
            raise Unknown("moe state %d reserved" % state)
        return "savmoe%s%s %s, #%d" % (flags(w, [("h", 23, ".skipinv")]), fl, dst(w), state)
    if op2 >= len(MOE_OPS):
        raise Unknown("moe op2 %d reserved" % op2)
    if op2 == 3 and w.core.phases:
        fl = flags(w, [("h", 23, ".skipinv")]) + fl
    name = MOE_OPS[op2] + fl
    if w.hi(19):
        if w.core.phases:
            return "%s %s, %s" % (name, src(w, 1), src(w, 2))
        raise Unknown(f"moe register form: not an {w.core.name.upper()} form")
    if op2 == 2:
        parts = []
        for slot, pos, swz in (("d", 24, 3), ("s0", 16, 2), ("s1", 8, 1), ("s2", 0, 0)):
            v = w.lo(pos, 8)
            if w.hi(swz):
                parts.append(
                    "%s=swz(%d,%d,%d,%d)" % (slot, v & 3, v >> 2 & 3, v >> 4 & 3, v >> 6 & 3)
                )
            else:
                parts.append("%s=%+d" % (slot, v - 256 if v & 0x80 else v))
        lim = "lim(t=%d,p=%d,s=%d)" % (w.hi(12, 4) * 4, w.hi(8, 4) * 4, w.hi(4, 4) * 4)
        return "%s %s %s" % (name, ", ".join(parts), lim)
    if op2 == 0:

        def sx(v):
            return v - 1024 if v & 0x200 else v

        dof = w.hi(0, 8) << 2 | w.lo(30, 2)
        am = ("none", "repeat", "clamp", "mirror")
        return "%s d=%+d,s0=%+d,s1=%+d,s2=%+d am=%s,%s,%s,%s" % (
            name,
            sx(dof),
            sx(w.lo(20, 10)),
            sx(w.lo(10, 10)),
            sx(w.lo(0, 10)),
            am[w.hi(14, 2)],
            am[w.hi(12, 2)],
            am[w.hi(10, 2)],
            am[w.hi(8, 2)],
        )
    if op2 in (1, 3):
        s0 = w.hi(0, 4) << 8 | w.lo(24, 8)
        return "%s d=%d, s0=%d, s1=%d, s2=%d" % (
            name,
            w.hi(4, 12),
            s0,
            w.lo(12, 12),
            w.lo(0, 12),
        )
    if op2 == 4:
        # Each IMO increment is a 12-bit two's-complement field whose bits 0-5 hold the signed value;
        # bits 6-11 are explained only when they sign-extend bit 5, otherwise they stay residue.
        def inc(parts):
            """PARTS: (word, pos, n) pieces, low first, 12 bits in all."""
            v, at = 0, 0
            for word, pos, n in parts:
                v |= ((w.w0 if word == "l" else w.w1) >> pos & ((1 << n) - 1)) << at
                at += n
            s = v & 63
            s = s - 64 if s & 32 else s
            ok = (v >> 5) in (0, 0x7F)
            at = 0
            for word, pos, n in parts:
                for b in range(n):
                    if at + b < 6 or ok:
                        if word == "l":
                            w.u0 |= 1 << (pos + b)
                        else:
                            w.u1 |= 1 << (pos + b)
                at += n
            return s

        d = inc([("h", 4, 12)])
        s0 = inc([("l", 24, 8), ("h", 0, 4)])
        return "%s d=%+d, s0=%+d, s1=%+d, s2=%+d" % (
            name,
            d,
            s0,
            inc([("l", 12, 12)]),
            inc([("l", 0, 12)]),
        )
    return "%s efo=%d, col=%d" % (name, w.lo(0), w.lo(8))


EMIT_TGT = ("pix", "mte", "pds", "vcb")


def d_emit(w):
    tgt = EMIT_TGT[w.hi(14, 2)]
    if tgt == "vcb" and not w.core.phases:
        raise Unknown("emit target reserved")
    fl = flags(w, [("h", 18, ".end"), ("l", 21, ".freep")])
    sb = w.lo(22, 6) | w.hi(3, 6) << 6 | w.hi(22, 2) << 12
    side = True
    if tgt in ("mte", "vcb"):
        mc = w.core.mte_forms[w.hi(12, 2)]
        if mc is None or (tgt == "vcb" and (mc == "vtxcut" or w.lo(21))):
            raise Unknown("emit %s control reserved" % tgt)
        tgt += mc
        if w.core.phases:
            fl += flags(w, [("h", 10, ".parts")])
        side = mc == "prim"  # state/vertex emits carry no sideband
    elif tgt == "pds":
        fl += flags(w, [("h", 13, ".tasks"), ("h", 12, ".taske")])
    step = w.hi(0, 2) | (w.hi(9) << 2 if w.core.partition_step > 3 else 0)
    if step > w.core.partition_step:
        raise Unknown("emit partition step %d reserved" % step)
    fl += nosched(w, 11)
    args = ["incp=%d" % step]
    # Print all three sources explicitly (unused slots carry r0 / #0).
    args += [src0(w, 19), src(w, 1), src(w, 2)]
    if side:
        args.append("sb=0x%x" % sb)
    elif sb:
        args.append("sb?=0x%x" % sb)
    return "emit%s%s %s" % (tgt, fl, ", ".join(args))


def d_other(w):
    op2 = w.hi(24, 3)
    if op2 in (0, 1):
        drc = w.hi(0, 2)
        if op2 == 1:
            return "wdf%s drc%d" % (nosched(w, 11), drc)
        path = ("st", "pixelbe", None, None)[w.hi(14, 2)]
        if path is None:
            raise Unknown("idf path reserved")
        return "idf%s drc%d, %s" % (nosched(w, 11), drc, path)
    if op2 == 2:
        if w.core.phases:
            return "setm%s #%d" % (nosched(w, 11), w.lo(0, 4))
        raise Unknown(f"setm: not an {w.core.name.upper()} instruction")
    if op2 == 3:
        return d_emit(w)
    if op2 == 4:
        pred = EPRED[w.hi(9, 3)]
        fl = flags(w, [("h", 23, ".skipinv"), ("h", 22, ".nosched"), ("h", 18, ".end")])
        v = w.lo(0, 21) | w.hi(4, 5) << 21 | w.hi(12, 6) << 26
        return "%slimm%s %s, #0x%08x" % (pred, fl, dst(w), v)
    if op2 == 5:
        mutex = w.lo(4, 4)
        if mutex >= w.core.mutexes:
            have = "one mutex" if w.core.mutexes == 1 else f"{w.core.mutexes} mutexes"
            raise Unknown(f"mutex number > {w.core.mutexes - 1}: {w.core.name.upper()} has {have}")
        name = ("release" if w.lo(0) else "lock") + nosched(w, 11)
        return f"{name} #{mutex}" if w.core.mutexes > 1 else name
    if op2 == 6:
        store = w.hi(19)
        fl = flags(w, [("h", 23, ".skipinv")]) + nosched(w, 11)
        b2, e2 = w.peek_lo(28, 2), w.peek_hi(16)
        if e2 and b2 == 2:
            w.lo(28, 2), w.hi(16)
            a = w.lo(0, 7) | w.lo(14, 7) << 7
            addr = "#%d[0x%03x]" % (a, a * 4)  # dword index * 4 = register byte offset
        else:
            addr = src(w, 2)
        if store:
            return "str%s %s, %s" % (fl, addr, src(w, 1))
        d = ("pa" if w.hi(7) else "r") + str(w.lo(21, 7))
        return "ldr%s %s, %s, drc%d" % (fl, d, addr, w.hi(0, 2))
    if not w.core.phases:
        return "wop #%d" % w.lo(0, 2)
    step = w.lo(0, 3)
    if step > w.core.partition_step:
        raise Unknown("wop partition step %d reserved" % step)
    return "wop%s #%d" % (flags(w, [("l", 3, ".parts")]) + nosched(w, 11), step)


def d_vistest(w):
    op2 = w.hi(24, 3)
    if op2 == 2 or op2 > 3:
        raise Unknown("vistest op2 %d reserved" % op2)
    if op2 == 0:
        # PCOEFF reads END and three sources (no SYNCS); PTOFF source bits stay residue.
        fl = flags(w, [("h", 18, ".end")]) + nosched(w, 11)
        if w.hi(15):
            return "ptoff%s" % fl
        return "pcoeff%s %s, %s, %s" % (fl, src0(w, 19), src(w, 1), src(w, 2))
    fl = flags(w, [("h", 18, ".end"), ("h", 23, ".syncs")]) + nosched(w, 11)
    s0 = src0(w, 19)
    pred = SPRED[w.hi(9, 2)]
    fl += flags(w, [("h", 5, ".twosided"), ("h", 4, ".optdwd")])
    if op2 == 1:  # ATST8
        fl += flags(w, [("h", 22, ".c10"), ("h", 3, ".nofb")])
        pd = ("p%d" % w.hi(7, 2)) if w.hi(6) else "-"
        return "%satst8%s %s, %s, %s, %s, %s" % (
            pred,
            fl,
            dst(w, ext=False),
            pd,
            s0,
            src(w, 1),
            src(w, 2),
        )
    return "%sdepthf%s %s, %s, %s" % (pred, fl, s0, src(w, 1), src(w, 2))


def d_special(w, op):
    cat = w.hi(20, 2)
    return (d_flow, d_moe, d_other, d_vistest)[cat](w)


SOP_SEL = ("zero", "s1", "s2", "s1a", "s2a", "min(s1a,1-s2a)", "s2dx2", None)
SOP_SEL2 = ("zero", "s1", "s2", "s1a", "s2a", "min(s1a,1-s2a)", "zs2-half", None)
SOP_ASEL1 = ("zero", "s1a", "s2a", "s2ax2")
SOP_ASEL2 = ("zero", "s1a", "s2a", "zs2-half")
SOP_OP = ("add", "sub", "min", "max")
SOPWM_SEL = ("zero", "min(s1a,1-s2a)", "s1", "s1a", None, None, "s2", "s2a")


def d_sop(w, op):
    pred = SPRED[w.hi(25, 2)]
    fl = flags(w, [("h", 23, ".skipinv"), ("h", 22, ".nosched"), ("h", 18, ".end")])
    if op == 16:  # repeat - 1 at w1 14:12 on SOP2; SOPWM keeps write mask at w1 14:11
        rc = w.hi(12, 3)
        if rc:
            fl += ".rpt%d" % (rc + 1)
    c1, c2 = ".comp" if w.hi(24) else "", ".comp" if w.hi(15) else ""
    head = [dst(w), src(w, 1), src(w, 2)]
    if op == 16:
        cs1, cs2 = SOP_SEL[w.hi(6, 3)], SOP_SEL2[w.hi(3, 3)]
        if cs1 is None or cs2 is None:
            raise Unknown("sop2 colour select reserved")
        a1 = SOP_ASEL1[w.hi(20, 2)] + (".comp" if w.hi(11) else "")
        a2 = SOP_ASEL2[w.hi(9, 2)] + (".comp" if w.hi(2) else "")
        s1m = ".s1comp" if w.lo(20) else ""
        as1m = ".as1comp" if w.lo(15) else ""
        adm = ".aneg" if w.lo(14) else ""
        return "%ssop2%s%s%s%s %s, %s%s, %s%s, %s / %s, %s, %s" % (
            pred,
            fl,
            s1m,
            as1m,
            adm,
            ", ".join(head),
            cs1,
            c1,
            cs2,
            c2,
            SOP_OP[w.lo(18, 2)],
            a1,
            a2,
            SOP_OP[w.lo(16, 2)],
        )
    s1, s2 = SOPWM_SEL[w.hi(6, 3)], SOPWM_SEL[w.hi(3, 3)]
    if s1 is None or s2 is None:
        raise Unknown("sopwm select reserved")
    return "%ssopwm%s.wm%x %s, %s%s, %s%s, %s, %s" % (
        pred,
        fl,
        w.hi(11, 4),
        ", ".join(head),
        s1,
        c1,
        s2,
        c2,
        SOP_OP[w.hi(20, 2)],
        SOP_OP[w.hi(9, 2)],
    )


NOT_IMPLEMENTED = {
    14: "rlp",
    17: "sop3",
    19: "ima8",
    22: "adif/firv/bilin",
    23: "firh",
    24: "dot3/dot4",
    25: "fpma",
}

DECODERS = {
    0: d_float,
    2: d_float,
    3: d_float,
    4: d_float,
    6: d_float,
    7: d_efo,
    1: d_fscalar,
    5: d_movc,
    8: d_pck,
    9: d_test,
    15: d_test,
    10: d_bitwise,
    11: d_bitwise,
    12: d_bitwise,
    13: d_bitwise,
    16: d_sop,
    18: d_sop,
    20: d_ima16,
    21: d_imae,
    26: d_int32,
    27: d_fdual,
    28: d_smp,
    29: d_ldst,
    30: d_ldst,
    31: d_special,
}


def class_name(w0, w1):
    """A short class key for statistics."""
    op = w1 >> 27
    if op == 31:
        cat = (w1 >> 20) & 3
        if cat == 0:
            return "flow" if not (w1 >> 22) & 1 else "flow/other2"
        sub = (w1 >> 24) & 7
        return ("flow", "moe%d" % sub, "other%d" % sub, "vistest%d" % sub)[cat]
    return {
        0: "farith",
        1: "fscalar",
        2: "fdp",
        3: "fminmax",
        4: "fgrad",
        5: "movc",
        6: "farith16",
        7: "efo",
        8: "pck",
        9: "test",
        10: "andor",
        11: "xor",
        12: "shlrol",
        13: "shrasr",
        14: "rlp",
        15: "testmask",
        16: "sop2",
        17: "sop3",
        18: "sopwm",
        19: "ima8",
        20: "ima16",
        21: "imae",
        22: "adif",
        23: "firh",
        24: "dot34",
        25: "fpma",
        26: "op26",
        27: "op27",
        28: "smp",
        29: "ld",
        30: "st",
    }[op]


def decode(core, w0, w1, pc=0):
    """Returns (status, text, residue): status 'ok', 'residue' or 'unknown'."""
    op = w1 >> 27
    w = Word(core, w0, w1, pc)
    w.hi(27, 5)
    try:
        if op in NOT_IMPLEMENTED:
            raise Unknown("class %s not implemented" % NOT_IMPLEMENTED[op])
        if op in core.absent:
            raise Unknown(f"opcode {op} ({core.absent[op]}) not an {core.name.upper()} class")
        text = DECODERS[op](w, op)
    except Unknown as e:
        return "unknown", "?? %08x %08x  ; %s" % (w0, w1, e), None
    r0, r1 = w0 & ~w.u0 & 0xFFFFFFFF, w1 & ~w.u1 & 0xFFFFFFFF
    if r0 or r1:
        return "residue", "%s  {+w0=%08x,w1=%08x}" % (text, r0, r1), (r0, r1)
    return "ok", text, None


def words(data):
    return [struct.unpack_from("<II", data, i) for i in range(0, len(data) - 7, 8)]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    sgx_isa.add_core_argument(ap)
    ap.add_argument("file")
    ap.add_argument(
        "--base",
        type=lambda s: int(s, 0),
        default=0,
        help="instruction index of the first word in USE code space (default 0)",
    )
    ap.add_argument("--stats", action="store_true", help="print only coverage statistics")
    a = ap.parse_args(argv)
    core = sgx_isa.CORES[a.core]
    data = open(a.file, "rb").read()
    ws = words(data)
    st = collections.Counter()
    unk = collections.Counter()
    res = collections.Counter()
    out = sys.stdout
    for i, (w0, w1) in enumerate(ws):
        pc = a.base + i
        status, text, r = decode(core, w0, w1, pc)
        st[status] += 1
        if status == "unknown":
            unk[class_name(w0, w1)] += 1
        elif status == "residue":
            res[class_name(w0, w1)] += 1
        if not a.stats:
            out.write("%04x +%04x  %08x %08x  %s\n" % (pc, i * 8, w0, w1, text))
    if a.stats:
        n = len(ws)
        out.write(
            "%s words=%d ok=%d residue=%d unknown=%d decoded=%.1f%%\n"
            % (
                a.file,
                n,
                st["ok"],
                st["residue"],
                st["unknown"],
                100.0 * (st["ok"] + st["residue"]) / max(n, 1),
            )
        )
        out.write(
            "  unknown: %s\n" % (", ".join("%s=%d" % kv for kv in unk.most_common()) or "none")
        )
        out.write(
            "  residue: %s\n" % (", ".join("%s=%d" % kv for kv in res.most_common()) or "none")
        )
    if len(data) % 8:
        out.write("; %d trailing bytes not decoded\n" % (len(data) % 8))
    return 0


if __name__ == "__main__":
    sys.exit(main())
