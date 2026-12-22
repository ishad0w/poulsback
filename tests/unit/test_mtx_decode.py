#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Unit tests for the MiniM firmware decoder (tools/mtx_decode.py)."""

import contextlib
import importlib.util
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import mtx_assemble as mtx_asm  # noqa: E402
import mtx_decode as mtx_dec  # noqa: E402

spec = importlib.util.spec_from_file_location("check_msvdx_fw", TOOLS / "check-msvdx-fw.py")
check_fw = importlib.util.module_from_spec(spec)
sys.modules["check_msvdx_fw"] = check_fw
spec.loader.exec_module(check_fw)


def _run_cli(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = mtx_dec.main(argv)
    return rc, out.getvalue(), err.getvalue()


def _container_bytes(image):
    words = check_fw.container_words(image)
    return b"".join(w.to_bytes(4, "little") for w in words)


class SharedTableTests(unittest.TestCase):
    def test_assembler_and_decoder_share_one_table(self):
        self.assertIs(mtx_asm.FORMS, mtx_dec.FORMS)
        self.assertIs(mtx_asm.Form, mtx_dec.Form)
        self.assertIs(mtx_asm.REGISTERS, mtx_dec.REGISTERS)
        self.assertIs(mtx_asm.frame, mtx_dec.frame)
        self.assertIs(mtx_asm.frame_tolerant, mtx_dec.frame_tolerant)
        self.assertIs(mtx_asm.decode_units, mtx_dec.decode_units)

    def test_decode_units_refuses_ambiguity(self):
        dup = mtx_dec.Form("dup_nop", "NOP", mtx_dec._SHORT, ("1001 0011 1111 1110",), "")
        orig = mtx_dec.FORMS
        try:
            mtx_dec.FORMS = orig + (dup,)
            with self.assertRaisesRegex(ValueError, "ambiguous"):
                mtx_dec.decode_units(mtx_dec._SHORT, (mtx_dec.NOP_UNIT,))
        finally:
            mtx_dec.FORMS = orig


class BuiltVariantsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.images = check_fw.build_all()

    def test_both_variants_decode_with_no_unknown_units(self):
        for name, img in self.images.items():
            with self.subTest(variant=name):
                rows = mtx_dec.decode_tolerant(img.text)
                self.assertEqual(len(rows), len(img.insns))
                self.assertTrue(all(form is not None for _, _, _, form, _ in rows))

    def test_header_container_and_raw_give_same_listing(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            tmp_dir = Path(tmp)
            for name, img in self.images.items():
                with self.subTest(variant=name):
                    raw_path = tmp_dir / f"{name}.text.bin"
                    raw_bytes = b"".join(w.to_bytes(4, "little") for w in img.text_words())
                    raw_path.write_bytes(raw_bytes)
                    cont_path = tmp_dir / f"{name}.container.bin"
                    cont_path.write_bytes(_container_bytes(img))
                    doc = check_fw.manifest_doc(self.images, variant=name)
                    hdr_path = tmp_dir / f"{name}.h"
                    hdr_path.write_text(check_fw.render_image_header(img, doc))

                    rc_raw, out_raw, err_raw = _run_cli([str(raw_path)])
                    rc_cont, out_cont, err_cont = _run_cli([str(cont_path)])
                    rc_hdr, out_hdr, err_hdr = _run_cli([str(hdr_path)])

                    self.assertEqual((rc_raw, err_raw), (0, ""))
                    self.assertEqual((rc_cont, err_cont), (0, ""))
                    self.assertEqual((rc_hdr, err_hdr), (0, ""))
                    self.assertEqual(out_raw, out_cont)
                    self.assertEqual(out_raw, out_hdr)
                    # Data words are not disassembled: line count matches text instructions only.
                    self.assertEqual(len(out_raw.splitlines()), len(mtx_dec.decode(raw_bytes)))

    def test_shipped_header_matches_built_completed_variant(self):
        completed = self.images[check_fw.SHIPPED]
        raw_bytes = b"".join(w.to_bytes(4, "little") for w in completed.text_words())
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            raw_path = Path(tmp, "completed.bin")
            raw_path.write_bytes(raw_bytes)
            rc_raw, out_raw, _ = _run_cli([str(raw_path)])
            rc_hdr, out_hdr, _ = _run_cli([str(check_fw.IMAGE_HEADER)])
        self.assertEqual(rc_raw, 0)
        self.assertEqual(rc_hdr, 0)
        self.assertEqual(out_hdr, out_raw)


class MapAndAroundTests(unittest.TestCase):
    SAMPLE_SRC = """\
.text
entry:
    MOV D0Re0, #0
    MOV D0Re0, #1
    MOV D0Re0, #2
    MOV D0Re0, #3
    MOV D0Re0, #4
    MOV D0Re0, #5
    MOV D0Re0, #6
    MOV D0Re0, #7
    MOV D0Re0, #8
    CALLR D1RtP, helper
.Lloop:
    ADD D0Re0, D0Re0, #1
    CMP D0Re0, #10
    BNE .Lloop
    MOV D0Re0, #11
    MOV D0Re0, #12
    MOV D0Re0, #13
    MOV D0Re0, #14
    MOV D0Re0, #15
    MOV D0Re0, #16
    MOV D0Re0, #17
    MOV D0Re0, #18
    NOP
helper:
    MOV D1Re0, #42
    MOV PC, D1RtP
"""

    def _build_sample(self, tmp):
        src = Path(tmp, "sample.s")
        src.write_text(self.SAMPLE_SRC)
        img = mtx_asm.assemble(src)
        raw = Path(tmp, "sample.bin")
        raw.write_bytes(img.text)
        mpath = Path(tmp, "sample.map")
        mpath.write_text(img.map_text())
        return img, raw, mpath

    def test_map_adds_headers_branch_targets_and_locations(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            _, raw, mpath = self._build_sample(tmp)
            rc, out, err = _run_cli([str(raw), "--map", str(mpath)])
        self.assertEqual((rc, err), (0, ""))
        self.assertIn("entry:\n", out)
        self.assertIn("entry__L_loop:\n", out)
        self.assertIn("helper:\n", out)
        self.assertIn("-> helper;", out)
        self.assertIn("-> entry__L_loop;", out)
        self.assertIn("sample.s:", out)

    def test_around_default_and_explicit_count(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            img, raw, mpath = self._build_sample(tmp)
            target = img.symbols["entry__L_loop"][1]

            rc, out_default, err = _run_cli([str(raw), "--around", f"{target:#x}"])
            self.assertEqual((rc, err), (0, ""))
            lines = out_default.splitlines()
            # Default context: 8 before + target + 8 after = 17 lines.
            self.assertEqual(len(lines), 17)
            self.assertTrue(lines[8].startswith(f"> {target:08x}  "))
            self.assertTrue(lines[7].startswith("  "))

            rc, out_small, err = _run_cli(
                [str(raw), "--map", str(mpath), "--around", f"{target:#x}:2"]
            )
            self.assertEqual((rc, err), (0, ""))
            self.assertIn("; in entry (0x80900000)", out_small)
            self.assertIn("entry__L_loop:", out_small)
            self.assertIn(f"> {target:08x}  ", out_small)
            self.assertIn("-> helper;", out_small)
            self.assertIn("-> entry__L_loop;", out_small)

            # Second unit of a 2-unit instruction resolves to that instruction.
            call_insn = next(i for i in img.insns if i.form.key == "callr")
            rc, out_mid, err = _run_cli([str(raw), "--around", f"{call_insn.address + 4:#x}:0"])
            self.assertEqual((rc, err), (0, ""))
            self.assertEqual(len(out_mid.splitlines()), 1)
            self.assertTrue(out_mid.startswith(f"> {call_insn.address:08x}  "))

    def test_around_out_of_range_and_base_override(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            _, raw, _ = self._build_sample(tmp)
            rc, _, err = _run_cli([str(raw), "--around", "0x80990000"])
            self.assertEqual(rc, 2)
            self.assertIn("outside decoded text", err)

            rc, out_base, err = _run_cli([str(raw), "--base", "0x1000", "--around", "0x1000:0"])
            self.assertEqual((rc, err), (0, ""))
            self.assertTrue(out_base.startswith("> 00001000  "))


class UnknownAndMalformedInputTests(unittest.TestCase):
    def test_unknown_units_exit_1_and_report_stats(self):
        # NOP (0x93FE), unknown short (0xA000), MOV D0Re0, #0 (0x0802).
        blob = b"".join(u.to_bytes(2, "little") for u in (0x93FE, 0xA000, 0x0802))
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            p = Path(tmp, "unk.bin")
            p.write_bytes(blob)

            rc, out, err = _run_cli([str(p)])
            self.assertEqual((rc, err), (1, ""))
            self.assertIn("NOP", out)
            self.assertIn("a000       ?? 0xa000  ; unknown short", out)
            self.assertIn("MOV D0Re0, #0x0", out)

            rc, stats, err = _run_cli([str(p), "--stats"])
            self.assertEqual((rc, err), (1, ""))
            self.assertIn("insns=2 units=3 known=2 unknown=1", stats)
            self.assertIn("unknown: short=1", stats)
            self.assertIn("nop", stats)
            self.assertIn("mov_d_i5", stats)

    def test_truncated_instructions_and_invalid_ext_prefix(self):
        cases = (
            ("truncated_ext", (0x93FE, 0xC006), "truncated ext"),
            ("truncated_long", (0x93FE, 0xB500), "truncated long"),
            ("invalid_ext", (0xC006, 0xC006, 0x0806, 0x93FE), "invalid ext prefix"),
        )
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            for name, units, needle in cases:
                with self.subTest(case=name):
                    p = Path(tmp, f"{name}.bin")
                    p.write_bytes(b"".join(u.to_bytes(2, "little") for u in units))
                    rc, out, err = _run_cli([str(p)])
                    self.assertEqual((rc, err), (1, ""))
                    self.assertIn(needle, out)
                    self.assertIn("NOP", out)

    def test_a_unit_register_past_the_unit_is_unknown(self):
        # MOV PC, A0.5: the 3-bit field names a register A0 has not.
        ((_, kind, units, form, _),) = mtx_dec.decode_tolerant((0x9C2B).to_bytes(2, "little"))
        self.assertEqual((kind, form), ("short", None))

    def test_bad_inputs_exit_2(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            odd = Path(tmp, "odd.bin")
            odd.write_bytes(b"\xfe\x93\x00")
            rc, _, err = _run_cli([str(odd)])
            self.assertEqual(rc, 2)
            self.assertIn("odd length", err)

            bad_hdr = Path(tmp, "bad.h")
            bad_hdr.write_text("/* no array */\n")
            rc, _, err = _run_cli([str(bad_hdr)])
            self.assertEqual(rc, 2)
            self.assertIn("no uint32_t", err)

            trunc_hdr = Path(tmp, "trunc.h")
            trunc_hdr.write_text(
                "static const uint32_t img[] = { 0x00005042, 0x00000004, 0x00000001, 0x82882c00, 0x93fe93fe };\n"
            )
            rc, _, err = _run_cli([str(trunc_hdr)])
            self.assertEqual(rc, 2)
            self.assertIn("length mismatch", err)

            trunc_cont = Path(tmp, "trunc.container.bin")
            trunc_cont.write_bytes(struct.pack("<5I", 0x5042, 4, 1, 0x82882C00, 0x93FE93FE))
            rc, _, err = _run_cli([str(trunc_cont)])
            self.assertEqual(rc, 2)
            self.assertIn("length mismatch", err)

            bad_map = Path(tmp, "bad.map")
            bad_map.write_text("not a valid symbol line\n")
            good_raw = Path(tmp, "ok.bin")
            good_raw.write_bytes((0x93FE).to_bytes(2, "little"))
            rc, _, err = _run_cli([str(good_raw), "--map", str(bad_map)])
            self.assertEqual(rc, 2)
            self.assertIn("malformed", err)

            rc, _, err = _run_cli([str(Path(tmp, "missing.bin"))])
            self.assertEqual(rc, 2)
            self.assertIn("missing.bin", err)

            rc, _, err = _run_cli([str(good_raw), "--around", "0x80900000:-1"])
            self.assertEqual(rc, 2)
            self.assertIn("non-negative", err)


class SubprocessSmokeTests(unittest.TestCase):
    def _exec(self, *args):
        return subprocess.run(
            [sys.executable, "-I", "-B", str(TOOLS / "mtx_decode.py"), *args],
            capture_output=True,
            text=True,
            check=False,
        )

    def test_help_states_exit_codes(self):
        res = self._exec("--help")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("0  decoded", res.stdout)
        self.assertIn("1  decoded", res.stdout)
        self.assertIn("2  bad input", res.stdout)

    def test_cli_decodes_shipped_header_and_around_with_map(self):
        res = self._exec(str(check_fw.IMAGE_HEADER), "--stats")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("unknown=0 decoded=100.0%", res.stdout)

        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            mpath = Path(tmp, "fw.map")
            mpath.write_text(check_fw.build().map_text())
            res = self._exec(
                str(check_fw.IMAGE_HEADER), "--map", str(mpath), "--around", "0x80900000:3"
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("reset:", res.stdout)
            self.assertIn("> 80900000  ", res.stdout)
            self.assertIn("boot.s:", res.stdout)

    def test_cli_exit_1_and_exit_2(self):
        with tempfile.TemporaryDirectory(prefix="pb-mtx-dec.") as tmp:
            unk = Path(tmp, "unk.bin")
            unk.write_bytes((0xA000).to_bytes(2, "little"))
            res1 = self._exec(str(unk))
            self.assertEqual(res1.returncode, 1)
            self.assertIn("?? 0xa000", res1.stdout)

            odd = Path(tmp, "odd.bin")
            odd.write_bytes(b"\x01")
            res2 = self._exec(str(odd))
            self.assertEqual(res2.returncode, 2)
            self.assertIn("odd length", res2.stderr)


if __name__ == "__main__":
    unittest.main()
