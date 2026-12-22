#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Unit tests for the MiniM assembler (tools/mtx_assemble.py) and its encoding table."""

from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import mtx_assemble as mtx  # noqa: E402

BASE = mtx.TEXT_BASE

# Hand-checked encodings, one or more per form: each row was derived bit by bit
# from the Meta HTP MiniM diagram of its form (rev 2.1.235, section 3),
# independently of the table in mtx_decode.py.
#   source text, units (first unit first)
VECTORS = (
    # MOV Dx.r,#I16 core: 0000 I=1 DU Rd imm5 1 SE=0
    ("MOV D0Re0, #0", (0x0802,)),
    ("MOV D1RtP, #31", (0x0E7E,)),
    # ADD/SUB/AND/OR De.e,Dx.r,#I16 core: op I=1 DU Rd imm5 0 0
    ("ADD D0Ar6, D0Ar6, #1", (0x0884,)),
    ("SUB D1Ar1, D1Ar1, #4", (0x1D90,)),
    ("AND D0FrT, D0FrT, #3", (0x2A0C,)),
    ("OR D1.7, D1.7, #16", (0x3FC0,)),
    # ADD/SUB De.r,Dx.r,De.r core: op I=0 DU Rd Rs1 Rs2 0
    ("ADD D0Ar6, D0Ar6, D0.5", (0x009A,)),
    ("SUB D0Re0, D0Re0, D0Ar2", (0x1006,)),
    # MOV De.r,Dx.r core: 0000 0 DU Rd 000 Rs2 1
    ("MOV D0Re0, D0Ar2", (0x0007,)),
    # LSL/LSR core immediate: 0101 I=1 DU Rd imm5 AS=0 SR
    ("LSL D1Re0, D1Re0, #8", (0x5C20,)),
    ("LSR D0FrT, D0FrT, #2", (0x5A09,)),
    # CMP/TST Dx.r,#I16 core: 0111 T I=1 DU Rs imm5 SE=0; CMP Dx.r,De.r: 0111 0 0 DU Rs1 Rs2 0
    ("CMP D1Re0, #0", (0x7600,)),
    ("TST D0FrT, #3", (0x7D06,)),
    ("CMP D0Re0, D0Ar2", (0x7006,)),
    # MOV PC,Ux.r core: 1001 1100 00 Rs 0 BUS (return through D1RtP)
    ("MOV PC, D1RtP", (0x9C22,)),
    ("NOP", (0x93FE,)),
    # RTH: 1001 1100 11 10 1111 (toggles the interrupt level flag)
    ("RTH", (0x9CEF,)),
    # Extended: prefix 11 S=0 0 X16[15:5] H, main as core with X16[4:0]
    ("MOV D0Re0, #0x61", (0xC006, 0x0806)),
    ("MOVT D0Re0, #0xa5a5", (0xCA5B, 0x0816)),
    ("ADD D0Re0, D0Re0, #0xa5a5", (0xCA5A, 0x0814)),
    ("AND D1Re0, D1Re0, #0xff00", (0xCFF0, 0x2C00)),
    ("OR D0Ar4, D0Ar4, #0x8000", (0xC800, 0x3900)),
    ("SUB D0Ar6, D0Ar6, #0x1000", (0xC100, 0x1880)),
    # CMP/TST extended: prefix 11 0 X16[15:5] M=0 H=0, main X16[4:0] in bits 5:1
    ("CMP D1Re0, #0x8100", (0xD020, 0x7600)),
    ("TST D1Ar3, #0x2000", (0xC400, 0x7E80)),
    # Address unit extended: 1000 PM I=1 AU Rd X16[4:0] MOV SE
    ("MOVT A1GbP, #0x8288", (0xC829, 0x8622)),
    ("ADD A1LbP, A1LbP, #0x2000", (0xC200, 0x8680)),
    ("SUB A0StP, A0StP, #8", (0xC000, 0x8C20)),
    ("MOV A0.3, #0x20", (0xC002, 0x8582)),
    # B/Bcc extended at BASE: prefix 11 S19[18:5], main 1001 00 S19[4:0] CC R=0
    ("B 0x80900008", (0xC000, 0x9040)),
    ("BEQ 0x80900000", (0xC000, 0x9002)),
    ("BNE 0x808ffffc", (0xFFFF, 0x93E4)),
    ("BHI 0x80900400", (0xC008, 0x9012)),
    # CALLR extended: prefix 11 S19[18:10] BU Rr, main 1001 1 0 S19[9:0]
    ("CALLR D1RtP, 0x80900120", (0xC014, 0x9848)),
    ("CALLR D1RtP, 0x808ffffc", (0xFFF4, 0x9BFF)),
    # MOV Ux.r,Uy.r extended: prefix 11 Rs[4:2] Rd[4:2] Us Ud (4-bit unit codes, TR = 7),
    # main 1001 1100 1000 Rs[1:0] Rd[1:0] (blocking trigger read and mask/status access).
    ("MOV D0Ar4, TXSTATI", (0xC071, 0x9C8A)),
    ("MOV D0Re0, TXMASKI", (0xC071, 0x9C8C)),
    ("MOV TXMASKI, D0Re0", (0xC017, 0x9C83)),
    ("MOV D1Ar3, TXSTATUS", (0xC002, 0x9C8A)),
    # GETD long: 1011 0111 Rd off[11:7]; 01 off[6:0] BUA BUD L2=1 L1=0 Rb
    ("GETD D1Ar1, [A0StP-#0x10]", (0xB77F, 0x7E74)),
    ("GETD D0Ar4, [D0Re0+#0x0]", (0xB740, 0x402C)),
    # Co-processor 0 port: 64-bit write of {D0FrT, D1Ar5} and read into {D0Ar6, D1Ar3}.
    ("CPWL D0FrT, D1Ar5", (0xB481, 0xC000)),
    ("CPRL D0Ar6, D1Ar3", (0xB201, 0x4420)),
    ("GETD D1Re0, [A1GbP+#0x8]", (0xB700, 0x4114)),
    # SETD long: sub-opcode 0x5 (the reference prints 0x7, GETx's sub-opcode).
    ("SETD [A1LbP+#0xfe0], D0Re0", (0xB507, 0x7C0D)),
    ("SETD [D0Ar6+#0x0], D1Re0", (0xB500, 0x4035)),
)


