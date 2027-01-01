#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The compiler's USSE encoder cases against the project's decoder and assembler.

tests/unit/sgx535_use_encode_cases.inc holds {instruction fields, word 0, word 1, text}
rows; test_sgx535_use_encode.c checks that the compiler's encoder writes those words.
Here the words go through tools/usse_decode.py, which must decode every row
without unexplained bits and print exactly these fields of the row: mnemonic
(TEST's ALU, SMP's dimension and LOD mode, FDP or FDPC), predicate, the skipinv,
end, nosched, sync and scale flags, repeat, TEST's and MOVC's condition, SOPWM's write mask,
PCK's byte mask, UNPCK's lane, the F16 forms' byte offsets, the operand list in order (TEST's predicate
destination included), the LIMM and branch immediates, the dependency counter
and the FDPC clip plane. Not compared: SOP colour/alpha selectors, modifiers and
operations, the generic write mask, inversion and pdsten. A decoded line in the
microkernel subset must assemble back to the same words through
tools/usse_assemble.py. The text column is not used.
"""

from pathlib import Path
import re
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import usse_assemble  # noqa: E402
import usse_decode  # noqa: E402
from sgx_isa import SGX535  # noqa: E402

CASES = ROOT / "tests/unit/sgx535_use_encode_cases.inc"
ROW = re.compile(r"^\{(OP\(.*\)), (0x[0-9a-f]{8}), (0x[0-9a-f]{8}), \"", re.MULTILINE)
OPERAND = re.compile(r"(NEG|ABS)\((\w+), (\d+)\)|(\w+)\((\w+)\)|NONE")
BANK = {"R": "r", "O": "o", "PA": "pa", "SA": "sa", "C": "c", "G": "g", "IMM": "#"}
OPERAND_TEXT = re.compile(r"~?(r|o|pa|sa|c|g|p|#)(0x[0-9a-f]+|\d+)((?:\.\w+)*)$")
PACKS = ("PCKU8F32", "UNPCKF32U8", "PCKU8F16", "UNPCKF16U8")
# The encoder's opcode names and the decoder's mnemonics where they differ.
MNEMONIC = {"FFRC": "fsubflr", "EMITST": "emitmtest", "EMITVTX": "emitmtevtx"}
SMP_DIM = ("1d", "2d", "3d")
SMP_LOD = ("", "bias", "replace", "grad")
CASE_COUNT = 106
REASSEMBLED = 32  # rows in the microkernel assembler's subset; it grows with the assembler


def operands(text):
    """'{NONE, NEG(R, 2), PA(3)}' -> [None, ('r', 2, '.neg'), ('pa', 3, '')]."""
    result = []
    for m in OPERAND.finditer(text):
        if m[0] == "NONE":
            result.append(None)
        elif m[1]:
            result.append((BANK[m[2]], int(m[3]), "." + m[1].lower()))
        else:
            result.append((BANK[m[4]], int(m[5], 0), ""))
    return result


def fields(op):
    """'OP(NAME, .a = 1, .dst = R(1), .src = {...})' -> {'name': ..., 'a': 1, 'dst': ..., 'src': [...]}."""
    m = re.fullmatch(r"OP\((\w+)(.*)\)", op)
    result = {"name": m[1], "src": []}
    rest = m[2]
    src = re.search(r"\.src = \{([^}]*)\}", rest)
    if src:
        result["src"] = operands(src[1])
        rest = rest.replace(src[0], "")
    for key, value in re.findall(r"\.(\w+) = ([^,]+(?:\([^)]*\))?)", rest):
        value = value.strip()
        # Outside .src an operand field is a plain BANK(n): NEG(R, n) would split at its comma.
        if "(" in value and not re.fullmatch(r"\w+\(\w+\)", value):
            raise ValueError(f"unsupported operand field .{key} = {value}")
        result[key] = (
            operands(value)[0]
            if "(" in value
            else value
            if value.startswith("SGX535")
            else int(value, 0)
        )
    return result


def rows():
    return [(fields(op), int(w0, 16), int(w1, 16)) for op, w0, w1 in ROW.findall(CASES.read_text())]


def split(text):
    """A decoded line -> (predicate, mnemonic, modifiers, operand tokens); the comment is dropped."""
    text = text.split(";", 1)[0].strip()
    pred = re.match(r"(!?p\d|pn) ", text)
    if pred:
        text = text[pred.end() :]
    head, _, tail = text.partition(" ")
    mnemonic, *mods = head.split(".")
    tokens = [t.strip() for t in re.split(r",|/", tail) if t.strip()]
    return pred[1] if pred else "", mnemonic, mods, tokens


def parsed(tokens):
    """Operand tokens -> (bank, value, modifiers) tuples, skipping non-register tokens."""
    result = []
    for token in tokens:
        m = OPERAND_TEXT.match(token)
        if m:
            result.append((m[1], int(m[2], 0), m[3]))
    return result


class EncodeCasesDecode(unittest.TestCase):
    def setUp(self):
        self.rows = rows()

    def test_every_case_is_read(self):
        self.assertEqual(len(self.rows), CASE_COUNT)

    def test_cases_decode_without_unexplained_bits(self):
        for f, w0, w1 in self.rows:
            with self.subTest(op=f["name"], words=f"{w0:08x} {w1:08x}"):
                status, text, residue = usse_decode.decode(SGX535, w0, w1)
                self.assertEqual((status, residue), ("ok", None), text)

    def test_bits_the_text_omits_are_residue(self):
        # IMAE w1 bit 15 without cin/cout, and an idx destination number past bits 0-1.
        status, text, _ = usse_decode.decode(SGX535, 0xAE600812, 0xA8008000)
        self.assertNotEqual(status, "ok", text)
        status, text, _ = usse_decode.decode(SGX535, 0x00A06800, 0xFC280022)
        self.assertIn("idxl?5", text)

    def expected_mnemonic(self, f):
        name = f["name"]
        if name == "TEST":
            return f["alu"].rsplit("_", 1)[1].lower()
        if name == "SMP":
            return "smp" + SMP_DIM[f.get("cdim", 0)] + SMP_LOD[f.get("lodm", 0)]
        if name == "FDP" and f.get("clip_plane"):
            return "fdpc"
        return MNEMONIC.get(name, name.lower())

    def test_decoded_fields_match_the_case(self):
        for f, w0, w1 in self.rows:
            with self.subTest(op=f["name"], words=f"{w0:08x} {w1:08x}"):
                _, text, _ = usse_decode.decode(SGX535, w0, w1)
                pred, mnemonic, mods, tokens = split(text)
                self.assertEqual(mnemonic, self.expected_mnemonic(f), text)
                table = usse_decode.SPRED if f["name"] == "ATST8" else usse_decode.EPRED
                self.assertEqual(pred, table[f.get("pred", 0)].strip(), text)
                for flag in ("skipinv", "end", "nosched"):
                    self.assertEqual(flag in mods, bool(f.get(flag)), f"{flag}: {text}")
                sync = "syncend" if f["name"] == "BR" else "syncs"
                self.assertEqual(sync in mods, bool(f.get("syncs")), text)
                repeat = [m for m in mods if m.startswith("rpt")]
                self.assertEqual(
                    repeat, [f"rpt{f['repeat']}"] if f.get("repeat", 1) > 1 else [], text
                )
                if f["name"] in PACKS:
                    self.assertEqual("scale" in mods, bool(f.get("scale")), text)
                if f["name"] in ("PCKU8F16", "UNPCKF16U8"):
                    self.assertTrue(tokens[1].endswith(f".{f.get('lane1', 0)}"), text)
                    self.assertTrue(tokens[2].endswith(f".{f.get('lane2', 0)}"), text)
                if f["name"] == "UNPCKF32U8":
                    self.assertTrue(tokens[1].endswith(f".{f['mask']}"), text)
                if f["name"] == "TEST":
                    self.assertIn("t" + f["test"].rsplit("_", 1)[1].lower(), mods, text)
                if f["name"] == "MOVC":
                    self.assertEqual(
                        mods[:2], ["f32", f["test"].rsplit("_", 1)[1].lower() + "0"], text
                    )
                if f["name"] == "SOPWM":
                    self.assertIn(f"wm{f['mask']:x}", mods, text)
                if f["name"] in ("PCKU8F32", "PCKU8F16", "UNPCKF16U8"):
                    self.assertTrue(tokens[0].endswith(f".dm{f['mask']:x}"), text)
                self.check_operands(f, tokens, text)

    def check_operands(self, f, tokens, text):
        name = f["name"]
        want = [f["dst"]] if f.get("dst") else []
        if name == "TEST":
            want.append(("p", f["pdst"], ""))
        sources = [s for s in f["src"] if s]
        if name in PACKS:
            # A source's byte or lane selector is printed as a suffix; an immediate 0 is the absent second source.
            sources = [(bank, n, "") for bank, n, _ in sources if bank != "#"]
            have = [(bank, n, "") for bank, n, _ in parsed(tokens)]
            want = [(bank, n, "") for bank, n, _ in want]
        else:
            have = parsed(tokens)
        want += sources
        if name in ("LIMM", "BA"):
            want.append(("#", f["immediate"], ""))
        if name in ("EMITST", "EMITVTX"):  # fixed sources but for the state record's dwords
            want = [("r", 0, ""), ("#", f.get("immediate", 0), ""), ("#", 0, "")]
        self.assertEqual(want, have, text)
        if "drc" in f or name in ("SMP", "WDF", "IDF"):
            self.assertIn(f"drc{f.get('drc', 0)}", tokens, text)
        if f.get("clip_plane"):
            self.assertIn(f"cp{f['clip_plane'] - 1}", tokens, text)
        if name == "BR":
            offset = f["immediate"] - (1 << 12) if f["immediate"] >> 11 else f["immediate"]
            self.assertEqual(tokens[0], f"{offset:+d}", text)

    def test_microkernel_subset_assembles_back(self):
        reassembled = 0
        for f, w0, w1 in self.rows:
            _, text, _ = usse_decode.decode(SGX535, w0, w1)
            try:
                data = usse_assemble.assemble(SGX535, text + "\n")
            except usse_assemble.AssemblyError:
                continue  # outside the microkernel subset the assembler implements
            reassembled += 1
            with self.subTest(op=f["name"], text=text):
                self.assertEqual(struct.unpack("<II", data), (w0, w1))
        self.assertEqual(reassembled, REASSEMBLED)


class StoreWordDecodes(unittest.TestCase):
    """sgx535_use_store_word's words (the sequence rows of test_sgx535_use_encode.c) through the
    decoder: ST with the absolute address mode, an SA base and offset #0, no residue."""

    def test_store_words(self):
        for w0, w1, text in (
            (0x80014003, 0xF0AE0004, "stad.skipinv.bpcache [sa5, #0], r3"),
            (0x801FC05A, 0xF0AE0004, "stad.skipinv.bpcache [sa127, #0], r90"),
        ):
            with self.subTest(words=f"{w0:08x} {w1:08x}"):
                status, decoded, residue = usse_decode.decode(SGX535, w0, w1)
                self.assertEqual((status, decoded, residue), ("ok", text, None))


if __name__ == "__main__":
    unittest.main()
