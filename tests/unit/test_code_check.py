#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The kernel's shader code check (kernel/memory/poulsback_code_check.c) against the decoder.

Random and mutated special instructions, random words of every other opcode and the encoder's case
table go through both. An accepted word must decode to an allowed form with no unexplained bit in
its high word, an allowed form must be accepted, and "unknown" among the special instructions counts
as refused. That is SGX535's instruction set. SGX545's rules are narrower than its decoder, so there
an accepted word must be one the decoder reads in full, and of a form on a list written here; the
rules themselves have their rows in tests/kernel/test_poulsback_code_check.c.
"""

import collections
import ctypes
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import usse_decode  # noqa: E402
from sgx_isa import SGX535, SGX545  # noqa: E402

CHECK = ROOT / "kernel/memory/poulsback_code_check.c"
CASES = ROOT / "tests/unit/sgx535_use_encode_cases.inc"
ROW = re.compile(r"^\{OP\(.*\), (0x[0-9a-f]{8}), (0x[0-9a-f]{8}), \"", re.MULTILINE)
SPECIAL = 31
LOAD_STORE = (29, 30)
ALLOWED = {"ba", "br", "nop", "idf", "wdf", "limm", "emitpix", "emitmtest", "emitmtevtx", "pcoeff"}
ALLOWED |= {"ptoff", "atst8", "depthf"}
# One high word of each allowed form, for the mutations.
FORMS = (0xF8000000, 0xF8000040, 0xF8000140, 0xF8200000, 0xF8204000, 0xF9200000, 0xFC200000)
FORMS += (0xFB200000, 0xFB204000, 0xFB205000, 0xF8300000, 0xF8308000, 0xF9300000, 0xFB300000)
# atst8's predicate number, which the word ignores without its predicate bit 6.
ATST8_UNUSED = 0x180
RANDOM_WORDS = 60000
# One word pair of each special form that SGX545 allows, and the decoder's names of these forms.
FORMS_545 = [(0, high) for high in FORMS if high not in (0xFB204000, 0xFB205000)]
FORMS_545 += [(0xA0000000, high) for high in (0xFB234000, 0xFB235000, 0xFB23C000, 0xFB23D000)]
FORMS_545 += [(0, high) for high in (0xFF200000, 0xFA440000, 0xFA440200, 0xFA440700)]
ALLOWED_545 = ALLOWED | {"wop", "phas", "emitvcbst", "emitvcbvtx"}
VISIBILITY = {"pcoeff", "ptoff", "atst8", "depthf"}  # their low words are free


def form(low, high, core=SGX535):
    """The special instruction's mnemonic; "unknown", a link form or unexplained high bits differ."""
    status, text, rest = usse_decode.decode(core, low, high, 0)
    if status == "unknown":
        return "unknown"
    name = re.sub(r"^!?(p[0-9n]|pn?) ", "", text).split(" ")[0]
    if ".link" in name:
        return "link"
    name = name.split(".")[0]
    reserved = rest[1] if status == "residue" else 0
    if name == "atst8":
        reserved &= ~ATST8_UNUSED
    # A state or vertex emit has no sideband: the decoder marks one, whose bits from 6 up are the
    # high word's.
    sideband = re.search(r"sb\?=0x([0-9a-f]+)", text)
    if sideband and int(sideband[1], 16) >> 6:
        reserved = True
    return name if not reserved else name + " with reserved bits"


def reserved_mode(low, high):
    """Whether the decoder rejects a load's or store's address mode, size or increment."""
    text = usse_decode.decode(SGX535, low, high, 0)[1]
    return "amode/size/imode reserved" in text


class CodeCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        library = Path(cls.build.name) / "check.so"
        subprocess.run(
            [
                "cc",
                "-shared",
                "-fPIC",
                "-O1",
                "-I" + str(ROOT / "kernel/source"),
                "-o",
                str(library),
                str(CHECK),
            ],
            check=True,
        )
        module = ctypes.CDLL(str(library))
        cls.check = module.poulsback_code_check
        cls.check.restype = ctypes.c_uint32
        cls.sgx535, cls.sgx545 = (
            ctypes.byref(ctypes.c_uint32.in_dll(module, "poulsback_code_" + core))
            for core in ("sgx535", "sgx545")
        )

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def accepts(self, low, high, rules=None):
        return self.check(rules or self.sgx535, (ctypes.c_uint32 * 2)(low, high), 1, 0, 512) == 1

    def test_special_instructions(self):
        rng = random.Random(535)
        accepted = collections.Counter()
        for n in range(RANDOM_WORDS):
            high = SPECIAL << 27 | rng.getrandbits(27)
            if n % 2:  # a form with few bits changed
                flips = rng.getrandbits(27)
                for _ in range(3):
                    flips &= rng.getrandbits(27)
                high = rng.choice(FORMS) ^ flips
            low = rng.getrandbits(32) & (rng.getrandbits(32) if n % 4 else 0)
            if high >> 27 != SPECIAL:
                continue
            name = form(low, high)
            with self.subTest(word=f"{low:08x} {high:08x}", form=name):
                self.assertEqual(self.accepts(low, high), name in ALLOWED)
            accepted[name] += name in ALLOWED
        self.assertEqual({n for n, count in accepted.items() if count}, ALLOWED)

    def test_every_single_bit_of_each_form(self):
        for value in FORMS:
            self.assertTrue(self.accepts(0, value), f"{value:08x}")
            for bit in range(27):
                high = value ^ 1 << bit
                with self.subTest(word=f"{high:08x}"):
                    self.assertEqual(self.accepts(0, high), form(0, high) in ALLOWED)

    def test_other_opcodes(self):
        rng = random.Random(536)
        for opcode in range(SPECIAL):
            for _ in range(200):
                low, high = rng.getrandbits(32), opcode << 27 | rng.getrandbits(27)
                refused = opcode in (26, 27) or (opcode in LOAD_STORE and reserved_mode(low, high))
                self.assertEqual(self.accepts(low, high), not refused, f"{high:08x}")

    def test_sgx545_special_instructions(self):
        rng = random.Random(545)
        accepted = collections.Counter()
        for low, high in FORMS_545:
            self.assertTrue(self.accepts(low, high, self.sgx545), f"{low:08x} {high:08x}")
        for _ in range(RANDOM_WORDS):
            low, high = rng.choice(FORMS_545)
            for _ in range(rng.randrange(4)):
                low ^= 1 << rng.randrange(32)
            for _ in range(rng.randrange(4)):
                high ^= 1 << rng.randrange(27)
            if not self.accepts(low, high, self.sgx545):
                continue
            name = form(low, high, SGX545)
            text, rest = usse_decode.decode(SGX545, low, high, 0)[1:]
            with self.subTest(word=f"{low:08x} {high:08x}", text=text):
                self.assertIn(name, ALLOWED_545)
                self.assertNotRegex(text, r"\.(monitor|trigger|entry)\b")
                self.assertTrue(name in VISIBILITY or not rest or not rest[0])
            accepted[name] += 1
        self.assertEqual(set(accepted), ALLOWED_545)

    def test_sgx545_opcodes(self):
        """Of the other opcodes 26 is its own, 27 stays closed, and no word of 0 to 25 is refused
        but for a special operand."""
        rng = random.Random(546)
        for opcode in range(SPECIAL):
            for _ in range(200):
                low, high = rng.getrandbits(32), opcode << 27 | rng.getrandbits(27)
                took = self.accepts(low, high, self.sgx545)
                if opcode < 26:
                    no_special = low & 0xAFFFFFFF, high & ~0x80000
                    self.assertTrue(self.accepts(*no_special, self.sgx545), f"{high:08x}")
                elif took:
                    self.assertNotEqual(opcode, 27)
                    status = usse_decode.decode(SGX545, low, high, 0)[0]
                    # a store's unused destination may hold anything
                    self.assertTrue(status != "residue" or opcode == 30, f"{low:08x} {high:08x}")

    def test_load_store_modes(self):
        """Every address mode, size and increment of a load and a store."""
        for opcode in LOAD_STORE:
            allowed = 0
            for mode in range(64):
                high = opcode << 27 | (mode >> 4) << 10 | (mode >> 2 & 3) << 8 | (mode & 3) << 4
                self.assertEqual(self.accepts(0, high), not reserved_mode(0, high), f"{high:08x}")
                allowed += self.accepts(0, high)
            self.assertEqual(allowed, 27)

    def test_encoder_cases(self):
        rows = ROW.findall(CASES.read_text())
        self.assertGreater(len(rows), 90)
        for low, high in rows:
            self.assertTrue(self.accepts(int(low, 16), int(high, 16)), f"{low} {high}")


if __name__ == "__main__":
    unittest.main()
