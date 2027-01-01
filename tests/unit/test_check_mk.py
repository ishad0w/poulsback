#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Unit tests for the USSE microkernel assembler, decoder, and manifest checker."""

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

spec = importlib.util.spec_from_file_location("check_mk", TOOLS / "check-mk.py")
check_mk = importlib.util.module_from_spec(spec)
sys.modules["check_mk"] = check_mk
spec.loader.exec_module(check_mk)


class CheckMkTests(unittest.TestCase):
    def test_manifest_matches_assembled_sources(self):
        self.assertEqual(check_mk.check(), 12)

    def test_image_header_rejects_drift(self):
        with tempfile.TemporaryDirectory(prefix="pb-mk-hdr.") as tmp:
            bad = Path(tmp) / "poulsback_mk_image.h"
            bad.write_text("/* drifted */\n")
            with self.assertRaises(ValueError):
                check_mk.check(header_path=bad)

    def test_manifest_rejects_tampered_digest(self):
        doc = json.loads(check_mk.MANIFEST.read_text())
        doc["artifacts"]["resident-main.use"]["sha256"] = "0" * 64
        with tempfile.TemporaryDirectory(prefix="pb-mk-test.") as tmp:
            bad = Path(tmp) / "manifest.json"
            bad.write_text(json.dumps(doc))
            with self.assertRaises(ValueError):
                check_mk.check(manifest_path=bad)

    def test_scratch_words_must_be_the_struct(self):
        source = (check_mk.MK_DIR / "resident-main.use").read_text()
        header = check_mk.RING_HEADER.read_text()
        check_mk.check_scratch_words(source, header)
        for text, old, new in (
            ("source", "#9 ta3d_jobs", "#10 ta3d_jobs"),
            ("source", "#50..#65 chain_q", "#50..#64 chain_q"),
            ("source", "#77 chain_run_flags", ""),
            ("header", "poulsback_mk_u32 twod_q[16];", "poulsback_mk_u32 twod_q[12];"),
            ("header", "poulsback_mk_u32 chain_late;", "poulsback_mk_u32 chain_later;"),
        ):
            texts = {"source": source, "header": header}
            texts[text] = texts[text].replace(old, new, 1)
            self.assertNotEqual(texts, {"source": source, "header": header})
            with self.subTest(old=old), self.assertRaisesRegex(ValueError, "scratch page words"):
                check_mk.check_scratch_words(**texts)
        last = header.index("};", header.index("struct poulsback_mk_scratch_page {"))
        for field in (
            "u32 other;",
            "poulsback_mk_u64 wide;",
            "poulsback_mk_u32 a, b;",
            "poulsback_mk_u32 more[POULSBACK_MK_BUF_SLOTS];",
        ):
            changed = f"{header[:last]}\t{field}\n{header[last:]}"
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, "not a u32"):
                check_mk.check_scratch_words(source, changed)

    def test_two_branches_in_an_instruction_pair_are_refused(self):
        apart = "br end\nnop\n!p0 br end\nnop\nnop\nbr end\nbr end\nnop\nend:\nnop.end\n"
        check_mk.check_branch_pairs(check_mk.assemble_use(apart))
        for pair in (
            "p0 br end\nbr end\n",
            "br end\n!p0 br end\n",
            "pn br end\nbr end\n",
            "br end\npn br end\n",
            "ba #4\np0 br end\n",
        ):
            source = f"nop\nnop\n{pair}end:\nnop.end\n"
            with self.subTest(pair=pair), self.assertRaisesRegex(ValueError, "pair at 0x10"):
                check_mk.check_branch_pairs(check_mk.assemble_use(source))

    def test_use_window_two_pages(self):
        # The resident USE code runs on into code page 2 (PTE 1): 8 KiB, never more.
        page = bytearray()
        check_mk.append_region(page, 0x100, bytes(0x1000), check_mk.USE_WINDOW)
        self.assertEqual(len(page), 0x1100)
        with self.assertRaises(ValueError):
            check_mk.append_region(bytearray(), 0x100, bytes(0x1000))
        with self.assertRaises(ValueError):
            check_mk.append_region(bytearray(), 0x100, bytes(0x2000), check_mk.USE_WINDOW)

    def test_register_store_immediate_round_trip(self):
        # The resident image stores only registers; keep the immediate-source form checked.
        self.assertEqual(len(check_mk.assemble_use("str #691, #67\nnop.end\n")), 16)

    def test_pds_doutu_word_must_be_the_target(self):
        launch = check_mk.for_core(check_mk.SGX535, (check_mk.MK_DIR / "launch.pds").read_text())
        check_mk.assemble_pds(launch, target_offset=0x100)
        swapped = launch.replace("movs doutu, ds0[0], ds0[1]", "movs doutu, ds0[1], ds0[0]")
        self.assertNotEqual(swapped, launch)
        with self.assertRaisesRegex(ValueError, "DOUTU word"):
            check_mk.assemble_pds(swapped, target_offset=0x100)

    def test_lines_for_one_core(self):
        source = "a\n.core sgx535\nb\n.core sgx545\nc\n.core all\nd\n"
        self.assertEqual(check_mk.for_core(check_mk.SGX535, source), "a\nb\nd\n")
        self.assertEqual(check_mk.for_core(check_mk.SGX545, source), "a\nc\nd\n")
        with self.assertRaisesRegex(ValueError, "no such core"):
            check_mk.for_core(check_mk.SGX535, ".core sgx999\n.core all\n")
        with self.assertRaisesRegex(ValueError, "have no end"):
            check_mk.for_core(check_mk.SGX535, "a\n.core sgx545\nb\n")

    def test_doutu_alignment_refused(self):
        with self.assertRaises(ValueError):
            check_mk.doutu_address(8)
        with self.assertRaises(ValueError):
            check_mk.doutu_address(4096)

    def test_standalone_assembler_clis(self):
        for tool in ("usse_assemble.py", "pds_assemble.py"):
            res = subprocess.run(
                [sys.executable, "-I", "-B", str(TOOLS / tool), "--help"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, msg=f"{tool}: {res.stderr}")


if __name__ == "__main__":
    unittest.main()
