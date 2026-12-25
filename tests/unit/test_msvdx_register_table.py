# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The validator's register table and its documented copy agree row for row."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "src/video/msvdx_validate.c"
DOC = ROOT / "docs/re/findings/msvdx-validator-registers.md"

SPACES = {"VAL_FE": "FE", "VAL_RENDEC": "RENDEC"}
CODECS = {
    "VAL_ANY": "any",
    "VAL_H264": "H.264",
    "VAL_VC1": "VC-1",
    "VAL_MPEG2": "MPEG-2",
    "VAL_MPEG4": "MPEG-4",
}
CLASSES = {
    "VAL_DATA": "data",
    "VAL_MODE": "mode",
    "VAL_ENTDEC": "entdec",
    "VAL_GEOMETRY": "geometry",
    "VAL_BOUND": "bound",
    "VAL_ADDR": "address",
    "VAL_ADDR_COL_CUR": "col-cur",
    "VAL_ADDR_COL_REF": "col-ref",
    "VAL_ADDR_BITPLANE": "bitplane",
}
ROW = re.compile(
    r"\{(VAL_FE|VAL_RENDEC),\s*(\w+),\s*(\w+),\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+),\s*(\w+),"
    r"\s*(VAL_REQ|0)\}"
)
# Classes whose every register a picture must write itself (no value from an
# earlier job): a missing VAL_REQ on such a row fails the test.
REQUIRED_CLASSES = {"entdec", "bound", "geometry", "address", "col-cur", "col-ref", "bitplane"}
# The MPEG-4 short-header PPS0: mpeg4_geometry_ok asks for it when SPS0 enables short headers.
OPTIONAL_ROWS = {("FE", "MPEG-4", 0x0E0C)}


def source_rows():
    text = SOURCE.read_text()
    body = text[text.index("/* REG-TABLE-BEGIN */") : text.index("/* REG-TABLE-END */")]
    rows = []
    matches = ROW.findall(body)
    # A row the pattern cannot parse would drop out of the comparison unseen.
    if len(matches) != body.count("{VAL_"):
        raise AssertionError("a source table row does not parse")
    for space, codecs, cls, lo, hi, pin, req in matches:
        pin_value = int(pin, 16) if pin.startswith("0x") else int(pin)
        rows.append(
            (
                SPACES[space],
                CODECS[codecs],
                CLASSES[cls],
                int(lo, 16),
                int(hi, 16),
                pin_value,
                req == "VAL_REQ",
            )
        )
    return rows


def doc_rows():
    rows = []
    for line in DOC.read_text().splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) != 9 or cells[0] not in ("FE", "RENDEC"):
            continue
        pin = 0 if cells[5] == "-" else int(cells[5], 16)
        rows.append(
            (
                cells[0],
                cells[1],
                cells[2],
                int(cells[3], 16),
                int(cells[4], 16),
                pin,
                cells[6] == "yes",
            )
        )
    return rows


class RegisterTable(unittest.TestCase):
    def test_every_row_documented(self):
        source, doc = source_rows(), doc_rows()
        self.assertGreater(len(source), 20)
        self.assertEqual(
            [r for r in source if r not in doc], [], "rows missing from the documented table"
        )
        self.assertEqual([r for r in doc if r not in source], [], "documented rows not in source")

    def test_every_doc_row_has_a_source(self):
        for line in DOC.read_text().splitlines():
            cells = [c.strip() for c in line.strip().strip("|").split("|")]
            if len(cells) == 9 and cells[0] in ("FE", "RENDEC"):
                self.assertTrue(cells[8], line)

    def test_value_carrying_classes_are_required(self):
        missing = [
            r
            for r in source_rows()
            if r[2] in REQUIRED_CLASSES and not r[6] and (r[0], r[1], r[3]) not in OPTIONAL_ROWS
        ]
        self.assertEqual(missing, [], "address, bound and entdec rows must be VAL_REQ")

    def test_rows_of_one_space_and_codec_go_upwards(self):
        # The validator's lookup returns the first row of the space and codec that holds a
        # register, reuses the last row matched, looks only at later rows for a higher register
        # and stops at the first row above it. That needs one row each, in rising order.
        def codecs(name):
            return {"H.264", "VC-1", "MPEG-2", "MPEG-4"} if name == "any" else {name}

        rows = source_rows()
        self.assertEqual([r for r in rows if r[3] > r[4]], [], "rows that end before they begin")
        clashes = [
            (a, b)
            for i, a in enumerate(rows)
            for b in rows[i + 1 :]
            if a[0] == b[0] and codecs(a[1]) & codecs(b[1]) and a[4] >= b[3]
        ]
        self.assertEqual(clashes, [], "overlapping or unsorted rows of one space and codec")


if __name__ == "__main__":
    unittest.main()
