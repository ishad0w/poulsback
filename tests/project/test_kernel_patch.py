# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Check every series' patch framing and run the display fixtures against the locked Linux source
of the series in POULSBACK_CHECK_LINUX_SOURCE (make check-series: each)."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from kernel_fixture import source_series
import kernel_source

PATCHES = {s: ROOT / "kernel/linux" / s / "gma500.patch" for s in kernel_source.all_series()}
HEADER = re.compile(r"@@ -\d+(?:,(\d+))? \+\d+(?:,(\d+))? @@")
PCI_ENTRY = re.compile(r"\{\s*(?:PCI_DEVICE\()?(0x[0-9a-f]+),\s*(0x[0-9a-f]+)[,)]")


def patched_hunks(patch, name):
    """The patched side of every hunk of `name`: context and added lines."""
    hunks, target = [], None
    for line in patch.read_text().splitlines():
        if line.startswith("+++ "):
            target = line[len("+++ b/") :]
        elif target != name:
            continue
        elif line.startswith("@@ "):
            hunks.append([])
        elif hunks and line[:1] in (" ", "+"):
            hunks[-1].append(line[1:])
    return hunks


class KernelPatch(unittest.TestCase):
    def test_only_the_qualified_chips_bind(self):
        # HW-GMA600-001: Poulsbo's GMA 500 IDs (8109 untested), Oak Trail's GMA 600 IDs and
        # Tunnel Creek's 4108 with its own ops (HW-TNC-002). No other gma500 ID probes.
        linux = self.locked_source()
        patch = str(PATCHES[source_series(linux)])
        with tempfile.TemporaryDirectory(prefix="poulsback-pciidlist-") as directory:
            tree = Path(directory) / "gma500"
            shutil.copytree(linux / "drivers/gpu/drm/gma500", tree)
            subprocess.run(
                ["patch", "--batch", "--fuzz=0", "--quiet", "-p1", "-i", patch],
                cwd=tree,
                check=True,
            )
            source = (tree / "psb_drv.c").read_text()
        start = source.index("static const struct pci_device_id pciidlist[] = {")
        table = source[start : source.index("};", start)]
        self.assertEqual(
            PCI_ENTRY.findall(table),
            [("0x8086", "0x8108"), ("0x8086", "0x8109")]
            + [("0x8086", "0x%04x" % d) for d in range(0x4100, 0x4109)],
        )
        self.assertEqual(table.count("&psb_chip_ops"), 2)
        self.assertEqual(table.count("&oaktrail_chip_ops"), 8)
        self.assertEqual(table.count("&tnc_chip_ops"), 1)
        self.assertLess(table.index("0x4107"), table.index("&tnc_chip_ops"))

    def locked_source(self):
        source = os.environ.get("POULSBACK_CHECK_LINUX_SOURCE")
        if source is None:
            self.fail("Run make check-project-tests to prepare the locked Linux source")
        return Path(source)

    def run_source_check(self, tool, prefix):
        with tempfile.TemporaryDirectory(prefix=prefix) as directory:
            result = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    str(ROOT / "tools" / tool),
                    "--linux-source",
                    str(self.locked_source()),
                    "--output",
                    str(Path(directory) / "out"),
                ],
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_requester_and_display_domains_execute_with_the_locked_source(self):
        self.run_source_check("check-display-gtt.py", "poulsback-requester-domains-")

    def test_legacy_display_writes_equal_the_golden_sequence(self):
        # The display path's gate: the patched legacy CRTC, plane, cursor and LVDS bodies
        # write tests/kernel/display-modeset.golden for every recorded scenario.
        self.run_source_check("check-display-modeset.py", "poulsback-display-modeset-")

    def test_every_hunk_accounts_for_removed_and_added_source(self):
        for series, patch in PATCHES.items():
            self.check_hunks(series, patch.read_text().splitlines())

    def check_hunks(self, series, lines):
        hunks = 0
        for index, line in enumerate(lines):
            match = HEADER.match(line)
            if not match:
                continue
            hunks += 1
            old = new = 0
            for record in lines[index + 1 :]:
                if record.startswith(("@@ ", "diff ", "--- ", "+++ ")) or not record:
                    break
                if record.startswith(" "):
                    old += 1
                    new += 1
                elif record.startswith("-"):
                    old += 1
                elif record.startswith("+"):
                    new += 1
                else:
                    self.assertEqual(record, r"\ No newline at end of file")
            with self.subTest(series, line=index + 1, header=line):
                self.assertEqual(
                    (old, new), tuple(int(n) if n is not None else 1 for n in match.groups())
                )
        self.assertGreater(hunks, 0)

    def test_fb_create_hands_poulsback_bos_and_overlay_yuv_to_poulsback_framebuffer(self):
        # docs/internals/kernel/display.md: ADDFB2 hands every poulsback BO, and every overlay YUV
        # format over gma500's own object (a dumb buffer), to poulsback_framebuffer, whose
        # refusals tests/kernel/test_poulsback_framebuffer.c checks.
        for series, patch in PATCHES.items():
            body = "\n".join("\n".join(h) for h in patched_hunks(patch, "framebuffer.c"))
            with self.subTest(series):
                self.assertRegex(
                    body,
                    r"if \(poulsback_bo_is_object\(obj\) \|\| "
                    r"poulsback_framebuffer_yuv\(cmd->pixel_format\)\)(?: \{)?"
                    r"\s*fb = poulsback_framebuffer_create\(dev, obj, cmd\);",
                )

    def tunnel_creek(self, name):
        """The patched side of NAME's hunks, one text for each series."""
        return [
            "\n".join("\n".join(hunk) for hunk in patched_hunks(patch, name))
            for patch in PATCHES.values()
        ]

    def own_function(self, start):
        """The body of Tunnel Creek's own function whose first line begins with START."""
        text = (ROOT / "kernel/integration/poulsback_tunnel_creek.c").read_text()
        begin = text.index("\n" + start)
        return text[begin : text.index("\n}\n", begin)]

    def test_tunnel_creek_reads_no_foreign_bus_and_has_its_own_video_setup(self):
        # HW-TNC-002: 4108's panel DDC is the LPC GPIO pair, never the system's
        # I2C adapter i2c_bus. HW-TNC-011: its MSVDX is no Oak Trail one, though
        # IS_MRST() holds for 4108 too, so its branch comes first.
        for lvds in self.tunnel_creek("oaktrail_lvds.c"):
            self.assertIn(
                "\ti2c_adap = IS_TNC(dev) ? NULL : i2c_get_adapter(dev_priv->ops->i2c_bus);", lvds
            )
        video = (ROOT / "kernel/video/poulsback_msvdx_hw.c").read_text()
        start = video.index("int poulsback_msvdx_hw_map(struct drm_device *dev,")
        body = video[start : video.index("\n}\n", start)]
        own = body.index("\tif (IS_TNC(dev)) {\n\t\thw->chip = MSVDX_FW_CHIP_TUNNEL_CREEK;")
        self.assertLess(own, body.index("IS_MRST(dev)"))

    def test_tunnel_creek_maps_only_its_display_function_without_asle_or_rotation(self):
        # HW-TNC-004: on 4108 device 3 is mapped only as 8086:8182 with a BAR, the OpRegion never
        # arms ASLE (4108 drives no backlight), and its plane
        # gets no rotation property (the plane bit is measured on Oak Trail only).
        for drv in self.tunnel_creek("psb_drv.c"):
            aux = drv.index("dev_priv->aux_pdev->device != 0x8182")
            self.assertIn("IS_TNC(dev)", drv[aux - 200 : aux])
            self.assertLess(aux, drv.index("\t\tif (dev_priv->aux_pdev) {", aux))
        for opregion in self.tunnel_creek("opregion.c"):
            self.assertIn("\tif (asle && system_opregion && !IS_TNC(dev)) {", opregion)
        plane = (ROOT / "kernel/display/poulsback_display_psb_source.c").read_text()
        start = plane.index(
            "int poulsback_display_psb_plane_init(struct drm_plane *primary, int pipe)"
        )
        self.assertIn(
            "\tif (ret || IS_PSB(primary->dev) || IS_TNC(primary->dev) || pipe)\n\t\treturn ret;",
            plane[start : plane.index("\n}\n", start)],
        )

    def test_tunnel_creek_makes_no_console_over_a_table_of_its_own(self):
        # HW-TNC-005: a GTT that the driver owns has no stolen memory for the console; a table in
        # system RAM is no firmware's.
        for series, patch in PATCHES.items():
            with self.subTest(series):
                gate = (
                    "+\tif (!dev_priv->tnc_gtt_table) {\n+\t\tret = psb_fbdev_init(dev);\n"
                    if series == "6.1"  # its console is gma500's own, not a DRM client
                    else "+\tif (to_drm_psb_private(dev)->tnc_gtt_table)\n+\t\treturn 0;\n"
                )
                self.assertIn(gate, patch.read_text())
        for gtt in self.tunnel_creek("gtt.c"):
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
        for lvds in self.tunnel_creek("oaktrail_lvds.c"):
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
        for crtc in self.tunnel_creek("oaktrail_crtc.c"):
            gate = crtc.index(
                "\tif (IS_TNC(dev)) {\n\t\tif (mode != DRM_MODE_DPMS_OFF)\n"
                "\t\t\ttnc_fifo(dev);\n\t\tgoto underrun;\n\t}\n"
            )
            self.assertLess(
                gate, crtc.index("spin_lock_irqsave(&dev_priv->poulsback_fifo_lock", gate)
            )
            self.assertEqual(crtc.count("\tif (IS_TNC(dev)) /* HW-TNC-007"), 2)
            self.assertEqual(crtc.count("\t\tREG_WRITE(map->fp1, fp);\n"), 2)

    def test_tunnel_creek_gmbus_never_bit_bangs(self):
        # HW-TNC-008: on 4108 the GMBUS has no GPIO adapter, no bit-bang fallback and no
        # client probing.
        for gmbus in self.tunnel_creek("intel_gmbus.c"):
            self.assertIn("\t\tbus->hw_only = IS_TNC(dev);\n", gmbus)
            self.assertIn(
                "bus->force_bit = bus->hw_only ? NULL : intel_gpio_create(dev_priv, i);", gmbus
            )
            # Linux 6.12 and later have no I2C class for DDC.
            if "adapter.class" in gmbus:
                self.assertIn("bus->adapter.class = bus->hw_only ? 0 : I2C_CLASS_DDC;", gmbus)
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
        for sdvo in self.tunnel_creek("psb_intel_sdvo.c"):
            # The proxy calls the port's transfer itself, past the I2C core's check.
            self.assertIn("\tsdvo->ddc.quirks = sdvo->i2c->quirks;\n", sdvo)

    def test_tunnel_creek_leaves_bus_0_to_its_companion(self):
        # HW-TNC-008: each bus of the driver has a number of its own there, the first free one elsewhere.
        for header in self.tunnel_creek("psb_drv.h"):
            numbers = dict(re.findall(r"(?m)^#define (TNC_I2C_\w+) (\d+)", header))
            self.assertEqual(
                numbers,
                {"TNC_I2C_GMBUS": "32", "TNC_I2C_SDVO_DDC": "40", "TNC_I2C_LVDS_DDC": "41"},
            )
        for lvds in self.tunnel_creek("oaktrail_lvds_i2c.c"):
            self.assertIn(
                "\tif (IS_TNC(dev)) {\n\t\tchan->base.nr = TNC_I2C_LVDS_DDC;\n"
                "\t\tret = i2c_bit_add_numbered_bus(&chan->base);\n\t} else {\n"
                "\t\tret = i2c_bit_add_bus(&chan->base);\n",
                lvds,
            )

    def test_after_the_preamble_only_whole_file_sections_follow(self):
        # GNU patch ends a file's section at any line that is not in a hunk and skips that
        # file's later hunks without a message (--batch --fuzz=0, tools/build-kernel.py). A section is
        # an optional `diff` line, `---`, `+++` and whole hunks; a stray `diff` line between
        # hunks drops the rest the same way.
        for series, patch in PATCHES.items():
            with self.subTest(series):
                self.check_sections(patch.read_text().splitlines())

    def check_sections(self, lines):
        index = next(i for i, line in enumerate(lines) if line.startswith(("diff ", "--- ")))
        prefixes = (("diff ", "d"), ("--- ", "m"), ("+++ ", "p"))
        kinds, starts = [], []
        while index < len(lines):
            line = lines[index]
            starts.append(index + 1)
            index += 1
            match = HEADER.match(line)
            if not match:
                kinds.append(next((k for p, k in prefixes if line.startswith(p)), "x"))
                continue
            old, new = (int(n) if n is not None else 1 for n in match.groups())
            while index < len(lines) and (
                (old or new) and lines[index][:1] in (" ", "-", "+") or lines[index][:1] == "\\"
            ):
                old -= lines[index][:1] in (" ", "-")
                new -= lines[index][:1] in (" ", "+")
                index += 1
            kinds.append("h" if (old, new) == (0, 0) else "x")
        sequence = "".join(kinds)
        whole = re.match(r"(?:d?mph+)*", sequence).end()
        if whole < len(sequence):
            self.fail("line %d: %r" % (starts[whole], lines[starts[whole] - 1]))


if __name__ == "__main__":
    unittest.main()
