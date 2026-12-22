#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Unit tests for the SGX535 USSE microkernel assembler, decoder, and manifest checker."""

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
        self.assertEqual(check_mk.check(), 6)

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
        launch = (check_mk.MK_DIR / "launch.pds").read_text()
        check_mk.assemble_pds(launch, target_offset=0x100)
        swapped = launch.replace("movs doutu, ds0[0], ds0[1]", "movs doutu, ds0[1], ds0[0]")
        self.assertNotEqual(swapped, launch)
        with self.assertRaisesRegex(ValueError, "DOUTU word"):
            check_mk.assemble_pds(swapped, target_offset=0x100)

    def test_doutu_alignment_refused(self):
        with self.assertRaises(ValueError):
            check_mk.doutu_address(8)
        with self.assertRaises(ValueError):
            check_mk.doutu_address(4096)

    def test_standalone_assembler_clis(self):
        for tool in ("usse535_assemble.py", "pds535_assemble.py"):
            res = subprocess.run(
                [sys.executable, "-I", "-B", str(TOOLS / tool), "--help"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, msg=f"{tool}: {res.stderr}")


if __name__ == "__main__":
    unittest.main()
