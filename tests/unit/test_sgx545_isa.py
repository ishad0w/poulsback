#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The SGX545 side of the USSE and PDS tools against words written out field by field.

A row gives the fields of the low and the high word as "last:first=value", or a bare number for
one set bit, from the SGX545's field tables (docs/hardware/microkernel-isa.md#sgx545-instructions).
pack() joins them and knows no instruction, so neither tool checks itself. A word in the assembler's
subset must also assemble back.

What has run on a board is in that section. SEEN holds forms that programs written for the chip, our
compiler's among them, contain or that the code which builds such programs writes, with operands of
our own. For those in UNSEEN neither is known, so they need a board test before a driver uses them.
"""

from pathlib import Path
import sys
import unittest

TOOLS = Path(__file__).resolve().parents[2] / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import pds_assemble  # noqa: E402
import usse_assemble  # noqa: E402
import usse_decode  # noqa: E402
from sgx_isa import SGX535, SGX545  # noqa: E402

# Destination r1 and sources r2, r3, r4; the same with the immediate 0 in src2.
REGS = "27:21=1 20:14=2 13:7=3 6:0=4"
TWO = "27:21=1 13:7=3 6:0=4"
ONE = "27:21=1 13:7=3"
IMM0 = "29:28=2 27:21=1 20:14=2 13:7=3"

SEEN = (
    # Floats: bit 21 steps every source of a plain instruction.
    (REGS, "31:27=0 21", "fmad r1, r2, r3, r4"),
    (
        "31:30=2 29:28=3 27:21=5 13:7=6 6:0=7",
        "31:27=0 10:9=3 21 6 3 1:0=1",
        "fsubflr o5, pa6.abs, sa7.neg",
    ),
    # A dot product's count is its lanes; the destination may be in an extension bank.
    ("27:21=8 13:7=9 6:0=10", "31:27=2 13:12=2 21 1:0=2", "fdp.rpt3 pa8, r9, r10"),
    ("27:21=11 13:7=12 6:0=13", "31:27=2 13:12=3 21 19", "fdp.rpt4 sa11, r12, r13"),
    (REGS, "31:27=2 10:9=1 13:12=3 21 19 2", "fddp.rpt4 r1, i1, pa2, r3, r4"),
    (REGS, "31:27=3 21", "fmaxmin r1, r2, r3, r4"),
    (REGS, "31:27=3 10:9=1 21", "fminmax r1, r2, r3, r4"),
    (TWO, "31:27=4 21", "fdsx r1, r3, r4"),
    (TWO, "31:27=4 10:9=1 21", "fdsy r1, r3, r4"),
    (REGS, "31:27=6", "fmad16 r1, r2, r3, r4"),
    (
        "31:30=3 29:28=2 27:21=7 20:14=5",
        "31:27=28 16 13:12=1 11:10=1",
        "smp2d.wm1 r7, r5, sa0, drc0",
    ),
    # Memory: bit 1 bypasses the data cache, bit 19 forces a line fill.
    (
        "31:30=2 29:28=2 27:21=5 20:14=2 13:7=3",
        "31:27=29 21 17 16 1",
        "ldad.bpcache r5, [r2, #3], drc0",
    ),
    (
        "31:30=2 29:28=2 27:21=7 20:14=2 13:7=1",
        "31:27=29 21 19 17 16 7 0",
        "ldad.fcfill pa7, [r2, #1], drc1",
    ),
    ("31:30=2 20:14=2 6:0=6", "31:27=30 21 17 1", "stad.bpcache [r2, #0], r6"),
    (REGS, "31:27=26", "ima32.u r1, r2, r3, r4"),
    (
        "31:30=2 27:21=1 20:14=2 13:7=3 6:0=4",
        "31:27=26 23 17 7 6 5:4=2",
        "ima32.skipinv.u r1, r2, #3, r4.neg, high:i2",
    ),
    # src1 is divided by src2.
    ("29:28=2 27:21=5 13:7=6 6:0=4", "31:27=26 23 20 16", "idiv.skipinv r5, r6, #4, drc0"),
    # Branch targets have 18 bits.
    ("17:0=0x1a2c", "31:27=31", "ba #0x1a2c"),
    ("17:0=0x3fffd", "31:27=31 26:24=2 8:6=1", "p1 br -3  ; -> 0x3fffd"),
    ("17:0=5", "31:27=31 26:24=1 10 8:6=1", "p0 br.monitor +5  ; -> 0x0005"),
    # The word a one-phase program starts with; then a chain, and with bit 19 an empty phase.
    ("17:0=0", "31:27=31 26:24=2 22 18 10:8=7", "phas.wait7 #0x0, #0"),
    ("17:0=0", "31:27=31 26:24=2 22 18 13 10:8=7", "phas.wait7.serial #0x0, #0"),
    ("17:0=0x40", "31:27=31 26:24=2 22 18 10:8=1", "phas.wait1 #0x40, #0"),
    ("17:0=0x40", "31:27=31 26:24=2 22 18 10:8=2", "phas.wait2 #0x40, #0"),
    ("17:0=0x40", "31:27=31 26:24=2 22 18 12:11=1", "phas.rate1 #0x40, #0"),
    ("17:0=0", "31:27=31 26:24=2 22 19 18 10:8=7", "phas.end.wait7 #0x0, #0"),
    (
        "31:30=2 29:28=2",
        "31:27=31 22 17 16 15 13:12=1 9:8=3",
        "cache.inv.global #3, #0, #0",
    ),
    (
        "31:30=2 29:28=2",
        "31:27=31 22 17 16 15 13:12=3 9:8=3",
        "cache.flushinv.global #3, #0, #0",
    ),
    (
        "27:21=9 20:0=0x0bcdef",
        "31:27=31 26:24=4 21:20=2 17:12=0x22 8:4=0x0d",
        "limm r9, #0x89abcdef",
    ),
    # Pixel output: 14 side bits in three pieces.
    (
        "29:28=2 13:7=1",
        "31:27=31 26:24=3 21:20=2 16 8:3=0x20",
        "emitpix incp=0, r0, r1, #0, sb=0x800",
    ),
    (
        "29:28=2 20:14=2 13:7=3 27:22=5",
        "31:27=31 26:24=3 23:22=2 21:20=2 18 16 8:3=8",
        "emitpix.end incp=0, r2, r3, #0, sb=0x2205",
    ),
    # A vertex, a state record and the end of a strip.
    (
        "31:30=2 29:28=2",
        "31:27=31 26:24=3 21:20=2 18 17 16 15:14=3 13:12=1 10",
        "emitvcbvtx.end.parts incp=0, r0, #0, #0",
    ),
    (
        "31:30=2 29:28=2 21",
        "31:27=31 26:24=3 21:20=2 18 17 16 15:14=1 13:12=1 10",
        "emitmtevtx.end.freep.parts incp=0, r0, #0, #0",
    ),
    (
        "31:30=2 29:28=2",
        "31:27=31 26:24=3 21:20=2 17 16 15:14=3",
        "emitvcbst incp=0, r0, #0, #0",
    ),
    (
        "31:30=2 29:28=2 21",
        "31:27=31 26:24=3 21:20=2 18 17 16 15:14=1",
        "emitmtest.end.freep incp=0, r0, #0, #0",
    ),
    (
        "31:30=2 29:28=2",
        "31:27=31 26:24=3 21:20=2 17 16 15:14=1 13:12=3",
        "emitmtevtxcut incp=0, r0, #0, #0",
    ),
    ("2:0=0", "31:27=31 26:24=7 21:20=2", "wop #0"),
    ("3:0=9", "31:27=31 26:24=2 21:20=2", "setm #9"),
    ("0", "31:27=31 26:24=5 21:20=2", "release #0"),
    # Increments; bit 23 is set in the base words of real programs.
    (
        "31:24=1 23:16=2 15:8=3 7:0=0xfc",
        "31:27=31 26:24=2 21:20=1",
        "smlsi d=+1, s0=+2, s1=+3, s2=-4 lim(t=0,p=0,s=0)",
    ),
    (
        "23:12=4 11:0=8",
        "31:27=31 26:24=3 23 21:20=1 15:4=128",
        "smbo.skipinv d=128, s0=0, s1=4, s2=8",
    ),
)

UNSEEN = (
    # Bits 15, 14 and 8 step src0, src1 and src2.
    (REGS, "31:27=0 13:12=1 15 8", "fmad.rpt2.step02 r1, r2, r3, r4"),
    (REGS, "31:27=0 13:12=3", "fmad.rpt4.stepn r1, r2, r3, r4"),
    # Format select: r60 is i0; bit 6 of a number marks F16, which counts halves: 0x41 is r0's high.
    (
        "27:21=59 20:14=0x41 13:7=60 6:0=0x46",
        "31:27=0 10:9=1 22 21 7",
        "fadm.fmtsel r59, r0.f16.hi.abs, i0, r3.f16.lo",
    ),
    (REGS, "31:27=0 10:9=2 21", "fmsa r1, r2, r3, r4"),
    (TWO + " 17:15=5 14", "31:27=2 13:12=2 21", "fdpc.rpt3 r1, cp5, r3, r4"),
    (
        REGS,
        "31:27=2 10:9=2 13:12=3 21 8:6=5 5:3=2",
        "fddpc.rpt4 r1, i0, cp2, cp5, r2, r3, r4",
    ),
    (ONE, "31:27=1 16 21", "fsqrt r1, r3"),
    (ONE, "31:27=1 16 10:9=1 21 7 4:3=2", "fsin r1, r3.f16.ch2"),
    (ONE, "31:27=1 16 10:9=2 15:12=1", "fcos.wm1 r1, r3"),
    # Half floats: src1's choice is split over bits 18 and 13.
    (REGS, "31:27=6 10:9=1 18 22:21=3", "fmad16 r1, r2.ll, r3.hh, r4.f32"),
    (REGS, "31:27=6 14 13 12", "fmad16.rpt2.step1 r1, r2, r3.ll, r4"),
    # Two products and two sums; the predicate is short.
    (
        REGS,
        "31:27=7 21:20=2 19:18=1 17:16=1 10",
        "efo.wi0 r1=a0, i0=a1, i1=a0, a0=m0+s0, a1=i1+i0, m0=s0*s2, m1=s1*s2, r2, r3, r4",
    ),
    (
        REGS,
        "31:27=7 21:20=1 19:18=2 17:16=2 15:14=1",
        "efo r1=i1, i0=m0, i1=m1, a0=m0+i0, a1=i1+m1, m0=s2*s1, m1=s2*s2, r2, r3, r4",
    ),
    (
        REGS,
        "31:27=7 23 15:14=2 11 9",
        "efo.skipinv.nosched.wi1 r1=i0, i0=a0, i1=a1, a0=m0+m1, a1=i1+i0, "
        "m0=s1*s0, m1=s2*s2, r2, r3, r4",
    ),
    (
        "29:28=3 27:21=1 20:14=2 13:7=3 6:0=1",
        "31:27=7 26 25:24=3 22 21:20=3 19:18=3 17:16=3 15:14=3 13:12=2 7 6 4 2",
        "!p0 efo.rpt3 r1=a1, i0=a0, i1=m1, a0=s0-s2, a1=-s1+s2, m0=s1*i0, m1=s2*i1, "
        "sa2, r3.neg, i1",
    ),
    # Packs round: lo 20:19 the direction, lo 18 float to a whole float.
    (
        "29:28=2 27:21=1 20:19=1 18 13:7=3",
        "31:27=8 21 16 11:9=6 8:6=6 5:2=15",
        "pckf32f32.round.down r1.dmf, r3.0",
    ),
    (
        "29:28=2 27:21=1 20:19=2 13:7=3",
        "31:27=8 21 16 11:9=6 8:6=5 5:2=3",
        "pckf16f32.up r1.dm3, r3.0",
    ),
    (
        "29:28=2 27:21=1 20:19=3 18 13:7=3",
        "31:27=8 21 16 11:9=6 8:6=0 5:2=1",
        "pcku8f32.scale.zero r1.dm1, r3.0",
    ),
    # Bit 22 is NOSCHED in tests and bitwise instructions; bit 18 saturates a 16-bit test.
    (
        "19:18=3 17:14=0 13:7=3 6:0=4",
        "31:27=9 22 19 15:12=1 9:8=2 7 3:2=1 1:0=1",
        "and.tne.nosched p1, r3, r4",
    ),
    (
        "19:18=1 17:14=7 13:7=3 6:0=4",
        "31:27=9 19 18 15:12=1 11:10=1 9:8=2 7 3:2=1 1:0=1",
        "isub16.tlt.sat p1, r3, r4",
    ),
    (
        "27:21=1 20 19:18=2 17:14=0 13:7=3 6:0=4",
        "31:27=15 22 15:12=1 9:8=1 7 5:4=0",
        "tm.iadd8.teq.nosched.byte r1, r3, r4",
    ),
    (TWO, "31:27=11 22 21", "xor.nosched r1, r3, r4"),
    # Samples: compare, raw samples, information.
    (
        IMM0 + " 31:30=3",
        "31:27=28 22 21 16 13:12=2 11:10=1 6:5=1 4:3=1 1:0=1",
        "smp2d.rpt3.cmpf32.nosched r1, r2.f16, sa3, drc1",
    ),
    (
        IMM0 + " 31:30=3",
        "31:27=28 16 15:14=1 13:12=1 11:10=2 7",
        "smp3d.wm1.raw pa1, r2, sa3, drc0",
    ),
    (
        REGS + " 31:30=3",
        "31:27=28 15:14=2 13:12=3 11:10=1 9:8=2 6:5=2",
        "smp2dreplace.wm3.cmpf16.info r1, r2, sa3, r4, drc0",
    ),
    ("20:14=2 13:7=3 6:0=4", "31:27=30 22 21 0", "stad.nosched.noread [r2, r3], r4"),
    (IMM0, "31:27=29 21 19 16 1", "ldad.bpcache.fcfill r1, [r2, r3], drc0"),
    # 32-bit integers: bit 15 extends src0's bank, bit 8 negates the product, bit 7 src2.
    (
        "31:30=2 27:21=1 20:14=2 13:7=0x7c 6:0=4",
        "31:27=26 17 15 14:12=2 9 7 2",
        "ima32.rpt3.s r1, sa2, #-4, r4.neg",
    ),
    (
        REGS,
        "31:27=26 11:10=2 8 6 5:4=1",
        "ima32.u r1, r2.neg, r3, r4, cin:i1, high:i1",
    ),
    (TWO, "31:27=26 20 14:12=1 7 1:0=1", "idiv.rpt2 pa1, r3, r4, drc1"),
    # Two operations: the second writes an internal register and reads those or the first's sources.
    (
        REGS,
        "31:27=27 19:18=0 9:6=5 15:14=3 5",
        "fdual fmad r1, r2, r3, r4 + frcp i1, s1",
    ),
    (
        REGS,
        "31:27=27 25:24=1 19:18=1 9:6=15 21 13",
        "p0 fdual mov r1, r2, r3, r4 + mov i2, s0",
    ),
    (
        REGS,
        "31:27=27 26 19:18=2 9:6=13 21 15:14=1 12 4",
        "fdual.rpt2 ima32 r1, r2, r3.neg, r4 + fmul i0, i1, i2",
    ),
    (
        REGS,
        "31:27=27 19:18=1 22 21 15:14=0 13 10 9:6=0 5",
        "fdual.fmtsel mov r1, r2, r3, r4 + fmad i0, s0, i0, s2",
    ),
    # Flow.
    ("31:0=0", "31:27=31 19 11 9", "barrier.nosched"),
    ("17:0=11", "31:27=31 23 12", "ba.syncend.entry #0x00b"),
    ("17:0=0", "31:27=31 8:6=2 23 12 11", "lapc.syncend.entry.nosched"),
    ("13:7=3", "31:27=31 8:6=3 11", "setl.nosched r3"),
    ("27:21=1", "31:27=31 8:6=4 11", "savl.nosched r1"),
    ("1", "31:27=31 8:6=5", "nop.trigger"),
    (
        "13:7=3 6:0=4",
        "31:27=31 22 14 13:12=2 11 9:8=1",
        "cache.flush.alldm.nosched #1, r3, r4",
    ),
    (
        "17:0=0x3ffff",
        "31:27=31 26:24=2 22 18 13 12:11=2 10:8=1 7:0=255",
        "phas.wait1.rate2.serial #0x3ffff, #1020",
    ),
    ("13:7=3 6:0=4", "31:27=31 26:24=2 22 19 11", "phas.end.nosched r3, r4"),
    # Operand increments.
    ("13:7=3 6:0=4", "31:27=31 26:24=1 21:20=1 19 18", "smr.nosched r3, r4"),
    ("27:21=1", "31:27=31 26:24=6 23 21:20=1 18 14:11=5", "savmoe.skipinv.nosched r1, #5"),
    # The rest of opcode 31.
    ("7:4=5", "31:27=31 26:24=5 21:20=2", "lock #5"),
    ("7:4=7 0", "31:27=31 26:24=5 21:20=2 11", "release.nosched #7"),
    ("3 2:0=5", "31:27=31 26:24=7 21:20=2", "wop.parts #5"),
    ("13:7=3 6:0=4", "31:27=31 26:24=6 21:20=2 19 11", "str.nosched r4, r3"),
    (
        "21 13:7=3 6:0=4",
        "31:27=31 26:24=3 21:20=2 18 15:14=1 13:12=3 9 1:0=1",
        "emitmtevtxcut.end.freep incp=5, r0, r3, r4",
    ),
    (
        "20:14=2 13:7=3 6:0=4",
        "31:27=31 26:24=3 21:20=3 11",
        "depthf.nosched r2, r3, r4",
    ),
)

# Words the core has no meaning for, or whose meaning is not settled.
REFUSED = (
    ("two-lane dot product", TWO, "31:27=2 13:12=1 21"),
    ("a source stepped twice", REGS, "31:27=0 21 15"),
    ("scalar operation 7", ONE, "31:27=1 16 10:9=3 21"),
    ("64-bit load", IMM0, "31:27=29 21 16 5:4=3"),
    ("short load", TWO, "31:27=29 22"),
    ("sample mask 0", IMM0, "31:27=28 16 11:10=1"),
    ("compare with C10 coordinates", IMM0, "31:27=28 16 13:12=1 11:10=1 6:5=1 4:3=2"),
    ("high word to i3", REGS, "31:27=26 6 5:4=3"),
    ("32-bit second operation", REGS, "31:27=27 9:6=14"),
    ("half float after a multiply-add", REGS, "31:27=27 9:6=1"),
    ("branch by a predicate per lane", "17:0=2", "31:27=31 26:24=7"),
    ("branch of all instances", "17:0=2", "31:27=31 19"),
    ("32-bit multiply-add with a predicate", REGS, "31:27=26 25"),
    ("divide with a predicate", TWO, "31:27=26 26 20"),
    ("sample with r0 as unused src2", REGS[:-6], "31:27=28 13:12=1 11:10=1"),
    ("load with r0 as unused src2", REGS[:-6], "31:27=29 21"),
    ("F16 half of an internal register", REGS[:-6] + " 6:0=125", "31:27=0 22 21"),
    ("phase wait 3", "17:0=0", "31:27=31 26:24=2 22 18 10:8=3"),
    ("cache operation 0", "13:7=3 6:0=4", "31:27=31 22"),
    ("mutex 8", "7:4=8", "31:27=31 26:24=5 21:20=2"),
    ("partition step 6", "2:0=6", "31:27=31 26:24=7 21:20=2"),
    ("strip end to the vertex cache", TWO, "31:27=31 26:24=3 21:20=2 15:14=3 13:12=3"),
)

REASSEMBLED = 25  # rows in the assembler's subset; it grows with the assembler


def pack(fields):
    word = 0
    for field in fields.split():
        place, _, value = field.partition("=")
        last, _, first = place.partition(":")
        first, value = int(first or last), int(value or "1", 0)
        width = int(last) - first + 1
        mask = (1 << width) - 1 << first
        if value >> width or word & mask:
            raise ValueError(f"field {field} does not fit or overlaps in: {fields}")
        word |= value << first
    return word


class Sgx545Words(unittest.TestCase):
    def test_words_decode(self):
        for low, high, text in SEEN + UNSEEN:
            with self.subTest(text=text):
                self.assertEqual(
                    usse_decode.decode(SGX545, pack(low), pack(high)), ("ok", text, None)
                )

    def test_refused_words(self):
        for what, low, high in REFUSED:
            with self.subTest(what=what):
                status, text, _ = usse_decode.decode(SGX545, pack(low), pack(high))
                self.assertEqual(status, "unknown", text)

    def test_microkernel_subset_assembles_back(self):
        reassembled = 0
        for low, high, text in SEEN + UNSEEN:
            try:
                words = usse_assemble.encode(SGX545, usse_assemble.parse(text))
            except usse_assemble.AssemblyError:
                continue  # outside the assembler's subset
            reassembled += 1
            with self.subTest(text=text):
                self.assertEqual(words, (pack(low), pack(high)))
        self.assertEqual(reassembled, REASSEMBLED)


class CoresDiffer(unittest.TestCase):
    def refuses(self, core, line):
        with self.assertRaises(usse_assemble.AssemblyError, msg=line):
            usse_assemble.assemble(core, line + "\n")

    def test_each_core_refuses_the_others_forms(self):
        for line in (
            "phas.wait7 #0, #0",
            "ba #0x1000",
            "ba.syncend #3",
            "lock #0",
            "wop #4",
            "xor.nosched r1, r3, r4",
            "ldld r1, [r2, #1], drc0",
        ):
            with self.subTest(line=line):
                usse_assemble.assemble(SGX545, line + "\n")
                self.refuses(SGX535, line)
        for line in ("lock", "fmad.wm0 r0, r0, r0, r0"):
            with self.subTest(line=line):
                usse_assemble.assemble(SGX535, line + "\n")
                self.refuses(SGX545, line)

    def test_limits(self):
        for line in ("ba #0x40000", "lock #8", "wop #6", "phas #0, #6", "phas.rate3 #0, #4"):
            self.refuses(SGX545, line)


class PdsData(unittest.TestCase):
    def test_rows_of_two(self):
        source = """
            .data ds0[0] = 1
            .data ds0[1] = 2
            .data ds1[0] = 3
            .data ds1[1] = 4
            .data ds0[2] = 5
            .data ds1[3] = 6
            halt
        """
        data, code = pds_assemble.assemble(SGX545, source)
        self.assertEqual(data, (1, 2, 3, 4, 5, 0, 0, 6))
        self.assertEqual(code, pds_assemble.assemble(SGX535, source)[1])

    def test_only_forms_known_on_the_core(self):
        for line in ("sub ds0[48], ds0[0], ds1[0]", "p2 halt", "nop"):
            with self.subTest(line=line):
                pds_assemble.assemble(SGX535, line)
                with self.assertRaises(pds_assemble.AssemblyError):
                    pds_assemble.assemble(SGX545, line)


if __name__ == "__main__":
    unittest.main()
