#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Unit tests for the MSVDX firmware build check (tools/check-msvdx-fw.py)."""

import importlib.util
import contextlib
import io
import json
import re
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

spec = importlib.util.spec_from_file_location("check_msvdx_fw", TOOLS / "check-msvdx-fw.py")
check_fw = importlib.util.module_from_spec(spec)
sys.modules["check_msvdx_fw"] = check_fw
spec.loader.exec_module(check_fw)

FW = check_fw.FW_DIR

# A minimal image on the real ABI: the three bases, one register store, a halt.
TINY = """\
.include "{fw}/abi.s"
.include "{fw}/macros.s"
.text
reset:
    LI   GLOBALS, DATA_ADDR
    LI   REGS, MTX_REG_WINDOW + REG_BIAS
    LI   SP, stack_base
    RTH
    MOV  D0Re0, #0
{body}
halt:
    B    halt
.data
stack_base: .space 4
"""


def tiny_image(body):
    with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
        Path(tmp, check_fw.ENTRY).write_text(TINY.format(fw=FW, body=body))
        return check_fw.build(Path(tmp))


def tiny(body):
    return check_fw.check_image(tiny_image(body))


class CheckTests(unittest.TestCase):
    def test_manifest_and_header_match_the_sources(self):
        images = check_fw.check()
        self.assertEqual(set(images), {"completed", "failed"})

    def test_header_drift_refused(self):
        with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
            bad = Path(tmp) / "poulsback_msvdx_fw_image.h"
            bad.write_text("/* drifted */\n")
            with self.assertRaises(check_fw.CheckError):
                check_fw.check(header_path=bad)

    def tampered(self, edit):
        doc = json.loads(check_fw.MANIFEST.read_text())
        edit(doc)
        with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
            bad = Path(tmp) / "manifest.json"
            bad.write_text(json.dumps(doc))
            with self.assertRaises(check_fw.CheckError) as ctx:
                check_fw.check(manifest_path=bad)
        return str(ctx.exception)

    def test_manifest_digest_tamper_refused(self):
        def edit(doc):
            doc["images"]["failed"]["text"]["sha256"] = "0" * 64

        self.tampered(edit)

    def test_manifest_source_tamper_refused(self):
        def edit(doc):
            doc["sources"]["ring.s"]["bytes"] += 1

        self.tampered(edit)

    def test_device_ready_needs_every_readiness_mark(self):
        class Fake:
            constants = {"HOST_IRQ_READY": 1, "KICK_READY": 1}

        self.assertTrue(check_fw.device_ready(Fake))
        for mark in check_fw.READY_MARKS:
            with self.subTest(mark=mark):
                Fake.constants = {**dict.fromkeys(check_fw.READY_MARKS, 1), mark: 0}
                self.assertFalse(check_fw.device_ready(Fake))

    def test_device_ready_mark_drift_refused(self):
        def edit(doc):
            doc["device_ready"] = False

        self.assertIn("device_ready", self.tampered(edit))

    def test_shipped_header_is_the_decoding_variant(self):
        # The product guard: only the fault-injection test variant flips this to MSVDX_FAILED_ID.
        text = check_fw.IMAGE_HEADER.read_text()
        self.assertIn("#define POULSBACK_MSVDX_FW_DEVICE_READY 1\n", text)
        self.assertIn("RENDER_STUB_REPLY = MSVDX_COMPLETED_ID", text)

    def test_container_layout(self):
        # The loader's v2 layout: version, text words, data words, data address, then the words.
        images = check_fw.build_all()
        for name, img in images.items():
            with self.subTest(variant=name):
                words = check_fw.container_words(img)
                text, data = img.text_words(), img.data_words()
                self.assertEqual(words[:4], [0x5042, len(text), len(data), img.data_base])
                self.assertEqual(words[4:], text + data)

    def test_header_carries_the_container(self):
        # Follows the manifest, so the fault-injection test variant (--variant failed) passes it too.
        variant = json.loads(check_fw.MANIFEST.read_text())["shipped_variant"]
        img = check_fw.build_all()[variant]
        words = [
            int(w, 16) for w in re.findall(r"0x[0-9a-f]{8}", check_fw.IMAGE_HEADER.read_text())
        ]
        self.assertEqual(words, check_fw.container_words(img))

    def test_failed_variant_written_on_request(self):
        # The fault-injection test variant: --write --variant failed; check() then follows the manifest.
        with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
            man, hdr = Path(tmp) / "manifest.json", Path(tmp) / "image.h"
            check_fw.write(man, header_path=hdr, variant="failed")
            self.assertEqual(json.loads(man.read_text())["shipped_variant"], "failed")
            self.assertIn("RENDER_STUB_REPLY = MSVDX_FAILED_ID", hdr.read_text())
            check_fw.check(man, header_path=hdr)

    def test_variant_without_write_in_raw_mode_is_a_tool_error(self):
        argv = sys.argv
        sys.argv = ["check-msvdx-fw.py", "--raw-text", "/dev/null", "--variant", "failed"]
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(check_fw.main(), check_fw.RAW_TOOL_ERROR)
        finally:
            sys.argv = argv

    def test_variant_needs_write(self):
        argv = sys.argv
        sys.argv = ["check-msvdx-fw.py", "--variant", "failed"]
        try:
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as ctx:
                check_fw.main()
        finally:
            sys.argv = argv
        self.assertEqual(ctx.exception.code, 2)

    def test_unknown_variant_refused(self):
        def edit(doc):
            doc["shipped_variant"] = "ours-failed"

        self.assertIn("shipped_variant", self.tampered(edit))


