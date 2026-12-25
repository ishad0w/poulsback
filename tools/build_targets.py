# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The i686 build baseline and its ELF/ABI checks, never GPU admission."""

import re
import struct
import subprocess
import sys

# The one definition of the i686 build baseline: CPU flags (no -march=native) and
# the multiarch library directory. Shell and Python users read it from here;
# `build_targets.py cpu-flags|mesa-loop-flags|libdir` prints it for scripts, and every product build
# passes its compiler command through check_compiler (`check-c`, `check-c++`).
# -mstackrealign: the DDX and the VA driver run on callers' stacks (the X server, any
# VA-API player) that need not keep the 16-byte alignment SSE code may assume.
# -mmemcpy-strategy: copies of variable size or more than 64 bytes call libc's memcpy
# (glibc's SSSE3 copy on Bonnell); -mtune=bonnell alone inlines them as `rep movsl`,
# whose 4-byte reads halve readback from write-combined and uncached GPU maps. Shorter
# fixed copies stay inline.
I686_CPU_FLAGS = (
    "-march=bonnell",
    "-mtune=bonnell",
    "-mfpmath=sse",
    "-mstackrealign",
    "-mmemcpy-strategy=unrolled_loop:64:align,libcall:-1:noalign",
)
I686_LIBDIR = "lib/i386-linux-gnu"
# Mesa is built with -O2: a quarter less code for a draw than -O3, on an Atom with 32 KiB of code
# cache. But at -O2 GCC 12 vectorises no loop of unknown length (index scans, pixel and vertex
# copies). The first flag brings them back; the second takes a loop's test of the element size out
# of the loop, without which the driver's own index scans stay scalar.
MESA_LOOP_FLAGS = ("-ftree-vectorize", "-funswitch-loops")


def compiler_source(cxx=False):
    """The target guard: compiles only for I686_CPU_FLAGS' CPU, ABI and float unit (any libc: glibc, musl); its
    variable-size copy is the libc call check_compiler looks for."""
    assertion = "static_assert" if cxx else "_Static_assert"
    return (
        "#include <features.h>\n#include <stdint.h>\n#include <string.h>\n"
        "#if !defined(__linux__) || !defined(__i386__)\n"
        '#error "Expected Linux i386 target"\n#endif\n'
        "#if !defined(__SSSE3__) || !defined(__MOVBE__)\n"
        '#error "Expected the Bonnell Atom baseline (SSSE3, MOVBE): build with -march=bonnell"\n'
        "#endif\n"
        "#if !defined(__SSE_MATH__) || !defined(__SSE2_MATH__)\n"
        '#error "Expected SSE floating point, not x87: build with -mfpmath=sse"\n#endif\n'
        f'{assertion}(sizeof(void *) == 4, "pointer ABI");\n'
        f'{assertion}(sizeof(int) == 4 && sizeof(long) == 4, "ILP32 ABI");\n'
        f'{assertion}(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "byte order");\n'
        "void pb_copy(void *to, const void *from, size_t size);\n"
        "void pb_copy(void *to, const void *from, size_t size) { memcpy(to, from, size); }\n"
        "int main(void) { return 0; }\n"
    )


def check_elf(path):
    with path.open("rb") as source:
        data = source.read(64)
    if len(data) < 52 or data[:7] != b"\x7fELF\x01\x01\x01":
        raise ValueError("Build output must be little-endian ELF32")
    kind, machine, version = struct.unpack_from("<HHI", data, 16)
    if (
        kind not in (1, 2, 3)
        or machine != 3
        or version != 1
        or struct.unpack_from("<H", data, 40)[0] != 52
    ):
        raise ValueError("Build output must use the EM_386 ABI; x32 is unsupported")
    return {"elf_class": 32, "endian": "little", "machine": machine, "type": kind}


def check_compiler(command, cxx=False):
    """Refuse a product compiler command (compiler and its flags) that misses the baseline."""
    try:
        done = subprocess.run(
            [*command, "-O2", "-S", "-o", "-", "-x", "c++" if cxx else "c", "-"],
            input=compiler_source(cxx),
            capture_output=True,
            text=True,
        )
    except OSError as error:
        raise ValueError(f"{' '.join(command)}: cannot run the compiler: {error}") from None
    if done.returncode:
        raise ValueError(f"{' '.join(command)}: not the i686 build baseline\n{done.stderr}")
    if "memcpy" not in done.stdout or re.search(r"\brep;?\s*movs", done.stdout):
        raise ValueError(
            f"{' '.join(command)}: a variable-size copy must call memcpy, not inline `rep movs`: "
            "build with -mmemcpy-strategy=...,libcall:-1:noalign"
        )


if __name__ == "__main__":
    values = {
        "cpu-flags": " ".join(I686_CPU_FLAGS),
        "mesa-loop-flags": " ".join(MESA_LOOP_FLAGS),
        "libdir": I686_LIBDIR,
    }
    name = sys.argv[1] if len(sys.argv) > 1 else ""
    if name in ("check-c", "check-c++") and len(sys.argv) > 2:
        try:
            check_compiler(sys.argv[2:], name == "check-c++")
        except ValueError as error:
            raise SystemExit(str(error)) from None
    elif len(sys.argv) == 2 and name in values:
        print(values[name])
    else:
        raise SystemExit(
            "usage: build_targets.py cpu-flags|mesa-loop-flags|libdir|check-c[++] COMPILER [FLAG...]"
        )
