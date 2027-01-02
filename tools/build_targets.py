# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The architectures that the project builds for: their CPU baseline and ELF/ABI checks, never GPU
admission."""

import os
import re
import struct
import subprocess
import sys
import typing


# The one definition of each architecture's CPU flags (no -march=native). Shell and Python users read
# them from here; `build_targets.py cpu-flags|mesa-loop-flags|libdir` prints a value of the
# architecture in POULSBACK_ARCH for scripts, and every product build passes its compiler command
# through check_compiler (`check-c`, `check-c++`).
# -mstackrealign: the DDX and the VA driver run on callers' stacks (the X server, any
# VA-API player) that need not keep the 16-byte alignment SSE code may assume. The x86_64 ABI
# promises it, and its floating point is SSE's anyway.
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
X86_64_CPU_FLAGS = (
    "-march=bonnell",
    "-mtune=bonnell",
    "-mmemcpy-strategy=unrolled_loop:64:align,libcall:-1:noalign",
)


class Architecture(typing.NamedTuple):
    """What the builds, their checks and the packages have to know of an architecture."""

    elf_class: int  # also the width of a pointer and of a long
    machine: int  # ELF e_machine
    relocation_section: int  # SHT_REL (the addend in place) or SHT_RELA
    relocation_prefix: str  # of the PC32 and PLT32 names, which are types 2 and 4 on both
    thread_size: int  # the kernel's THREAD_SIZE
    platform: str  # of the containers that build it
    debian: str  # Debian's name for it
    alpine: str  # Alpine's
    macro: str  # what its compiler defines
    cpu_flags: tuple[str, ...]
    libdir: str  # Debian's multiarch library directory, below /usr


# The one list of architectures.
ARCHITECTURES = {
    "i686": Architecture(
        elf_class=32,
        machine=3,
        relocation_section=9,
        relocation_prefix="R_386",
        thread_size=8192,
        platform="linux/386",
        debian="i386",
        alpine="x86",
        macro="__i386__",
        cpu_flags=I686_CPU_FLAGS,
        libdir="lib/i386-linux-gnu",
    ),
    "x86_64": Architecture(
        elf_class=64,
        machine=62,
        relocation_section=4,
        relocation_prefix="R_X86_64",
        thread_size=16384,
        platform="linux/amd64",
        debian="amd64",
        alpine="x86_64",
        macro="__x86_64__",
        cpu_flags=X86_64_CPU_FLAGS,
        libdir="lib/x86_64-linux-gnu",
    ),
}


def target_name():
    """The architecture of a user space build and its packages: POULSBACK_ARCH, else i686."""
    name = os.environ.get("POULSBACK_ARCH") or "i686"
    if name not in ARCHITECTURES:
        raise ValueError(f"POULSBACK_ARCH is {name}, not one of {', '.join(ARCHITECTURES)}")
    return name


def target():
    return ARCHITECTURES[target_name()]


# Mesa is built with -O2: a quarter less code for a draw than -O3, on an Atom with 32 KiB of code
# cache. But at -O2 GCC 12 vectorises no loop of unknown length (index scans, pixel and vertex
# copies). The first flag brings them back; the second takes a loop's test of the element size out
# of the loop, without which the driver's own index scans stay scalar.
MESA_LOOP_FLAGS = ("-ftree-vectorize", "-funswitch-loops")


def compiler_source(cxx=False, arch="i686"):
    """The target guard: compiles only for the CPU, ABI and float unit of ARCH's flags (any libc:
    glibc, musl); its variable-size copy is the libc call check_compiler looks for."""
    assertion = "static_assert" if cxx else "_Static_assert"
    entry = ARCHITECTURES[arch]
    width = entry.elf_class // 8
    model = {4: "ILP32", 8: "LP64"}[width]
    return (
        "#include <features.h>\n#include <stdint.h>\n#include <string.h>\n"
        f"#if !defined(__linux__) || !defined({entry.macro})\n"
        f'#error "Expected Linux {entry.debian} target"\n#endif\n'
        "#if !defined(__SSSE3__) || !defined(__MOVBE__)\n"
        '#error "Expected the Bonnell Atom baseline (SSSE3, MOVBE): build with -march=bonnell"\n'
        "#endif\n"
        "#if !defined(__SSE_MATH__) || !defined(__SSE2_MATH__)\n"
        '#error "Expected SSE floating point, not x87: build with -mfpmath=sse"\n#endif\n'
        f'{assertion}(sizeof(void *) == {width}, "pointer ABI");\n'
        f'{assertion}(sizeof(int) == 4 && sizeof(long) == {width}, "{model} ABI");\n'
        f'{assertion}(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "byte order");\n'
        "void pb_copy(void *to, const void *from, size_t size);\n"
        "void pb_copy(void *to, const void *from, size_t size) { memcpy(to, from, size); }\n"
        "int main(void) { return 0; }\n"
    )


def check_elf(path, arch="i686"):
    """Refuse a file that is no little-endian ELF object, program or library of ARCH (nor is x32)."""
    entry = ARCHITECTURES[arch]
    # e_ehsize: its place and value
    place, size = {32: (40, 52), 64: (52, 64)}[entry.elf_class]
    with path.open("rb") as source:
        data = source.read(64)
    if len(data) < size or data[:7] != bytes((*b"\x7fELF", entry.elf_class // 32, 1, 1)):
        raise ValueError(f"{path}: not a little-endian ELF{entry.elf_class} file ({entry.debian})")
    kind, machine, version = struct.unpack_from("<HHI", data, 16)
    if (
        kind not in (1, 2, 3)
        or machine != entry.machine
        or version != 1
        or struct.unpack_from("<H", data, place)[0] != size
    ):
        raise ValueError(f"{path}: not an {entry.debian} ELF file")
    return {"elf_class": entry.elf_class, "endian": "little", "machine": machine, "type": kind}


def check_compiler(command, cxx=False, arch="i686"):
    """Refuse a product compiler command (compiler and its flags) that misses ARCH's baseline."""
    try:
        done = subprocess.run(
            [*command, "-O2", "-S", "-o", "-", "-x", "c++" if cxx else "c", "-"],
            input=compiler_source(cxx, arch),
            capture_output=True,
            text=True,
        )
    except OSError as error:
        raise ValueError(f"{' '.join(command)}: cannot run the compiler: {error}") from None
    if done.returncode:
        raise ValueError(f"{' '.join(command)}: not the {arch} build baseline\n{done.stderr}")
    if "memcpy" not in done.stdout or re.search(r"\brep;?\s*movs", done.stdout):
        raise ValueError(
            f"{' '.join(command)}: a variable-size copy must call memcpy, not inline `rep movs`: "
            "build with -mmemcpy-strategy=...,libcall:-1:noalign"
        )


def main(arguments):
    usage = (
        "usage: build_targets.py cpu-flags|mesa-loop-flags|libdir|check-c[++] COMPILER [FLAG...]"
    )
    name, *command = arguments or [""]
    arch = target_name()
    if name in ("check-c", "check-c++") and command:
        check_compiler(command, name == "check-c++", arch)
        return
    values = {
        "cpu-flags": " ".join(ARCHITECTURES[arch].cpu_flags),
        "mesa-loop-flags": " ".join(MESA_LOOP_FLAGS),
        "libdir": ARCHITECTURES[arch].libdir,
    }
    if command or name not in values:
        raise ValueError(usage)
    print(values[name])


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except ValueError as error:
        raise SystemExit(str(error)) from None