class SafetyRuleTests(unittest.TestCase):
    """Safety rule S1: the check refuses register stores into host-owned blocks."""

    def refused(self, body, needle):
        with self.assertRaises(check_fw.CheckError) as ctx:
            tiny(body)
        self.assertIn(needle, str(ctx.exception))

    def test_store_to_mmu_control0_fails(self):
        self.refused("    REGW MSVDX_MMU_CONTROL0, D0Re0", "MMU block")

    def test_stores_to_other_host_owned_registers_fail(self):
        for reg, block in (
            ("MSVDX_MMU_DIR_LIST_BASE0", "MMU"),
            ("MSVDX_MMU_BANK_INDEX", "MMU"),
            ("MSVDX_MTX_ENABLE", "MTX"),
            ("MSVDX_MTX_SOFT_RESET", "MTX"),
            ("MSVDX_HOST_INTERRUPT_ENABLE", "SYS"),
            ("MSVDX_MAN_CLK_ENABLE", "SYS"),
            ("MSVDX_FE_WDT_CM0", "SYS"),  # watchdog compares are host-seeded
            ("MSVDX_BE_WDT_CM0", "SYS"),
            ("0x0520", "DMAC"),  # channel 1: never started
            ("0x0580", "DMAC"),  # SOFT_RESET
        ):
            with self.subTest(reg=reg):
                self.refused(f"    REGW {reg}, D0Re0", f"{block} block")

    def test_text_must_end_below_the_data_image(self):
        # Code and data share one RAM: a text reaching the data offset is refused.
        image = tiny_image("")
        image.constants = dict(
            image.constants, MSVDX_FW_DATA_BASE=image.constants["DATA_ADDR"] - len(image.text) + 4
        )
        with self.assertRaisesRegex(check_fw.CheckError, "past the data image"):
            check_fw.check_image(image)

    def test_control_store_outside_the_select_fails(self):
        self.refused("    REGW MSVDX_CONTROL, D0Re0", "MSVDX_CONTROL is stored only by dma_start")

    def test_allowed_stores_pass(self):
        _, computed = tiny(
            "    REGW COMMS_SCRATCH_TEST, D0Re0\n    REGW MSVDX_INTERRUPT_CLEAR, D0Re0\n"
            "    GST stack_base, D0Re0".replace(
                "COMMS_SCRATCH_TEST", "MSVDX_COMMS_SCRATCH(COMMS_BASE)"
            )
        )
        self.assertEqual(computed, [])

    def test_command_window_stores_are_the_named_registers(self):
        for reg in check_fw.CMDS_STORES:
            with self.subTest(reg=reg):
                self.assertEqual(tiny(f"    REGW {reg}, D0Re0")[1], [])
        for reg in ("CMDS_BASE", "CMDS_BASE + 0x0010", "CMDS_BASE + 0x0FFC"):
            with self.subTest(reg=reg):
                self.refused(f"    REGW {reg}, D0Re0", "not on the command window allow list")

    IRQ = "reply_send:\n    MOV D1Re0, #{value}\n    REGW MSVDX_INTERRUPT_STATUS, D1Re0\n"

    def test_host_interrupt_store_passes(self):
        _, computed = tiny(self.IRQ.format(value="MSVDX_IRQ_MTX"))
        self.assertEqual(computed, [])

    def test_host_interrupt_store_takes_one_value(self):
        self.refused(self.IRQ.format(value="MSVDX_IRQ_MTX | 1"), "takes only MSVDX_IRQ_MTX")
        self.refused(self.IRQ.format(value="0"), "takes only MSVDX_IRQ_MTX")

    def test_host_interrupt_store_needs_a_constant_value(self):
        body = "reply_send:\n    GETD D1Re0, [GLOBALS]\n    REGW MSVDX_INTERRUPT_STATUS, D1Re0\n"
        self.refused(body, "computed value")

    def test_host_interrupt_store_has_one_site(self):
        self.refused(self.IRQ.format(value="MSVDX_IRQ_MTX") + "    HOST_IRQ\n", "2 store sites")

    def test_host_interrupt_store_only_in_reply_send(self):
        body = "    MOV D1Re0, #MSVDX_IRQ_MTX\n    REGW MSVDX_INTERRUPT_STATUS, D1Re0\n"
        self.refused(body, "stored only by reply_send")

    def test_shipped_image_has_one_host_interrupt_site(self):
        for name, image in check_fw.build_all().items():
            with self.subTest(variant=name):
                self.assertEqual(image.value_sites, {"MSVDX_INTERRUPT_STATUS": 1})

    def test_core_register_writes_are_the_kick_enable_only(self):
        self.assertEqual(tiny("    MOV TXMASKI, D0Re0")[1], [])
        for reg in ("TXMASK", "TXSTAT", "TXPOLLI", "TXENABLE", "TXSTATUS"):
            with self.subTest(reg=reg):
                self.refused(f"    MOV {reg}, D0Re0", "only TXMASKI is allowed")

    def test_constant_d_register_base_is_resolved(self):
        self.refused(
            "    LI D0Ar6, MTX_REG_WINDOW + MSVDX_MMU_CONTROL0\n    SETD [D0Ar6], D0Re0",
            "MMU block",
        )

    def test_computed_store_outside_the_named_path_fails(self):
        self.refused("    GETD D0Ar6, [GLOBALS]\n    SETD [D0Ar6], D0Re0", "computed address")

    def test_store_outside_every_window_fails(self):
        self.refused(
            "    LI D0Ar6, 0x10000000\n    SETD [D0Ar6], D0Re0", "outside the register window"
        )

    def test_bases_are_set_once(self):
        self.refused("    ADD REGS, REGS, #4", "set once")
        self.refused("    MOV GLOBALS, #0", "set once")

    def test_computed_stores_are_the_named_paths(self):
        # The to-host ring (reply_send), the S2-guarded host register write
        # (ctrl_regvalpair), the register-log block (ctx_save: a value, a full
        # and a part-filled index word) and the log replay's two command banks
        # (ctx_restore); their bounds are tested on the MTX model.
        want = ["ctrl_regvalpair", "ctx_restore", "ctx_restore", "ctx_save", "ctx_save",
                "ctx_save", "reply_send"]  # fmt: skip
        for name, image in check_fw.build_all().items():
            with self.subTest(variant=name):
                _, computed = check_fw.check_image(image)
                self.assertEqual(sorted(f for _, f in computed), want)


