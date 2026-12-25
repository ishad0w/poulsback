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
        # HW-GMA600-001: Poulsbo's GMA 500 IDs (8109 untested) and Oak Trail's GMA 600
        # IDs (not Tunnel Creek's 4108); no other gma500 ID probes until a change adds it.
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
            + [("0x8086", "0x%04x" % d) for d in range(0x4100, 0x4108)],
        )
        self.assertEqual(table.count("&psb_chip_ops"), 2)
        self.assertEqual(table.count("&oaktrail_chip_ops"), 8)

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
