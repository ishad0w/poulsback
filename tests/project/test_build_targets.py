# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The i686 build baseline and its ELF/ABI checks confer no runtime admission."""

import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "poulsback_build_targets", ROOT / "tools/build_targets.py"
)
targets = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(targets)


class BuildTargets(unittest.TestCase):
    def test_i686_baseline_is_explicit_and_not_native(self):
        self.assertEqual(
            targets.I686_CPU_FLAGS,
            (
                "-march=bonnell",
                "-mtune=bonnell",
                "-mfpmath=sse",
                "-mstackrealign",
                "-mmemcpy-strategy=unrolled_loop:64:align,libcall:-1:noalign",
            ),
        )
        self.assertEqual(targets.I686_LIBDIR, "lib/i386-linux-gnu")

    def test_scripts_read_the_baseline_from_the_helper(self):
        for name, expected in (
            ("cpu-flags", " ".join(targets.I686_CPU_FLAGS)),
            ("mesa-loop-flags", "-ftree-vectorize -funswitch-loops"),
            ("libdir", "lib/i386-linux-gnu"),
        ):
            done = subprocess.run(
                [sys.executable, "-I", "-B", str(ROOT / "tools/build_targets.py"), name],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertEqual(done.stdout, expected + "\n")

    def test_elf_rejects_amd64_and_x32(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "output"
            header = bytearray(52)
            header[:7] = b"\x7fELF\x01\x01\x01"
            struct.pack_into("<HHI", header, 16, 1, 3, 1)
            struct.pack_into("<H", header, 40, 52)
            path.write_bytes(header)
            self.assertEqual(targets.check_elf(path)["machine"], 3)
            for cls, machine in ((2, 62), (1, 62)):
                header[4] = cls
                struct.pack_into("<H", header, 18, machine)
                path.write_bytes(header)
                with self.assertRaises(ValueError):
                    targets.check_elf(path)

    def test_compile_assertions_cover_userspace_not_uname(self):
        for cpp in (False, True):
            source = targets.compiler_source(cpp)
            for term in (
                "__linux__",
                "__i386__",
                "sizeof(void *) == 4",
                "sizeof(long) == 4",
            ):
                self.assertIn(term, source)
            self.assertNotIn("uname", source)
            self.assertNotIn("__GLIBC__", source)

    def test_guard_is_libc_neutral_but_not_arch_neutral(self):
        # Alpine's musl never defines __GLIBC__: stub libc headers stand in for it.
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in (
                ("features.h", ""),
                ("stdint.h", "typedef __SIZE_TYPE__ size_t;\n"),
                ("string.h", "void *memcpy(void *, const void *, __SIZE_TYPE__);\n"),
            ):
                (Path(tmp) / name).write_text(text)
            cc = os.environ.get("CC", "cc")
            flags = ["-nostdinc", "-isystem", tmp]
            targets.check_compiler([cc, "-m32", *targets.I686_CPU_FLAGS, *flags])
            with self.assertRaisesRegex(ValueError, "i386"):
                targets.check_compiler([cc, "-m64", "-march=x86-64", *flags])

    def test_guard_accepts_only_the_bonnell_baseline_with_sse_math(self):
        cc = {False: os.environ.get("CC", "cc"), True: os.environ.get("CXX", "c++")}
        for cxx in (False, True):
            targets.check_compiler([cc[cxx], "-m32", *targets.I686_CPU_FLAGS], cxx)
            for flags, message in (
                ((), "Bonnell"),
                (("-march=i686", "-mtune=atom"), "Bonnell"),
                (("-march=bonnell", "-mno-movbe", "-mfpmath=sse"), "Bonnell"),
                (("-march=bonnell", "-mno-ssse3", "-mfpmath=sse"), "Bonnell"),
                (("-march=bonnell",), "x87"),
                (("-march=bonnell", "-mfpmath=387"), "x87"),
                (("-march=bonnell", "-mno-sse2", "-mfpmath=sse"), "x87"),
                (("-march=bonnell", "-mtune=bonnell", "-mfpmath=sse"), "memcpy"),
            ):
                with self.subTest(cxx=cxx, flags=flags):
                    with self.assertRaisesRegex(ValueError, message):
                        targets.check_compiler([cc[cxx], "-m32", *flags], cxx)

    def test_va_build_keeps_variable_copies_on_the_libc_call(self):
        # A VA-API readback copies whole planes out of write-combined maps.
        spec = importlib.util.spec_from_file_location("va_build", ROOT / "tools/build-va.py")
        va = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(va)
        source = (
            "#include <string.h>\n"
            "void copy_var(void *d, const void *s, size_t n) { memcpy(d, s, n); }\n"
            "void copy_4k(void *d, const void *s) { memcpy(d, s, 4096); }\n"
            "void copy_64(void *d, const void *s) { memcpy(d, s, 64); }\n"
        )
        cc = os.environ.get("CC", "cc")
        flags = [f for f in va.CFLAGS if f != "-Werror"]
        done = subprocess.run(
            [cc, "-m32", *flags, "-S", "-o", "-", "-x", "c", "-"],
            input=source,
            capture_output=True,
            text=True,
            check=True,
        )
        bodies = dict(re.findall(r"^(copy_\w+):\n(.*?)^\s*\.size", done.stdout, re.M | re.S))
        for name in ("copy_var", "copy_4k"):
            self.assertIn("memcpy", bodies[name], name)
            self.assertNotIn("rep", bodies[name], name)
        self.assertNotIn("memcpy", bodies["copy_64"])

    def test_scripts_check_their_compiler_through_the_helper(self):
        helper = [sys.executable, "-I", "-B", str(ROOT / "tools/build_targets.py")]
        cc, cxx = os.environ.get("CC", "cc"), os.environ.get("CXX", "c++")
        for argv, code, text in (
            (["check-c", cc, "-m32", *targets.I686_CPU_FLAGS], 0, ""),
            # A C++-only flag is an error when compiled as C.
            (["check-c++", cxx, "-m32", *targets.I686_CPU_FLAGS, "-std=c++17", "-Werror"], 0, ""),
            (["check-c++", cxx, "-m32"], 1, "Bonnell"),
            (["check-c", cc, "-m32", "-march=bonnell"], 1, "not the i686 build baseline"),
            (["check-c", "/nonexistent/cc"], 1, "cannot run the compiler"),
            (["check-c"], 1, "usage"),
            (["cpu-flags", "extra"], 1, "usage"),
        ):
            with self.subTest(argv=argv):
                done = subprocess.run([*helper, *argv], capture_output=True, text=True)
                self.assertEqual(done.returncode, code, done.stderr)
                self.assertIn(text, done.stderr)


if __name__ == "__main__":
    unittest.main()