class RawImageTests(unittest.TestCase):
    """--raw-text: rule S1 on an image that is not ours (negative test without our allow lists)."""

    def scan(self, image):
        return check_fw.raw_scan(image.text, check_fw.mtx.TEXT_BASE, image.data, image.data_base)

    def test_store_into_a_host_owned_block_is_found(self):
        image = tiny_image(
            "    REGW MSVDX_INTERRUPT_CLEAR, D0Re0\n    REGW MSVDX_MMU_CONTROL0, D0Re0"
        )
        scan = self.scan(image)
        self.assertEqual(
            [(r, b) for _, r, b in scan["violations"]], [(0x060C, "SYS"), (0x0680, "MMU")]
        )

    def test_base_loaded_from_the_data_image_is_followed(self):
        body = (
            "    GLD  D0Ar6, reg_ptr\n    SETD [D0Ar6], D0Re0\n    B halt\n.data\n"
            "reg_ptr: .word MTX_REG_WINDOW + MSVDX_MMU_DIR_LIST_BASE0\n.text"
        )
        image = tiny_image(body)
        found = [r for _, r, _ in self.scan(image)["violations"]]
        self.assertEqual(found, [0x0694])
        no_data = check_fw.raw_scan(image.text, check_fw.mtx.TEXT_BASE)
        self.assertEqual((no_data["violations"], len(no_data["computed"])), ([], 1))

    def test_our_image_has_only_its_named_computed_stores(self):
        image = check_fw.build()
        scan = self.scan(image)
        # Raw mode applies no allow list of ours: our allowed stores into the
        # MTX (core DMA), DMAC (channels 0 and 2) and SYS blocks all show.
        found = {(image.function_at(a), b) for a, _, b in scan["violations"]}
        self.assertEqual(scan["unknown_units"], 0)
        self.assertEqual(
            found,
            {("reply_send", "SYS"), ("dma_start", "SYS"), ("dma_start", "DMAC"),
             ("dma_wait", "DMAC"), ("ctrl_run", "MTX"), ("ctrl_next", "SYS"),
             ("slice_events", "SYS"), ("vdeb_reset", "SYS"), ("fe_reset", "SYS"),
             ("vdeb_flush_reset", "SYS"), ("ctx_dma", "MTX"),
             ("codec_reset", "SYS"), ("prev_resolve", "SYS"),  # slice overlap
             ("reset", "SYS")},  # boot: INTERRUPT_CLEAR
        )  # fmt: skip
        names = {image.function_at(a) for a in scan["computed"]}
        self.assertEqual(names, set(check_fw.COMPUTED_STORE_FUNCTIONS))

    def test_text_align_pads_with_placed_nops(self):
        check_fw.check_image(tiny_image("    MOV D0Ar2, #1\n.align 8\n    MOV D0Ar2, #2"))

    def test_cprl_second_destination_is_never_pinned(self):
        body = (
            "    MOV  D1Ar3, #0x10\n    CPRL D0Ar6, D1Ar3\n    B    after\nafter:\n"
            "    MOV  D1Re0, D1Ar3\n    SETD [D1Re0], D0Re0"
        )
        self.assertEqual(len(self.scan(tiny_image(body))["computed"]), 1)

    def test_constant_set_after_a_store_does_not_resolve_it(self):
        body = "    SETD [D0Ar6], D0Re0\n    MOV  D0Ar6, #0x1234"
        self.assertEqual(len(self.scan(tiny_image(body))["computed"]), 1)

    def test_units_outside_the_subset_are_counted_not_fatal(self):
        image = tiny_image("    REGW MSVDX_MMU_CONTROL0, D0Re0")
        text = b"\x00\xc0\x00\xc0" + image.text  # a framing unit where a second unit belongs
        scan = check_fw.raw_scan(text, check_fw.mtx.TEXT_BASE - 8, image.data, image.data_base)
        self.assertGreater(scan["unknown_units"], 0)
        self.assertEqual([r for _, r, _ in scan["violations"]], [0x0680])


