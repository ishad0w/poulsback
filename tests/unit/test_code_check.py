#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The kernel's shader code check (kernel/memory/poulsback_code_check.c) against the decoder.

Random and mutated special instructions, random words of every other opcode and the encoder's case
table go through both. An accepted word must decode to an allowed form with no unexplained bit in
its high word, an allowed form must be accepted, and "unknown" among the special instructions counts
as refused.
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

import usse535_decode  # noqa: E402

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


def form(low, high):
    """The special instruction's mnemonic; "unknown", a link form or unexplained high bits differ."""
    status, text, rest = usse535_decode.decode(low, high, 0)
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
    text = usse535_decode.decode(low, high, 0)[1]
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
        cls.check = ctypes.CDLL(str(library)).poulsback_code_check
        cls.check.restype = ctypes.c_uint32

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def accepts(self, low, high):
        return self.check((ctypes.c_uint32 * 2)(low, high), 1) == 1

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
