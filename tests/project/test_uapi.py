# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The driver's own ioctls: one number each, and records that both word sizes lay out alike."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADERS = [
    ROOT / "include/uapi/poulsback" / name
    for name in ("poulsback_bo_uapi.h", "poulsback_exec_uapi.h", "poulsback_video_uapi.h")
]
WIDTHS = {"__u8": 1, "__u16": 2, "__s32": 4, "__u32": 4, "__s64": 8, "__u64": 8}


def text():
    """The headers without comments, a union as its first member, the one that spans it."""
    joined = "\n".join(path.read_text() for path in HEADERS)
    joined = re.sub(r"(?s)/\*.*?\*/|\\\n", " ", joined)
    return re.sub(r"\bunion \{\s*([^;}]*;)[^}]*\};", r"\1", joined)


def layouts(source, wide):
    """Each structure's {name: (size, alignment, offsets)}, a 64-bit field aligned to WIDE bytes."""
    found = {}
    for name, body in re.findall(r"\bstruct (\w+) \{([^}]*)\}", source):
        end, strictest, offsets = 0, 1, {}
        for declaration in body.split(";")[:-1]:
            kind, fields = re.fullmatch(r"\s*(?:struct )?(\w+)\s+(.*)", declaration, re.S).groups()
            size, alignment = found[kind][:2] if kind in found else (WIDTHS[kind], WIDTHS[kind])
            alignment = min(alignment, wide)
            for field in fields.split(","):
                label, count = re.fullmatch(r"\s*(\w+)(?:\[(\d+)\])?\s*", field).groups()
                end += -end % alignment
                offsets[label] = end
                end += size * int(count or 1)
            strictest = max(strictest, alignment)
        found[name] = end + -end % strictest, strictest, offsets
    return found


class Uapi(unittest.TestCase):
    def test_each_ioctl_has_a_number_of_its_own(self):
        source = text()
        ioctls = re.findall(
            r"#define (DRM_IOCTL_PB_\w+)\s+DRM_IOW?R?\(DRM_COMMAND_BASE \+ (\d+), struct (\w+)\)",
            source,
        )
        self.assertEqual(len(ioctls), source.count("#define DRM_IOCTL_"))
        numbers = sorted(int(number) for _, number, _ in ioctls)
        self.assertEqual(numbers, list(range(46, 46 + len(ioctls))))
        self.assertLessEqual({record for _, _, record in ioctls}, set(layouts(source, 8)))

    def test_records_are_alike_in_both_word_sizes(self):
        source = text()
        narrow, wide = layouts(source, 4), layouts(source, 8)
        self.assertEqual(len(wide), len(re.findall(r"\bstruct \w+ \{", source)))
        checked = (ROOT / "tests/kernel/test_uapi.c").read_text()
        for name, (size, _, offsets) in wide.items():
            with self.subTest(record=name):
                self.assertEqual((size, offsets), (narrow[name][0], narrow[name][2]))
                self.assertIn(f"sizeof(struct {name}) == {size}", checked)

    def test_a_record_that_differs_is_seen(self):
        source = "struct a { __u32 x; __u64 y; };\nstruct b { __u64 x; __u32 y[3]; };\n"
        self.assertEqual({n: v[0] for n, v in layouts(source, 4).items()}, {"a": 12, "b": 20})
        self.assertEqual({n: v[0] for n, v in layouts(source, 8).items()}, {"a": 16, "b": 24})


if __name__ == "__main__":
    unittest.main()