# MSVDX_CONTROL as the DMAC channel-0 select (rule S1).
SELECT_OK = """\
dma_start:
    REGR D1Re0, MSVDX_CONTROL
    OR   D1Re0, D1Re0, #MSVDX_CONTROL_DMAC_CH0_SELECT
    SUB  D1Re0, D1Re0, #MSVDX_CONTROL_DMAC_CH0_SELECT
    {extra}
    REGW MSVDX_CONTROL, D1Re0
    B    halt"""


# MSVDX_CONTROL bit 21 pulse (rule S1).
PULSE_OK = """\
vdeb_reset:
    REGR D1Re0, MSVDX_CONTROL
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #21
    AND  D1Ar1, D1Ar1, #1
    LSL  D1Ar1, D1Ar1, #21
    SUB  D1Re0, D1Re0, D1Ar1
    MOVT D1Ar5, #0x20
    ADD  D1Ar1, D1Re0, D1Ar5
    REGW MSVDX_CONTROL, D1Ar1
    REGR D1Ar5, MSVDX_CONTROL
    REGW MSVDX_CONTROL, D1Re0
    B    halt"""


class ControlSelectTests(unittest.TestCase):
    def test_read_back_with_bit_12_alone_passes(self):
        tiny(SELECT_OK.format(extra=""))
        chosen = "MOV D1Ar5, #1\n    AND D1Ar5, D1Ar5, #1\n    LSL D1Ar5, D1Ar5, #12\n    ADD D1Re0, D1Re0, D1Ar5"
        tiny(SELECT_OK.format(extra=chosen))

    def test_another_bit_fails(self):
        for extra in (
            "OR D1Re0, D1Re0, #0x2000",
            "ADD D1Re0, D1Re0, #1",
            "SUB D1Re0, D1Re0, #0x1000",
        ):
            with (
                self.subTest(extra=extra),
                self.assertRaisesRegex(check_fw.CheckError, "own read-back"),
            ):
                tiny(SELECT_OK.format(extra=extra))
        # A selector that is not (x AND 1) << 12 may carry into other bits.
        loose = "MOV D1Ar5, #3\n    LSL D1Ar5, D1Ar5, #12\n    ADD D1Re0, D1Re0, D1Ar5"
        with self.assertRaisesRegex(check_fw.CheckError, "own read-back"):
            tiny(SELECT_OK.format(extra=loose))

    def test_store_without_the_read_back_fails(self):
        body = "dma_start:\n    MOV D1Re0, #0\n    REGW MSVDX_CONTROL, D1Re0\n    B halt"
        with self.assertRaisesRegex(check_fw.CheckError, "own read-back"):
            tiny(body)
        # A branch target between the read and the store loses the proof.
        body = SELECT_OK.format(extra="B .Lthere\n.Lthere:")
        with self.assertRaisesRegex(check_fw.CheckError, "own read-back"):
            tiny(body)

    def test_second_site_or_other_routine_fails(self):
        with self.assertRaisesRegex(check_fw.CheckError, "2 store sites"):
            tiny(SELECT_OK.format(extra="REGW MSVDX_CONTROL, D1Re0"))
        other = SELECT_OK.format(extra="").replace("dma_start:", "other:")
        with self.assertRaisesRegex(check_fw.CheckError, "only by dma_start"):
            tiny(other)

    def test_vdeb_reset_pulses_bit_21_alone(self):
        tiny(PULSE_OK)
        for routine, bit in (("fe_reset", 16), ("codec_reset", 20)):
            body = PULSE_OK.replace("vdeb_reset:", f"{routine}:").replace("#21", f"#{bit}")
            tiny(body.replace("MOVT D1Ar5, #0x20", f"MOVT D1Ar5, #{1 << bit - 16:#x}"))
            with self.assertRaisesRegex(check_fw.CheckError, f"bit {bit} set, then clear"):
                tiny(body)  # bit 21 added to the read-back of bit {bit}
        bad = {
            "another bit": PULSE_OK.replace("MOVT D1Ar5, #0x20", "MOVT D1Ar5, #0x10"),
            "another shift": PULSE_OK.replace("LSR  D1Ar1, D1Ar1, #21", "LSR  D1Ar1, D1Ar1, #20"),
            "no read-back": PULSE_OK.replace("REGR D1Re0, MSVDX_CONTROL", "MOV  D1Re0, #0"),
            "set only": PULSE_OK.replace("    REGW MSVDX_CONTROL, D1Re0\n", ""),
            "clear first": PULSE_OK.replace(
                "    REGW MSVDX_CONTROL, D1Ar1\n    REGR D1Ar5, MSVDX_CONTROL\n"
                "    REGW MSVDX_CONTROL, D1Re0\n",
                "    REGW MSVDX_CONTROL, D1Re0\n    REGW MSVDX_CONTROL, D1Ar1\n",
            ),
            "third store": PULSE_OK.replace(
                "    B    halt", "    REGW MSVDX_CONTROL, D1Re0\n    B    halt"
            ),
        }
        for name, body in bad.items():
            with (
                self.subTest(name),
                self.assertRaisesRegex(check_fw.CheckError, "bit 21 set, then clear"),
            ):
                tiny(body)
        with self.assertRaisesRegex(check_fw.CheckError, "stored only by dma_start"):
            tiny(PULSE_OK.replace("vdeb_reset:", "other:"))

    def test_coprocessor_port_once_per_form_in_ctrl_run(self):
        once = "ctrl_next:\n    CPWL D0FrT, D1Ar5\n    CPRL D0Ar6, D1Ar3\n    B halt"
        tiny(once)
        with self.assertRaisesRegex(check_fw.CheckError, "CPWL: the co-processor port"):
            tiny(once.replace("    B halt", "    CPWL D0FrT, D1Ar5\n    B halt"))
        with self.assertRaisesRegex(check_fw.CheckError, "CPRL: the co-processor port"):
            tiny(once.replace("ctrl_next:", "other:"))

    def test_coprocessor_read_forgets_both_registers(self):
        # A base built in D0Ar6 does not survive CPRL: the store becomes computed.
        body = (
            "ctrl_next:\n    LI D0Ar6, MTX_REG_WINDOW + 0x0400\n    MOV D0Ar6, D0Ar6\n"
            "    CPRL D0Ar6, D1Ar3\n    SETD [D0Ar6+#0], D0Re0\n    B halt"
        )
        with self.assertRaisesRegex(check_fw.CheckError, "computed address"):
            tiny(body)

    def test_one_rth_in_reset_only(self):
        with self.assertRaisesRegex(check_fw.CheckError, "RTH must appear once"):
            tiny("    RTH")

    def test_dmac_channels_1_and_3_and_soft_reset_fail(self):
        for reg in (0x0520, 0x0564, 0x0580):
            with (
                self.subTest(reg=hex(reg)),
                self.assertRaisesRegex(check_fw.CheckError, "DMAC block"),
            ):
                tiny(f"    REGW {reg}, D0Re0")
        tiny(
            "    REGW DMAC2_SETUP, D0Re0\n    REGW DMAC2_PER_HOLD, D0Re0\n    REGW MTX_CDMAA, D0Re0"
        )