def assemble_text(body, defines=None):
    with tempfile.TemporaryDirectory(prefix="pb-mtx.") as tmp:
        src = Path(tmp) / "t.s"
        src.write_text(body)
        return mtx.assemble(src, defines)


def one(line, address=BASE):
    """Units of one instruction placed at `address` (pads with NOPs before it)."""
    pad = (address - BASE) // 4
    image = assemble_text(".text\n" + "NOP\n" * pad + line + "\n")
    insn = image.insns[-1]
    return insn.units


def reparse(form, text, address=BASE):
    """Units of `text` assembled with `form` itself (a small immediate written in an
    extended form would otherwise select the short form)."""
    stmt = mtx.Stmt("test", None, text.split()[0], text.partition(" ")[2], text)
    asm = mtx.Assembler()
    fields, _ = asm.parse(form, stmt, final=True)
    return form.encode(asm.finish_fields(form, fields, address, stmt))


def random_fields(form, rng):
    fields = {}
    for name, width in form.widths.items():
        if name in form.fixed:
            continue
        fields[name] = rng.randrange(1 << width)
    # Register numbers must name a register of the selected unit.
    for t in (t.strip() for t in form.operands.split(",")) if form.operands else ():
        parts = t.strip("[]").split("+")[0].split(":")
        if parts[0] == "X" and len(parts) == 3:
            _, uf, rf = parts
            # One side is a core (CT/TR) register: the form exists for those.
            core = uf == "us"
            codes = [c for c, u in mtx.XCODE_UNIT.items() if (u in mtx.CORE_REGS) == core]
            fields[uf] = rng.choice(sorted(codes))
            unit = mtx.XCODE_UNIT[fields[uf]]
            fields[rf] %= len({**mtx.UNIT_REGS, **mtx.CORE_REGS}[unit])
        elif parts[0] in ("D", "A", "U") and len(parts) == 3:
            kind, uf, rf = parts
            unit = mtx.CODE_UNIT[fields[uf]] if kind == "U" else f"{kind}{fields[uf]}"
            fields[rf] %= len(mtx.UNIT_REGS[unit])
    return fields


