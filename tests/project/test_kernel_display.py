# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""kernel/gma500: the chips it binds, its hand-over of framebuffers, Tunnel Creek's branches, and the
display fixtures on every kernel series (make check-series: on the one in POULSBACK_CHECK_SERIES)."""

from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from kernel_fixture import for_series
import kernel_source

GMA500 = ROOT / "kernel/gma500"
PCI_ENTRY = re.compile(r"\{\s*(?:PCI_DEVICE\()?(0x[0-9a-f]+),\s*(0x[0-9a-f]+)[,)]")


class KernelDisplay(unittest.TestCase):
    def test_only_the_qualified_chips_bind(self):
        # HW-GMA600-001: Poulsbo's GMA 500 IDs (8109 untested), Oak Trail's GMA 600 IDs,
        # Tunnel Creek's 4108 with its own ops (HW-TNC-002) and Cedar Trail's as Linux's gma500
        # lists them; no other ID probes until a change adds it.
        source = (GMA500 / "psb_drv.c").read_text()
        start = source.index("static const struct pci_device_id pciidlist[] = {")
        table = source[start : source.index("};", start)]
        self.assertEqual(
            PCI_ENTRY.findall(table),
            [("0x8086", "0x8108"), ("0x8086", "0x8109")]
            + [("0x8086", "0x%04x" % d) for d in range(0x4100, 0x4109)]
            + [("0x8086", "0x%04x" % d) for d in range(0x0BE0, 0x0BF0)],
        )
        self.assertEqual(table.count("&psb_chip_ops"), 2)
        self.assertEqual(table.count("&oaktrail_chip_ops"), 8)
        self.assertEqual(table.count("&tnc_chip_ops"), 1)
        self.assertLess(table.index("0x4107"), table.index("&tnc_chip_ops"))
        self.assertEqual(table.count("&cdv_chip_ops"), 16)

    def test_cedar_trail_asks_for_the_decoder_power(self):
        # docs/internals/video/va-driver.md, "Decoder record": no record without the msvdx_power
        # call that refuses an open power port.
        source = (GMA500 / "cdv_device.c").read_text()
        start = source.index("const struct psb_ops cdv_chip_ops = {")
        ops = source[start : source.index("\n};", start)]
        self.assertIn(".msvdx = &poulsback_msvdx_cedarview,", ops)
        self.assertIn(".msvdx_power = cdv_msvdx_power,", ops)

    def run_fixture(self, tool):
        def run(series):
            with tempfile.TemporaryDirectory(prefix="poulsback-display-") as directory:
                output = str(Path(directory) / "out")
                return subprocess.run(
                    [sys.executable, "-I", "-B", str(ROOT / "tools" / tool)]
                    + ["--series", series, "--output", output],
                    capture_output=True,
                    text=True,
                    timeout=300 * int(os.environ.get("POULSBACK_CPU_TIME_SCALE", "1")),
                )

        chosen = os.environ.get("POULSBACK_CHECK_SERIES")
        every = [chosen] if chosen else kernel_source.all_series()
        with ThreadPoolExecutor(min(len(every), os.cpu_count() or 1)) as pool:
            for series, result in zip(every, pool.map(run, every)):
                with self.subTest(series):
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_requester_and_display_domains_execute(self):
        self.run_fixture("check-display-gtt.py")

    def test_legacy_display_writes_equal_the_golden_sequence(self):
        # The display path's gate: the legacy CRTC, plane, cursor and LVDS bodies
        # write tests/kernel/display-modeset.golden for every recorded scenario.
        self.run_fixture("check-display-modeset.py")

    def test_fb_create_hands_poulsback_bos_and_overlay_yuv_to_poulsback_framebuffer(self):
        # docs/internals/kernel/display.md: ADDFB2 hands every poulsback BO, and every overlay YUV
        # format over gma500's own object (a dumb buffer), to poulsback_framebuffer, whose
        # refusals tests/kernel/test_poulsback_framebuffer.c checks.
        self.assertRegex(
            (GMA500 / "framebuffer.c").read_text(),
            r"if \(poulsback_bo_is_object\(obj\) \|\| "
            r"poulsback_framebuffer_yuv\(cmd->pixel_format\)\)(?: \{)?"
            r"\s*fb = poulsback_framebuffer_create\(dev, obj, cmd\);",
        )

    def own_function(self, start):
        """The body of Tunnel Creek's own function whose first line begins with START."""
        text = (ROOT / "kernel/integration/poulsback_tunnel_creek.c").read_text()
        begin = text.index("\n" + start)
        return text[begin : text.index("\n}\n", begin)]

    def test_tunnel_creek_reads_no_foreign_bus_and_has_its_own_video_setup(self):
        # HW-TNC-002: 4108's panel DDC is the LPC GPIO pair, never the system's
        # I2C adapter 1. HW-TNC-011: its MSVDX is no Oak Trail one: it has a
        # decoder record of its own, without power islands and the 1280 stride.
        self.assertIn(
            "\ti2c_adap = IS_TNC(dev) ? NULL : i2c_get_adapter(1);",
            (GMA500 / "oaktrail_lvds.c").read_text(),
        )
        video = (ROOT / "kernel/video/poulsback_msvdx_hw.c").read_text()
        start = video.index("poulsback_msvdx_tunnel_creek = {")
        record = video[start : video.index("\n};\n", start)]
        self.assertIn(".vdc_clock_gate = MSVDX_VDC_CLOCKGATING_DISABLE,", record)
        self.assertNotIn(".power_islands", record)
        self.assertNotIn("STRIDE_1280", record)
        ops = (ROOT / "kernel/integration/poulsback_tunnel_creek.c").read_text()
        self.assertIn("\t.msvdx = &poulsback_msvdx_tunnel_creek,\n", ops)

    def test_tunnel_creek_maps_only_its_display_function_without_asle_or_rotation(self):
        # HW-TNC-004: on 4108 device 3 is mapped only as 8086:8182 with a BAR, the OpRegion never
        # arms ASLE (4108 drives no backlight), and its plane
        # gets no rotation property (the plane bit is measured on Oak Trail only).
        self.assertIn(
            "oaktrail_aux_setup(dev, tnc_aux_function(dev))",
            self.own_function("static int tnc_chip_setup("),
        )
        opregion = (GMA500 / "opregion.c").read_text()
        self.assertIn("\tif (asle && system_opregion && !IS_TNC(dev)) {", opregion)
        ops = (ROOT / "kernel/integration/poulsback_tunnel_creek.c").read_text()
        ops = ops[ops.index("const struct psb_ops tnc_chip_ops = ") :]
        self.assertIn(".plane_surf = true,", ops)
        self.assertNotIn(".rotate_mask", ops)
        self.assertIn(".overlay = POULSBACK_OVERLAY_TUNNEL_CREEK,", ops)

    def test_tunnel_creek_makes_no_console_over_a_table_of_its_own(self):
        # HW-TNC-005: a GTT that the driver owns has no stolen memory for the console; a table in
        # system RAM is no firmware's.
        self.assertIn(
            "\tif (to_drm_psb_private(dev)->tnc_gtt_table)\n\t\treturn 0;\n",
            (GMA500 / "fbdev.c").read_text(),
        )
        self.assertIn(
            "\tif (!dev_priv->tnc_gtt_table) {\n\t\tret = psb_fbdev_init(dev);\n",
            (GMA500 / "fbdev_6_1.c").read_text(),
        )
        gtt = (GMA500 / "gtt.c").read_text()
        self.assertIn("if (IS_TNC(dev) && !tnc_gtt_firmware_root(dev_priv))", gtt)

    def test_tunnel_creek_unlocks_the_panel_and_powers_it_down_on_reset(self):
        # HW-TNC-006: on 4108 PP_CONTROL takes the unlock word before the LVDS port word and
        # before each power-target write, and bit 1 (power down on reset) follows each.
        prepare = self.own_function("u32 tnc_lvds_prepare(")
        self.assertLess(
            prepare.index("\tREG_WRITE(PP_CONTROL, TNC_PANEL_UNLOCK);"),
            prepare.index(
                "return tnc_lvds_port(REG_READ(LVDS), panel ? panel->flags : mode->flags,"
            ),
        )
        gate = "\tif (IS_TNC(dev))\n\t\tREG_WRITE(PP_CONTROL, "
        lvds = (GMA500 / "oaktrail_lvds.c").read_text()
        self.assertLess(
            lvds.index("\t\tlvds_port = tnc_lvds_prepare(encoder, adjusted_mode);"),
            lvds.index("\tREG_WRITE(LVDS, lvds_port);"),
        )
        self.assertIn(
            gate + "TNC_PANEL_UNLOCK);\n"
            "\tREG_WRITE(PP_CONTROL, (REG_READ(PP_CONTROL) & ~POWER_TARGET_ON) |\n"
            "\t\t  (on ? POWER_TARGET_ON : 0));\n"
            + gate
            + "REG_READ(PP_CONTROL) | POWER_DOWN_ON_RESET);\n",
            lvds,
        )
        # Nothing else in the file writes the power target.
        self.assertEqual(lvds.count("REG_WRITE(PP_CONTROL,"), 3)

    def test_tunnel_creek_arbitrates_by_the_running_pipes_and_mirrors_fp1(self):
        # HW-TNC-007: on 4108 a pipe coming on writes the arbitration from both pipes'
        # state, the display priority bits and the watermarks, and no chicken bit; DPMS off
        # writes none of the FIFO registers; FP1 takes FP0's value at both FP0 writes. Other IDs
        # keep the shared split under the FIFO lock.
        fifo = self.own_function("void tnc_fifo(")
        for write in (
            "TNC_DISPLAY_PRIORITY, REG_READ(TNC_DISPLAY_PRIORITY) | 0x3f0",
            "DSPFW1, 0x3f8f0404",
            "DSPFW2, 0x04040f04",
            "DSPFW3, 0x0",
            "DSPFW4, 0x04040404",
            "DSPFW5, 0x04040404",
            "DSPFW6, 0x78",
        ):
            self.assertIn("\tREG_WRITE(" + write + ");", fifo)
        self.assertIn(
            "\tREG_WRITE(DSPARB, tnc_dsparb(REG_READ(PIPEACONF) & PIPEACONF_ENABLE,", fifo
        )
        self.assertLess(fifo.index("spin_lock_irqsave("), fifo.index("REG_READ(PIPEACONF)"))
        self.assertNotIn("DSPCHICKENBIT", fifo)
        crtc = (GMA500 / "oaktrail_crtc.c").read_text()
        gate = crtc.index(
            "\tif (IS_TNC(dev)) {\n\t\tif (mode != DRM_MODE_DPMS_OFF)\n"
            "\t\t\ttnc_fifo(dev);\n\t\tgoto underrun;\n\t}\n"
        )
        self.assertLess(gate, crtc.index("spin_lock_irqsave(&dev_priv->poulsback_fifo_lock", gate))
        self.assertEqual(crtc.count("\tif (IS_TNC(dev)) /* HW-TNC-007"), 2)
        self.assertEqual(crtc.count("\t\tREG_WRITE(map->fp1, fp);\n"), 2)

    def test_tunnel_creek_gmbus_never_bit_bangs(self):
        # HW-TNC-008: on 4108 the GMBUS has no GPIO adapter, no bit-bang fallback and no
        # client probing.
        gmbus = (GMA500 / "intel_gmbus.c").read_text()
        self.assertIn("\t\tbus->hw_only = IS_TNC(dev);\n", gmbus)
        self.assertIn(
            "bus->force_bit = bus->hw_only ? NULL : intel_gpio_create(dev_priv, i);", gmbus
        )
        self.assertIn(
            "\t\tif (!bus->hw_only)\n\t\t\tpoulsback_i2c_class_ddc(&bus->adapter);\n", gmbus
        )
        # A longer message would run into the command's other bits.
        self.assertIn("\t.max_read_len = 256,\n\t.max_write_len = 256,\n", gmbus)
        self.assertIn(
            "\t\tif (bus->hw_only) {\n\t\t\tbus->adapter.quirks = &tnc_gmbus_quirks;\n"
            "\t\t\tbus->adapter.nr = TNC_I2C_GMBUS + i;\n"
            "\t\t\tret = i2c_add_numbered_adapter(&bus->adapter);\n\t\t} else {\n"
            "\t\t\tret = i2c_add_adapter(&bus->adapter);\n",
            gmbus,
        )
        fallback = gmbus.index("\tif (bus->hw_only) {")
        self.assertIn("return -ETIMEDOUT;", gmbus[fallback : gmbus.index("\n\t}\n", fallback)])
        self.assertLess(
            fallback, gmbus.index('DRM_INFO("GMBUS timed out, falling back to bit banging')
        )
        sdvo = (GMA500 / "psb_intel_sdvo.c").read_text()
        # The proxy calls the port's transfer itself, past the I2C core's check.
        self.assertIn("\tsdvo->ddc.quirks = sdvo->i2c->quirks;\n", sdvo)

    def test_tunnel_creek_leaves_bus_0_to_its_companion(self):
        # HW-TNC-008: each bus of the driver has a number of its own there, the first free one elsewhere.
        header = (GMA500 / "psb_drv.h").read_text()
        self.assertEqual(
            dict(re.findall(r"(?m)^#define (TNC_I2C_\w+) (\d+)", header)),
            {"TNC_I2C_GMBUS": "32", "TNC_I2C_SDVO_DDC": "40", "TNC_I2C_LVDS_DDC": "41"},
        )
        self.assertIn(
            "\tif (IS_TNC(dev)) {\n\t\tchan->base.nr = TNC_I2C_LVDS_DDC;\n"
            "\t\tret = i2c_bit_add_numbered_bus(&chan->base);\n\t} else {\n"
            "\t\tret = i2c_bit_add_bus(&chan->base);\n",
            (GMA500 / "oaktrail_lvds_i2c.c").read_text(),
        )

    def test_a_series_source_keeps_only_its_own_branches(self):
        text = (
            "a\n#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)\nnew\n#ifdef X\nx\n#endif\n"
            "#else\nold\n#endif\n#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)\noldest\n#endif\n"
        )
        self.assertEqual(for_series(text, "6.12"), "a\nnew\n#ifdef X\nx\n#endif\n")
        self.assertEqual(for_series(text, "6.6"), "a\nold\n")
        self.assertEqual(for_series(text, "6.1"), "a\nold\noldest\n")
        with self.assertRaisesRegex(ValueError, "version condition"):
            for_series("#if LINUX_VERSION_CODE > KERNEL_VERSION(6, 6, 0)\n#endif\n", "6.6")


if __name__ == "__main__":
    unittest.main()