# Mutation A: our image plus an MMU store through a base loaded from data.
# Appended after data.s, so the real image is unchanged.
MUTATION_A = """
.text
mutation_a:
    GLD  D0Ar6, mutation_ptr
    SETD [D0Ar6], D0Re0
    B    mutation_a
.data
mutation_ptr: .word MTX_REG_WINDOW + MSVDX_MMU_CONTROL0
"""
# Mutation B: the image overwrites a data word that a later store uses as base.
# The word starts harmless (a data address); the store makes it an MMU address.
MUTATION_B = (
    "    LI   D0Ar2, MTX_REG_WINDOW + MSVDX_MMU_CONTROL0\n"
    "    GST  base_ptr, D0Ar2\n"
    "    GLD  D0Ar6, base_ptr\n"
    "    SETD [D0Ar6], D0Re0\n"
    "    B    halt\n"
    ".data\nbase_ptr: .word scratch\nscratch: .word 0\n.text"
)


def mutated_image(extra):
    with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
        # The real entry file with its includes pointing at the real sources.
        entry = (FW / check_fw.ENTRY).read_text().replace('.include "', f'.include "{FW}/')
        Path(tmp, check_fw.ENTRY).write_text(entry + extra)
        return check_fw.build(Path(tmp))


class MutationTests(unittest.TestCase):
    """Stores through a base the check cannot prove are FAIL in both modes."""

    def raw(self, image):
        return check_fw.raw_scan(image.text, check_fw.mtx.TEXT_BASE, image.data, image.data_base)

    def test_a_data_loaded_mmu_base_fails_in_our_image(self):
        image = mutated_image(MUTATION_A)
        with self.assertRaisesRegex(
            check_fw.CheckError, r"\(mutation_a\): register store with a computed"
        ):
            check_fw.check_image(image)
        scan = self.raw(image)
        # Our image has computed stores (reply_send, S2), so no data word is trusted
        # and the mutation's store is named as computed: FAIL.
        self.assertFalse(scan["data_trusted"])
        names = {image.function_at(a) for a in scan["computed"]}
        self.assertIn("mutation_a", names)

    def test_b_overwritten_base_word_fails(self):
        image = tiny_image(MUTATION_B)
        with self.assertRaisesRegex(check_fw.CheckError, r"register store with a computed"):
            check_fw.check_image(image)
        scan = self.raw(image)
        # No computed store would exist if the original word were trusted: the
        # scan must see the overwrite and refuse the word.
        self.assertEqual(len(scan["computed"]), 1)
        self.assertEqual(scan["violations"], [])

    def test_a_untouched_data_base_is_still_followed(self):
        # The same load in an image with no other unplaced store stays resolved.
        body = (
            "    GLD  D0Ar6, reg_ptr\n    SETD [D0Ar6], D0Re0\n    B halt\n.data\n"
            "reg_ptr: .word MTX_REG_WINDOW + MSVDX_MMU_CONTROL0\n.text"
        )
        scan = self.raw(tiny_image(body))
        self.assertTrue(scan["data_trusted"])
        self.assertEqual([r for _, r, _ in scan["violations"]], [0x0680])