class EncodingTests(unittest.TestCase):
    def test_hand_checked_vectors(self):
        for text, units in VECTORS:
            with self.subTest(text=text):
                self.assertEqual(one(text), units)
                form, fields = mtx.decode_units(form_kind(units), units)
                self.assertEqual(form.mnemonic, text.split()[0][: len(form.mnemonic)])
                self.assertEqual(one(mtx.format_insn(form, fields, BASE)), units)

    def test_every_form_round_trips(self):
        rng = random.Random(535)
        for form in mtx.FORMS:
            for _ in range(200):
                fields = random_fields(form, rng)
                units = form.encode(fields)
                with self.subTest(form=form.key, units=units):
                    got, back = mtx.decode_units(form.kind, units)
                    self.assertIs(got, form)
                    self.assertEqual(form.encode(back), units)
                    self.assertEqual(reparse(form, mtx.format_insn(form, back, BASE)), units)

    def test_table_has_one_form_per_bit_pattern(self):
        # Two forms of one kind may share no encodable word.
        for a in mtx.FORMS:
            for b in mtx.FORMS:
                if a is b or a.kind != b.kind:
                    continue
                common = all(
                    (va ^ vb) & ma & mb == 0
                    for va, vb, ma, mb in zip(a.value, b.value, a.mask, b.mask)
                )
                if common:
                    shared = set(a.fixed) & set(b.fixed)
                    self.assertTrue(
                        any(a.fixed[k] != b.fixed[k] for k in shared), f"{a.key} overlaps {b.key}"
                    )

    def test_main_units_never_look_like_framing(self):
        # Extended forms only: a long form's second unit is not framed on its own.
        for form in mtx.FORMS:
            if form.kind == mtx._EXT:
                top = (form.value[1] >> 12) & (form.mask[1] >> 12)
                self.assertEqual(form.mask[1] >> 14, 3, form.key)
                self.assertLess(top, 0xB, form.key)

    def test_immediate_form_selection(self):
        self.assertEqual(len(one("MOV D0Re0, #31")), 1)
        self.assertEqual(len(one("MOV D0Re0, #32")), 2)
        self.assertEqual(len(one("CMP D0Re0, #0xffff")), 2)


def form_kind(units):
    top = units[0] >> 12
    return "ext" if top >= 0xC else ("long" if top == 0xB else "short")


class FramingTests(unittest.TestCase):
    def test_frame_kinds(self):
        text = b"".join(u.to_bytes(2, "little") for u in (0x93FE, 0xC006, 0x0806, 0xB507, 0x7C0D))
        self.assertEqual([k for _, k, _ in mtx.frame(text)], ["short", "ext", "long"])
        # A long instruction's second unit may start like a first unit (CPWL).
        text = b"".join(u.to_bytes(2, "little") for u in (0xB481, 0xC000, 0x93FE))
        self.assertEqual([(k, u) for _, k, u in mtx.frame(text)],
                         [("long", (0xB481, 0xC000)), ("short", (0x93FE,))])  # fmt: skip

    def test_frame_refuses_bad_streams(self):
        bad = (
            b"\xfe",  # half a unit
            (0xC006).to_bytes(2, "little"),  # prefix at the end
            b"".join(u.to_bytes(2, "little") for u in (0xC006, 0xC006)),  # prefix + prefix
        )
        for blob in bad:
            with self.subTest(blob=blob.hex()), self.assertRaises(ValueError):
                list(mtx.frame(blob))

    def test_unknown_units_decode_to_none(self):
        # 0xA000 is a MiniM core GETD/SETD [A0.r+#S3] form, outside our subset.
        self.assertEqual(mtx.decode_units("short", (0xA000,)), (None, None))
        decoded = mtx.decode((0xA000).to_bytes(2, "little"))
        self.assertIsNone(decoded[0][2])


