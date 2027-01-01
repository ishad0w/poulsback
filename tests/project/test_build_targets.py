# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The CPU baselines and their ELF/ABI checks confer no runtime admission."""

import importlib.util
import itertools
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


# Stand-ins for the libc headers the guard includes: musl never defines __GLIBC__, and an i386
# computer has no 64-bit headers.
LIBC_HEADERS = {
    "features.h": "",
    "stdint.h": "typedef __SIZE_TYPE__ size_t;\n",
    "string.h": "void *memcpy(void *, const void *, __SIZE_TYPE__);\n",
}


class BuildTargets(unittest.TestCase):
    def test_the_baselines_are_explicit_and_not_native(self):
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
        # The x86_64 ABI has SSE floating point and an aligned stack by itself.
        self.assertEqual(
            targets.X86_64_CPU_FLAGS,
            tuple(
                flag
                for flag in targets.I686_CPU_FLAGS
                if flag not in ("-mfpmath=sse", "-mstackrealign")
            ),
        )

    def test_scripts_read_the_baseline_from_the_helper(self):
        flags, wide = (" ".join(targets.ARCHITECTURES[a].cpu_flags) for a in ("i686", "x86_64"))
        for arch, name, expected in (
            (None, "cpu-flags", flags),
            ("", "cpu-flags", flags),
            ("i686", "cpu-flags", flags),
            ("x86_64", "cpu-flags", wide),
            (None, "mesa-loop-flags", "-ftree-vectorize -funswitch-loops"),
            ("x86_64", "mesa-loop-flags", "-ftree-vectorize -funswitch-loops"),
            (None, "libdir", "lib/i386-linux-gnu"),
            ("x86_64", "libdir", "lib/x86_64-linux-gnu"),
        ):
            with self.subTest(arch=arch, name=name):
                done = self.helper(name, arch=arch)
                self.assertEqual((done.returncode, done.stdout), (0, expected + "\n"), done.stderr)
        done = self.helper("cpu-flags", arch="amd64")
        self.assertEqual((done.returncode, done.stdout), (1, ""))
        self.assertIn("POULSBACK_ARCH is amd64, not one of i686, x86_64", done.stderr)

    def helper(self, *arguments, arch=None):
        env = {name: value for name, value in os.environ.items() if name != "POULSBACK_ARCH"}
        return subprocess.run(
            [sys.executable, "-I", "-B", str(ROOT / "tools/build_targets.py"), *arguments],
            capture_output=True,
            text=True,
            env=env if arch is None else {**env, "POULSBACK_ARCH": arch},
        )

    def test_elf_accepts_its_architecture_alone_and_no_x32(self):
        def header(cls, machine):
            data = bytearray(64)
            data[:7] = b"\x7fELF" + bytes((cls, 1, 1))
            struct.pack_into("<HHI", data, 16, 1, machine, 1)
            place, size = {1: (40, 52), 2: (52, 64)}[cls]
            struct.pack_into("<H", data, place, size)
            return data[:size]

        files = {"i686": header(1, 3), "x86_64": header(2, 62), "x32": header(1, 62)}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "output"
            for arch in targets.ARCHITECTURES:
                for name, data in (*files.items(), ("short", files[arch][:-1])):
                    path.write_bytes(data)
                    with self.subTest(arch=arch, file=name):
                        if name == arch:
                            found = targets.check_elf(path, arch)
                            self.assertEqual(
                                (found["elf_class"], found["machine"]),
                                {"i686": (32, 3), "x86_64": (64, 62)}[arch],
                            )
                            continue
                        with self.assertRaisesRegex(ValueError, targets.ARCHITECTURES[arch].debian):
                            targets.check_elf(path, arch)

    def test_compile_assertions_cover_userspace_not_uname(self):
        for cpp, (arch, macro, width) in itertools.product(
            (False, True), (("i686", "__i386__", 4), ("x86_64", "__x86_64__", 8))
        ):
            source = targets.compiler_source(cpp, arch)
            for term in (
                "__linux__",
                macro,
                f"sizeof(void *) == {width}",
                f"sizeof(long) == {width}",
            ):
                self.assertIn(term, source)
            self.assertNotIn("uname", source)
            self.assertNotIn("__GLIBC__", source)

    def test_guard_is_libc_neutral_but_not_arch_neutral(self):
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in LIBC_HEADERS.items():
                (Path(tmp) / name).write_text(text)
            cc = os.environ.get("CC", "cc")
            flags = ["-nostdinc", "-isystem", tmp]
            targets.check_compiler([cc, "-m32", *targets.I686_CPU_FLAGS, *flags])
            targets.check_compiler([cc, "-m64", *targets.X86_64_CPU_FLAGS, *flags], arch="x86_64")
            for arch, words, message in (
                ("i686", ("-m64", "-march=x86-64"), "i386"),
                ("x86_64", ("-m32", *targets.I686_CPU_FLAGS), "amd64"),
                ("x86_64", ("-mx32", *targets.X86_64_CPU_FLAGS), "pointer ABI"),
                ("x86_64", ("-m64",), "Bonnell"),
                ("x86_64", ("-m64", "-march=bonnell", "-mfpmath=387"), "x87"),
            ):
                with self.subTest(arch=arch, flags=words):
                    with self.assertRaisesRegex(ValueError, message):
                        targets.check_compiler([cc, *words, *flags], arch=arch)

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