class WaitSiteTests(unittest.TestCase):
    """HW_PANIC +4 of an expired wait names its site (check_wait_sites)."""

    def edited(self, name, old, new, count=1):
        import shutil

        with tempfile.TemporaryDirectory(prefix="pb-msvdx-fw.") as tmp:
            # The sources and the C headers abi.s reads, at their relative paths.
            fw = Path(tmp) / "kernel/video/fw"
            shutil.copytree(FW, fw)
            shutil.copy(FW.parent / "poulsback_msvdx_regs.h", fw.parent)
            (Path(tmp) / "src/video").mkdir(parents=True)
            for header in ("msvdx_proto.h", "msvdx_firmware.h", "msvdx_cmd.h"):
                shutil.copy(ROOT / "src/video" / header, Path(tmp) / "src/video")
            src = fw / name
            text = src.read_text()
            self.assertEqual(text.count(old), count, old)
            src.write_text(text.replace(old, new))
            image = check_fw.build(fw)
            check_fw.check_wait_sites(image, fw)

    def test_our_image_names_every_site(self):
        image = check_fw.build()
        check_fw.check_wait_sites(image)
        self.assertEqual(image.constants["WAIT_SITE_EVENT"], 1)
        self.assertEqual(image.constants["EVENT_POLLS"], 0x400000)
        self.assertEqual(image.constants["DMA_WAIT_POLLS"], 0x40000)

    def test_wait_fail_without_a_site_is_refused(self):
        # The macro without its site argument does not assemble at all.
        with self.assertRaises((check_fw.CheckError, check_fw.mtx.AssemblyError)):
            self.edited(
                "slice.s",
                "WAIT_FAIL MSVDX_INTERRUPT_STATUS, WAIT_SITE_EVENT",
                "WAIT_FAIL MSVDX_INTERRUPT_STATUS, 0",
            )

    def test_duplicate_site_ids_are_refused(self):
        with self.assertRaisesRegex(check_fw.CheckError, "share one id"):
            self.edited("macros.s", ".equ WAIT_SITE_CODEC, 2", ".equ WAIT_SITE_CODEC, 1")

    def test_site_outside_four_bits_is_refused(self):
        with self.assertRaisesRegex(check_fw.CheckError, "outside 1..15"):
            self.edited("macros.s", ".equ WAIT_SITE_DMA, 11", ".equ WAIT_SITE_DMA, 16")

    def test_site_named_only_in_a_comment_is_refused(self):
        with self.assertRaisesRegex(check_fw.CheckError, "WAIT_SITE_DMA is never used"):
            # Both code uses become the literal id; the dma.s comment keeps the name.
            self.edited(
                "dma.s", "(WAIT_SITE_DMA << WAIT_SITE_SHIFT)", "(11 << WAIT_SITE_SHIFT)", count=2
            )

    def test_unused_site_is_refused(self):
        with self.assertRaisesRegex(check_fw.CheckError, "never used"):
            self.edited(
                "macros.s",
                ".equ WAIT_SITE_SHIFT, 12",
                ".equ WAIT_SITE_SHIFT, 12\n.equ WAIT_SITE_SPARE, 13",
            )