class RefusalTests(unittest.TestCase):
    def test_coprocessor_forms_take_only_their_fixed_registers(self):
        for text in ("CPWL D0Re0, D1Ar5", "CPWL D1Ar5, D0FrT", "CPRL D0Ar6, D1Ar1", "CPRL D0Ar6"):
            with self.subTest(text=text), self.assertRaises(mtx.AssemblyError):
                one(text)

    def refused(self, body, needle):
        with self.assertRaises(mtx.AssemblyError) as ctx:
            assemble_text(body)
        self.assertIn(needle, str(ctx.exception))

    def test_out_of_range_immediates(self):
        self.refused(".text\nMOV D0Re0, #0x10000\n", "out of range")
        self.refused(".text\nCMP D0Re0, #-1\n", "out of range")
        self.refused(".text\nLSL D0Re0, D0Re0, #32\n", "out of range")

    def test_out_of_range_memory_offsets(self):
        self.refused(".text\nGETD D0Re0, [A1GbP+#0x2000]\n", "out of range")
        self.refused(".text\nGETD D0Re0, [A1GbP-#0x2004]\n", "out of range")
        self.refused(".text\nSETD [A1GbP+#2], D0Re0\n", "word multiple")
        assemble_text(".text\nGETD D0Re0, [A1GbP+#0x1ffc]\nGETD D0Re0, [A1GbP-#0x2000]\n")

    def test_out_of_range_branches(self):
        # 2^18 units forward is one past the extended displacement.
        far = 1 << 18
        self.refused(f".text\nB {BASE + 4 * far:#x}\n", "out of range")
        assemble_text(f".text\nB {BASE + 4 * (far - 1):#x}\n")
        self.refused(".text\nB 0x80900002\n", "not an instruction address")

    def test_unsupported_forms(self):
        for line in (
            "GETW D0Re0, [A1GbP+#4]",  # other widths
            "MOV D0Re0, A0StP",  # unit to unit
            "ADD D0Re0, D1Re0, #1",  # untied source
            "ADD D0Re0, D0Ar2, D1Re0",  # mixed units
            "SWITCH #0xC3020E",  # traps
            "GETD D0Re0, [A1.2+#4]",  # long-form bases are registers 0 and 1
            "MOV PC, CT.0",
        ):
            with self.subTest(line=line):
                self.refused(f".text\n{line}\n", "not a supported instruction form")

    def test_instructions_only_in_text(self):
        self.refused(".data_base 0x82882c00\n.data\nNOP\n", "outside .text")
        self.refused(".text\n.word 1\n", ".word only in .data")


