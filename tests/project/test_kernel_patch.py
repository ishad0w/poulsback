# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Check patch framing and run display fixtures against the locked Linux sources."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


PATCH = Path(__file__).resolve().parents[2] / "kernel/linux/6.1/gma500.patch"
HEADER = re.compile(r"@@ -\d+(?:,(\d+))? \+\d+(?:,(\d+))? @@")
PCI_ENTRY = re.compile(r"\{\s*(0x[0-9a-f]+),\s*(0x[0-9a-f]+),")


def patched_hunks(name):
    """The patched side of every hunk of `name`: context and added lines."""
    hunks, target = [], None
    for line in PATCH.read_text().splitlines():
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
        # HW-GMA600-001: Poulsbo's GMA 500 IDs (8109 untested), Oak Trail's GMA 600 IDs
        # and Tunnel Creek's 4108 with its own ops (HW-TNC-002); no other gma500 ID probes.
        gma500 = self.locked_source() / "drivers/gpu/drm/gma500"
        with tempfile.TemporaryDirectory(prefix="poulsback-pciidlist-") as directory:
            tree = Path(directory) / "gma500"
            shutil.copytree(gma500, tree)
            subprocess.run(
                ["patch", "--batch", "--fuzz=0", "--quiet", "-p1", "-i", str(PATCH)],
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
                    str(PATCH.parents[3] / "tools" / tool),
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
        lines = PATCH.read_text().splitlines()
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
            with self.subTest(line=index + 1, header=line):
                self.assertEqual(
                    (old, new), tuple(int(n) if n is not None else 1 for n in match.groups())
                )
        self.assertGreater(hunks, 0)

    def test_fb_create_hands_poulsback_bos_and_overlay_yuv_to_poulsback_framebuffer(self):
        # docs/internals/kernel/display.md: ADDFB2 hands every poulsback BO, and every overlay YUV
        # format over gma500's own object (a dumb buffer), to poulsback_framebuffer, whose
        # refusals tests/kernel/test_poulsback_framebuffer.c checks.
        body = "\n".join("\n".join(hunk) for hunk in patched_hunks("framebuffer.c"))
        self.assertRegex(
            body,
            r"if \(poulsback_bo_is_object\(obj\) \|\| "
            r"poulsback_framebuffer_yuv\(cmd->pixel_format\)\) \{"
            r"\s*fb = poulsback_framebuffer_create\(dev, obj, cmd\);",
        )

    def test_tunnel_creek_reads_no_foreign_bus_and_maps_no_video(self):
        # HW-TNC-002: 4108's panel DDC is the LPC GPIO pair, never the system's
        # I2C adapter i2c_bus; its MSVDX is refused before power or MMIO.
        lvds = "\n".join("\n".join(hunk) for hunk in patched_hunks("oaktrail_lvds.c"))
        self.assertIn(
            "\ti2c_adap = IS_TNC(dev) ? NULL : i2c_get_adapter(dev_priv->ops->i2c_bus);", lvds
        )
        video = (PATCH.parents[3] / "kernel/video/poulsback_msvdx_hw.c").read_text()
        start = video.index("int poulsback_msvdx_hw_map(struct drm_device *dev,")
        body = video[start : video.index("\n}\n", start)]
        refusal = body.index("\tif (IS_TNC(dev))\n\t\treturn POULSBACK_REFUSE(-ENODEV);")
        self.assertLess(refusal, body.index("psb_msvdx_power(dev, true)"))
        self.assertLess(refusal, body.index("ioremap("))

    def test_tunnel_creek_maps_only_its_display_function_without_asle_or_rotation(self):
        # HW-TNC-004: on 4108 device 3 is mapped only as 8086:8182 with a BAR, the OpRegion never
        # arms ASLE (PIPEBSTAT lives on device 3, and 4108 drives no backlight), and its plane
        # gets no rotation property (the plane bit is measured on Oak Trail only).
        drv = "\n".join("\n".join(hunk) for hunk in patched_hunks("psb_drv.c"))
        aux = drv.index("dev_priv->aux_pdev->device != 0x8182")
        self.assertIn("IS_TNC(dev)", drv[aux - 200 : aux])
        self.assertLess(aux, drv.index("\t\tif (dev_priv->aux_pdev) {", aux))
        opregion = "\n".join("\n".join(hunk) for hunk in patched_hunks("opregion.c"))
        self.assertIn("\tif (asle && system_opregion && !IS_TNC(dev)) {", opregion)
        plane = (PATCH.parents[3] / "kernel/display/poulsback_display_psb_source.c").read_text()
        start = plane.index(
            "int poulsback_display_psb_plane_init(struct drm_plane *primary, int pipe)"
        )
        self.assertIn(
            "\tif (ret || IS_PSB(primary->dev) || IS_TNC(primary->dev) || pipe)\n\t\treturn ret;",
            plane[start : plane.index("\n}\n", start)],
        )

    def test_tunnel_creek_unlocks_the_panel_registers_before_each_write(self):
        # HW-TNC-006: on 4108 PP_CONTROL takes the unlock word before the LVDS port word and
        # before each power-target write, and the port word is the vendor driver's.
        lvds = "\n".join("\n".join(hunk) for hunk in patched_hunks("oaktrail_lvds.c"))
        unlock = "\t\tREG_WRITE(PP_CONTROL, TNC_PANEL_UNLOCK);\n"
        port = lvds.index("\tREG_WRITE(LVDS, lvds_port);")
        gate = lvds.rindex("\tif (IS_TNC(dev)) {\n" + unlock, 0, port)
        self.assertIn(
            "lvds_port = tnc_lvds_port(REG_READ(LVDS), adjusted_mode->flags,", lvds[gate:port]
        )
        guarded = "\t\tif (IS_TNC(dev)) /* HW-TNC-006 */\n\t\t\tREG_WRITE(PP_CONTROL, TNC_PANEL_UNLOCK);\n"
        self.assertEqual(lvds.count(guarded + "\t\tREG_WRITE(PP_CONTROL, REG_READ(PP_CONTROL)"), 2)

    def test_tunnel_creek_sets_power_down_on_reset_after_each_power_target(self):
        # HW-TNC-006: on 4108 PP_CONTROL bit 1 follows each power-target write, as the
        # vendor driver's masked write after its target write.
        lvds = "\n".join("\n".join(hunk) for hunk in patched_hunks("oaktrail_lvds.c"))
        reset = (
            "\t\tif (IS_TNC(dev)) /* HW-TNC-006 */\n"
            "\t\t\tREG_WRITE(PP_CONTROL, REG_READ(PP_CONTROL) | POWER_DOWN_ON_RESET);\n"
        )
        for target in ("|\n\t\t\t  POWER_TARGET_ON);\n", "&\n\t\t\t  ~POWER_TARGET_ON);\n"):
            self.assertIn(target + reset, lvds)

    def test_tunnel_creek_arbitrates_by_the_other_plane_and_mirrors_fp1(self):
        # HW-TNC-007: on 4108 a plane coming on writes the arbitration from the other plane's
        # state, the display priority bits and EMGD's watermarks, and no chicken bit; DPMS off
        # writes none of the FIFO registers; FP1 takes FP0's value at both FP0 writes. Other IDs
        # keep the shared split under the FIFO lock.
        crtc = "\n".join("\n".join(hunk) for hunk in patched_hunks("oaktrail_crtc.c"))
        start = crtc.index("static u32 tnc_dsparb(u32 plane_b)")
        self.assertIn(
            "\treturn plane_b & DISPLAY_PLANE_ENABLE ? 0x3232 : 0x3fff;",
            crtc[start : crtc.index("\n}\n", start)],
        )
        gate = crtc.index("\tif (IS_TNC(dev)) {\n\t\tif (mode != DRM_MODE_DPMS_OFF) {\n")
        branch = crtc[gate : crtc.index("\t\tgoto underrun;\n\t}\n", gate)]
        self.assertIn("REG_WRITE(DSPARB, tnc_dsparb(REG_READ(DSPBCNTR)));", branch)
        self.assertIn(
            "REG_WRITE(TNC_DISPLAY_PRIORITY, REG_READ(TNC_DISPLAY_PRIORITY) | 0x3f0);", branch
        )
        for word in ("DSPFW1, 0x3f8f0404", "DSPFW2, 0x04040f04", "DSPFW6, 0x78"):
            self.assertIn("\t\t\tREG_WRITE(" + word + ");", branch)
        self.assertNotIn("DSPCHICKENBIT", branch)
        self.assertLess(gate, crtc.index("spin_lock_irqsave(&dev_priv->poulsback_fifo_lock", gate))
        self.assertEqual(crtc.count("\tif (IS_TNC(dev)) /* HW-TNC-007"), 2)
        self.assertEqual(crtc.count("\t\tREG_WRITE(map->fp1, fp);\n"), 2)

    def test_tunnel_creek_gmbus_never_bit_bangs_and_identifies_only(self):
        # HW-TNC-008: on 4108 the GMBUS has no GPIO adapter, no bit-bang fallback and no
        # client probing; the SDVO step sends GET_DEVICE_CAPS and creates nothing.
        gmbus = "\n".join("\n".join(hunk) for hunk in patched_hunks("intel_gmbus.c"))
        self.assertIn(
            "bus->force_bit = IS_TNC(dev) ? NULL : intel_gpio_create(dev_priv, i);", gmbus
        )
        self.assertIn("bus->adapter.class = IS_TNC(dev) ? 0 : I2C_CLASS_DDC;", gmbus)
        fallback = gmbus.index("\tif (IS_TNC(&dev_priv->dev)) {")
        self.assertIn("return -ETIMEDOUT;", gmbus[fallback : fallback + 160])
        self.assertLess(
            fallback, gmbus.index('DRM_INFO("GMBUS timed out, falling back to bit banging')
        )
        sdvo = "\n".join("\n".join(hunk) for hunk in patched_hunks("psb_intel_sdvo.c"))
        start = sdvo.index("void tnc_sdvo_identify(struct drm_device *dev)")
        body = sdvo[start : sdvo.index("\n}\n", start)]
        self.assertIn("psb_intel_sdvo_get_capabilities(sdvo, &caps)", body)
        for call in (
            "write_sdvox",
            "set_target",
            "set_active",
            "encoder_init",
            "connector_init",
            "REG_WRITE",
        ):
            self.assertNotIn(call, body)

    def test_after_the_preamble_only_whole_file_sections_follow(self):
        # GNU patch ends a file's section at any line that is not in a hunk and skips that
        # file's later hunks without a message (--batch --fuzz=0, tools/build-kernel.py). A section is
        # an optional `diff` line, `---`, `+++` and whole hunks; a stray `diff` line between
        # hunks drops the rest the same way.
        lines = PATCH.read_text().splitlines()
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