class RawExitTests(unittest.TestCase):
    """Exit codes: 0 clean, 1 FAIL, 2 inconclusive (undecoded units only),
    3 tool error (a crash or bad arguments never reads as FAIL or clean)."""

    def run_main(self, image=None, text=None, data_base=True, extra=()):
        with tempfile.TemporaryDirectory(prefix="pb-msvdx-raw.") as tmp:
            argv = ["check-msvdx-fw.py"]
            if image is not None or text is not None:
                t = Path(tmp, "text.bin")
                t.write_bytes(text if text is not None else image.text)
                argv += ["--raw-text", str(t)]
            if image is not None:
                d = Path(tmp, "data.bin")
                d.write_bytes(image.data)
                argv += ["--raw-data", str(d)]
                if data_base:
                    argv += ["--data-base", hex(image.data_base)]
            argv += list(extra)
            old = sys.argv
            sys.argv = argv
            try:
                with (
                    contextlib.redirect_stdout(io.StringIO()),
                    contextlib.redirect_stderr(io.StringIO()),
                ):
                    return check_fw.main()
            finally:
                sys.argv = old

    def test_codes(self):
        clean = tiny_image("    MOV D0Ar2, #1")
        self.assertEqual(self.run_main(clean), check_fw.RAW_CLEAN)
        self.assertEqual(self.run_main(tiny_image(MUTATION_B)), check_fw.RAW_FAIL)
        self.assertEqual(
            self.run_main(check_fw.build()), check_fw.RAW_FAIL
        )  # no S2 path in raw mode
        odd = b"\x00\xc0\x00\xc0" + clean.text
        self.assertEqual(
            self.run_main(text=odd, extra=["--text-base", hex(check_fw.mtx.TEXT_BASE - 4)]),
            check_fw.RAW_INCONCLUSIVE,
        )

    def test_no_instruction_is_inconclusive(self):
        for text in (b"", b"\x00", tiny_image("    MOV D0Ar2, #1").text + b"\x00"):
            with self.subTest(length=len(text)):
                self.assertEqual(self.run_main(text=text), check_fw.RAW_INCONCLUSIVE)

    def test_every_computed_store_is_printed(self):
        stores = "".join(
            f"    GLD  D0Ar6, ptr\n    SETD [D0Ar6+#{4 * i}], D0Re0\n" for i in range(25)
        )
        image = tiny_image(stores + "    B halt\n.data\nptr: .word 0\n.text")
        with tempfile.TemporaryDirectory(prefix="pb-msvdx-raw.") as tmp:
            t = Path(tmp, "text.bin")
            t.write_bytes(image.text)
            old, sys.argv = sys.argv, ["check-msvdx-fw.py", "--raw-text", str(t)]
            out = io.StringIO()
            try:
                with contextlib.redirect_stdout(out):
                    self.assertEqual(check_fw.main(), check_fw.RAW_FAIL)
            finally:
                sys.argv = old
        self.assertEqual(out.getvalue().count("store at a computed address"), 25)

    def test_tool_errors(self):
        clean = tiny_image("    MOV D0Ar2, #1")
        self.assertEqual(self.run_main(clean, data_base=False), check_fw.RAW_TOOL_ERROR)
        self.assertEqual(
            self.run_main(clean, extra=["--text-base", "nonsense"]), check_fw.RAW_TOOL_ERROR
        )
        with tempfile.TemporaryDirectory() as tmp:
            missing = str(Path(tmp, "missing.bin"))
            old = sys.argv
            sys.argv = ["check-msvdx-fw.py", "--raw-text", missing]
            try:
                with contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(check_fw.main(), check_fw.RAW_TOOL_ERROR)
            finally:
                sys.argv = old

    def test_flow_ends_reset_constants(self):
        # A constant set before a return must not reach code after it (entered
        # through a jump table or a data pointer).
        body = (
            "    LI   D0Ar6, MTX_REG_WINDOW + MSVDX_MMU_CONTROL0\n"
            "    MOV  D0Ar6, D0Ar6\n"
            "    MOV  PC, D1RtP\n"
            "    SETD [D0Ar6], D0Re0"
        )
        scan = check_fw.raw_scan(tiny_image(body).text, check_fw.mtx.TEXT_BASE)
        self.assertEqual((scan["violations"], len(scan["computed"])), ([], 1))

    def test_data_pointer_into_text_is_a_target(self):
        body = (
            "    LI   D0Ar6, MTX_REG_WINDOW + MSVDX_MMU_CONTROL0\n"
            "    MOV  D0Ar6, D0Ar6\n"
            "entry:\n"
            "    SETD [D0Ar6], D0Re0\n"
            "    B    halt\n.data\nhandler: .word entry\n.text"
        )
        image = tiny_image(body)
        with_data = self.raw_scan(image)
        self.assertEqual(len(with_data["computed"]), 1)

    def raw_scan(self, image):
        return check_fw.raw_scan(image.text, check_fw.mtx.TEXT_BASE, image.data, image.data_base)


if __name__ == "__main__":
    unittest.main()