class SourceTests(unittest.TestCase):
    def test_directives(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx.") as tmp:
            Path(tmp, "inc.s").write_text(
                ".equ TWO, 2\n.macro BUMP reg, n\n    ADD \\reg, \\reg, #\\n\nloop\\@:\n.endm\n"
            )
            Path(tmp, "defs.h").write_text(
                "/* comment */\n#define REG_A 0x0010U\n#define REG_B (REG_A | 0x4u)\n"
                "#define OFF(base) ((base) - 0x10U)\n#define NAME \"text\"\n"
            )
            src = Path(tmp, "main.s")
            src.write_text(
                '.include "inc.s"\n.include "inc.s"\n.cdefs "defs.h"\n.reg ARG, D0Ar2\n'
                ".data_base 0x82882c00\n.text\n"
                "first:\n    BUMP ARG, TWO\n    BUMP ARG, OFF(0x20)\n"
                ".Lagain:\n    B .Lagain\n"
                "second:\n.Lagain:\n    B .Lagain\n"
                ".if REG_B == 0x14\n    MOV D0Re0, #1\n.else\n    MOV D0Re0, #2\n.endif\n"
                "    MOV D0Re0, #HI(value) + LO(value)\n"
                ".data\nvalue: .word 0x00030004, first\n.align 8\nlast: .space 8\n"
                '.assert last == value + 8, "layout"\n'
            )
            image = mtx.assemble(src)
        self.assertEqual(image.symbols["first"], ("text", BASE))
        self.assertEqual(image.symbols["value"], ("data", 0x82882C00))
        self.assertEqual(image.symbols["last"], ("data", 0x82882C08))
        self.assertEqual(
            image.data[:8], (0x00030004).to_bytes(4, "little") + BASE.to_bytes(4, "little")
        )
        lines = [mtx.format_insn(i.form, i.fields, i.address) for i in image.insns]
        self.assertEqual(lines[0], "ADD D0Ar2, D0Ar2, #0x2")
        self.assertEqual(lines[1], "ADD D0Ar2, D0Ar2, #0x10")
        # Each function has its own .Lagain.
        self.assertEqual(lines[2], f"B {image.insns[2].address:#010x}")
        self.assertEqual(lines[3], f"B {image.insns[3].address:#010x}")
        self.assertEqual(lines[4], "MOV D0Re0, #0x1")
        self.assertEqual(lines[5], "MOV D0Re0, #0xae88")  # HI + LO of the data label

    def test_assert_and_errors(self):
        with self.assertRaises(mtx.AssemblyError):
            assemble_text('.assert 1 == 2, "never"\n')
        with self.assertRaises(mtx.AssemblyError):
            assemble_text(".text\nB nowhere\n")
        with self.assertRaises(mtx.AssemblyError):
            assemble_text(".equ A, 1\n.equ A, 2\n")
        with self.assertRaises(mtx.AssemblyError):
            assemble_text(".if UNDEFINED\n.endif\n")
        with self.assertRaises(mtx.AssemblyError):
            assemble_text(".macro M\n")

    def test_map_lists_symbols_and_listing(self):
        image = assemble_text(".text\nentry:\n    NOP\nnext:\n.Linner:\n    B .Linner\n")
        text = image.map_text()
        self.assertIn(f"{BASE:08x} text entry", text)
        self.assertIn(f"{BASE + 4:08x}  c000 9000  B {BASE + 4:#010x}", text)
        self.assertEqual(image.function_at(BASE + 4), "next")
        self.assertEqual([n for _, n in image.functions()], ["entry", "next"])
        self.assertEqual(image.text_words(), [0x93FE | 0xC000 << 16, 0x9000 | mtx.NOP_UNIT << 16])

    def test_command_line(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx.") as tmp:
            src = Path(tmp, "t.s")
            src.write_text(".text\nMOV D0Re0, #VALUE\n")
            res = subprocess.run(
                [sys.executable, "-I", "-B", str(TOOLS / "mtx_assemble.py"), str(src),
                 "--text", f"{tmp}/t.bin", "--data", f"{tmp}/d.bin", "--map", f"{tmp}/m.txt", "-D", "VALUE=5"],
                capture_output=True, text=True, check=False,
            )  # fmt: skip
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(Path(tmp, "t.bin").read_bytes(), (0x0816).to_bytes(2, "little"))
            self.assertIn("MOV D0Re0, #0x5", Path(tmp, "m.txt").read_text())


if __name__ == "__main__":
    unittest.main()
