#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Host check for a built poulsback_drv.so: ModuleData ABI and server symbol exports."""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys


EXPECTED_ABICLASS = "X.Org Video Driver"
EXPECTED_MODCLASS = "X.Org Video Driver"


def read_elf32_sections(data):
    if data[:6] != b"\x7fELF\x01\x01":
        raise ValueError("Not a little-endian 32-bit ELF binary")
    e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
        "<IIHHHHHH", data, 32
    )
    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh = struct.unpack_from("<IIIIIIIIII", data, off)
        sections.append(
            {
                "name_off": sh[0],
                "type": sh[1],
                "flags": sh[2],
                "addr": sh[3],
                "offset": sh[4],
                "size": sh[5],
                "link": sh[6],
                "info": sh[7],
                "entsize": sh[9],
            }
        )
    strtab = sections[e_shstrndx]
    strdata = data[strtab["offset"] : strtab["offset"] + strtab["size"]]
    for s in sections:
        end = strdata.index(b"\x00", s["name_off"])
        s["name"] = strdata[s["name_off"] : end].decode("ascii", errors="replace")
    return sections


def vaddr_to_offset(sections, vaddr):
    for s in sections:
        if s["type"] != 8 and s["addr"] <= vaddr < s["addr"] + s["size"]:
            return s["offset"] + (vaddr - s["addr"])
    raise ValueError(f"Virtual address 0x{vaddr:x} not mapped in any ELF section")


def read_cstring(data, sections, vaddr):
    if vaddr == 0:
        return ""
    off = vaddr_to_offset(sections, vaddr)
    end = data.index(b"\x00", off)
    return data[off:end].decode("utf-8", errors="replace")


def find_symbol_vaddr(path, sym_name):
    out = subprocess.check_output(["readelf", "--dyn-syms", "-W", str(path)], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[7] == sym_name:
            if parts[4] != "GLOBAL" or parts[6] == "UND":
                raise ValueError(f"Symbol {sym_name} is not a defined GLOBAL symbol")
            return int(parts[1], 16)
    raise ValueError(f"Symbol {sym_name} not found in dynamic symbol table")


def read_module_data(path):
    data = path.read_bytes()
    sections = read_elf32_sections(data)
    md_vaddr = find_symbol_vaddr(path, "poulsbackModuleData")
    md_off = vaddr_to_offset(sections, md_vaddr)
    vers_ptr, setup_ptr, _teardown_ptr = struct.unpack_from("<III", data, md_off)
    if vers_ptr == 0 or setup_ptr == 0:
        raise ValueError("poulsbackModuleData has NULL vers or setup pointer")
    vers_off = vaddr_to_offset(sections, vers_ptr)
    (
        modname_p,
        vendor_p,
        _mi1,
        _mi2,
        xf86ver,
        majver,
        minver,
        patch,
        abiclass_p,
        abiversion,
        modclass_p,
    ) = struct.unpack_from("<IIIII BBH III", data, vers_off)
    return {
        "modname": read_cstring(data, sections, modname_p),
        "vendor": read_cstring(data, sections, vendor_p),
        "xf86version": xf86ver,
        "version": f"{majver}.{minver}.{patch}",
        "abiclass": read_cstring(data, sections, abiclass_p),
        "abi_major": abiversion >> 16,
        "abi_minor": abiversion & 0xFFFF,
        "moduleclass": read_cstring(data, sections, modclass_p),
    }


def undefined_dyn_syms(path):
    out = subprocess.check_output(["nm", "-D", "--undefined-only", str(path)], text=True)
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == "U":
            syms.add(parts[1].split("@", 1)[0])
    return syms


def defined_dyn_syms(path):
    out = subprocess.check_output(["nm", "-D", "--defined-only", str(path)], text=True)
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms.add(parts[2].split("@", 1)[0])
    return syms


def needed_libs(path):
    out = subprocess.check_output(["readelf", "-d", str(path)], text=True)
    return re.findall(r"\(NEEDED\).*\[([^\]]+)\]", out)


def sdk_exported_syms(sdk_dir):
    syms = set()
    pat = re.compile(r"_X_EXPORT\b[^;]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*(?:\(|\[|;|,|=)")
    for hdr in Path(sdk_dir).rglob("*.h"):
        text = hdr.read_text(encoding="utf-8", errors="replace")
        for m in pat.finditer(text):
            syms.add(m.group(1))
    return syms


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path, help="Path to poulsback_drv.so")
    parser.add_argument("--server", required=True, choices=("xorg", "xlibre"))
    parser.add_argument(
        "--server-binary",
        action="append",
        default=[],
        type=Path,
        help="Server ELF binary or module (Xorg, libfb.so, libexa.so) providing exported symbols",
    )
    parser.add_argument(
        "--sdk-dir", type=Path, help="Server SDK header dir (fallback _X_EXPORT scan)"
    )
    parser.add_argument(
        "--lib-dir",
        action="append",
        default=[],
        type=Path,
        help="Directories to resolve NEEDED shared libraries",
    )
    args = parser.parse_args()

    info = read_module_data(args.module)
    errors = []
    if info["abiclass"] != EXPECTED_ABICLASS:
        errors.append(
            f"abiclass mismatch: got {info['abiclass']!r}, expected {EXPECTED_ABICLASS!r}"
        )
    if info["moduleclass"] != EXPECTED_MODCLASS:
        errors.append(
            f"moduleclass mismatch: got {info['moduleclass']!r}, expected {EXPECTED_MODCLASS!r}"
        )
    if args.server == "xorg":
        if info["abi_major"] != 25:
            errors.append(
                f"Xorg ABI mismatch: got {info['abi_major']}.{info['abi_minor']}, expected 25.x"
            )
    else:
        if (info["abi_major"], info["abi_minor"]) != (28, 0):
            errors.append(
                f"XLibre ABI mismatch: got {info['abi_major']}.{info['abi_minor']}, expected 28.0"
            )

    if args.server_binary or args.sdk_dir:
        provided = set()
        for bin_path in args.server_binary:
            provided.update(defined_dyn_syms(bin_path))
        if args.sdk_dir:
            provided.update(sdk_exported_syms(args.sdk_dir))
        search_dirs = [
            *args.lib_dir,
            Path("/lib/i386-linux-gnu"),
            Path("/usr/lib/i386-linux-gnu"),
            Path("/lib"),
            Path("/usr/lib"),
        ]
        libs_to_check = list(needed_libs(args.module))
        if args.sdk_dir:
            libs_to_check.append("libpixman-1.so.0")
        for bin_path in args.server_binary:
            libs_to_check.extend(needed_libs(bin_path))
        for lib in dict.fromkeys(libs_to_check):
            for d in search_dirs:
                cand = d / lib
                if cand.is_file():
                    provided.update(defined_dyn_syms(cand))
                    break
        undef = undefined_dyn_syms(args.module)
        # Compiler/CRT runtime weak symbols
        ignore = {
            "__cxa_finalize",
            "__gmon_start__",
            "_ITM_deregisterTMCloneTable",
            "_ITM_registerTMCloneTable",
        }
        missing = sorted(s for s in undef - provided - ignore if not s.startswith("__stack_chk"))
        if missing:
            errors.append(f"Unresolved symbols against {args.server}: {', '.join(missing)}")

    if errors:
        for err in errors:
            print(f"FAIL {args.module}: {err}", file=sys.stderr)
        sys.exit(1)
    print(
        f"PASS {args.module.name}: server={args.server} "
        f"abiclass={info['abiclass']!r} abi={info['abi_major']}.{info['abi_minor']}"
    )


if __name__ == "__main__":
    main()
