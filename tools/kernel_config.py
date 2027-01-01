#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Resolve a kernel series' configuration in a Linux tree: its base merged with its fragments.

Run in the Linux source tree as `kernel_config.py SERIES_DIRECTORY ARCH RELEASE`. The series' source
lock names the base (`config_base`), the fragment of every series (`config_common`), the series'
own (`config_fragment`) and the resolved configuration (`config`) they must produce;
docs/development/building.md#kernel-configuration.
"""

import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kernel_source  # noqa: E402

# Hardening the base has and the fragments pin: each must be set in one of them, so that losing
# one fails the build instead of passing unnoticed. The CPU mitigations' names start with MITIGATION_
# from Linux 6.9 on.
KEPT_HARDENING = (
    "STACKPROTECTOR_STRONG",
    "FORTIFY_SOURCE",
    "HARDENED_USERCOPY",
    "STRICT_KERNEL_RWX",
    "STRICT_MODULE_RWX",
    "PAGE_TABLE_ISOLATION",
    "RETPOLINE",
    "X86_UMIP",
    "RANDOMIZE_BASE",
    "RANDOMIZE_KSTACK_OFFSET_DEFAULT",
    "SECCOMP_FILTER",
    "MODULE_SIG",
    "MODULE_SIG_ALL",
    "MODULE_SIG_SHA256",
    "SECURITY_LOCKDOWN_LSM_EARLY",
    "SECURITY_DMESG_RESTRICT",
    "LSM",
    "IMA",
    "EVM",
    "DEFAULT_MMAP_MIN_ADDR",
    "SLAB_FREELIST_HARDENED",
    "SLAB_FREELIST_RANDOM",
    "INIT_ON_ALLOC_DEFAULT_ON",
    "INIT_STACK_ALL_ZERO",
    "BUG_ON_DATA_CORRUPTION",
    "SCHED_STACK_END_CHECK",
    "STRICT_DEVMEM",
    "IO_STRICT_DEVMEM",
)
MAKE = (*kernel_source.KERNEL_MAKE, "KCONFIG_CONFIG=.config")
# The lines scripts/kconfig/merge_config.sh reads as settings; any other line is a comment.
SETTING = re.compile(r"(CONFIG_\w+)=(.*)|# (CONFIG_\w+) is not set")
UNSET = None


def settings(text, *, unique=False):
    """{symbol: value} of a configuration's setting lines; UNSET for `# ... is not set`."""
    found = {}
    for line in text.splitlines():
        match = SETTING.fullmatch(line)
        if not match:
            continue
        symbol = match[1] or match[3]
        if unique and symbol in found:
            raise ValueError(f"{symbol} is set twice")
        found[symbol] = match[2] if match[1] else UNSET
    return found


def setting_line(symbol, value):
    return f"# {symbol} is not set" if value is UNSET else f"{symbol}={value}"


def fragment_errors(fragments, config):
    """What merge_config.sh would warn about for the FRAGMENTS' values in the resolved CONFIG
    (a value that did not take), and each kept hardening option they do not set. FRAGMENTS: the
    text of both; they set no symbol twice."""
    requested = settings(fragments, unique=True)
    resolved = settings(config)
    errors = [
        f"{setting_line(symbol, value)} requested, "
        + (setting_line(symbol, resolved[symbol]) if symbol in resolved else "absent")
        + " in the result"
        for symbol, value in requested.items()
        if symbol not in resolved or resolved[symbol] != value
    ]
    errors += [
        f"CONFIG_{name}: kept hardening, not set in a fragment"
        for name in KEPT_HARDENING
        if requested.get(f"CONFIG_{name}", UNSET) is UNSET
        and requested.get(f"CONFIG_MITIGATION_{name}", UNSET) is UNSET
    ]
    return errors


def resolve(linux, directory, release, env=None, log=None, *, arch="i686", compare=True):
    """Write LINUX/.config for RELEASE: the series DIRECTORY's ARCH base merged with its fragments,
    given RELEASE's local version and resolved by olddefconfig, then checked against the
    fragments and, with COMPARE, but for the local version against the series' resolved
    configuration, where the lock names one for ARCH. That needs the kernel build's tree, whose
    gma500 directory is the module's: kernel/Kconfig selects DRM_SCHED, which Linux's own does
    not. LOG: a file for the tools' output, else standard output."""
    lock = kernel_source.load_lock(directory, arch)
    base, *fragments = (directory / lock[key] for key in kernel_source.CONFIG_INPUTS[1:])
    # merge_config.sh takes its output path and setting prefix from these.
    env = {
        name: value
        for name, value in (os.environ if env is None else env).items()
        if name not in ("KCONFIG_CONFIG", "CONFIG_")
    }

    def run(*argv):
        done = subprocess.run(argv, cwd=linux, env=env, capture_output=True, text=True)
        if log is None:
            sys.stdout.write(done.stdout + done.stderr)
        else:
            with log.open("a") as stream:
                stream.write(done.stdout + done.stderr)
        if done.returncode:
            raise ValueError(f"{' '.join(argv)} failed ({done.returncode})")
        return done.stdout

    run("sh", "scripts/kconfig/merge_config.sh", "-m", str(base), *map(str, fragments))
    # The local version goes in before the first olddefconfig: that one writes
    # include/config/auto.conf, which kernelrelease reads.
    local = release.removeprefix(run(*MAKE, "-s", "kernelversion").strip())
    run("scripts/config", "--set-str", "LOCALVERSION", local, "--disable", "LOCALVERSION_AUTO")
    run(*MAKE, "olddefconfig")
    config = (linux / ".config").read_text()
    errors = fragment_errors("".join(path.read_text() for path in fragments), config)
    if errors:
        raise ValueError("; ".join(errors))
    # The checked-in result carries no local version.
    resolved = config.replace(f'CONFIG_LOCALVERSION="{local}"\n', 'CONFIG_LOCALVERSION=""\n', 1)
    expected = directory / lock["config"] if compare and "config" in lock else None
    if expected and resolved != expected.read_text():
        (linux / ".config.resolved").write_text(resolved)
        raise ValueError(
            f"{base.name} with the fragments resolves to .config.resolved in {linux}, not to "
            f"{expected.name}; replace it with that file when the change is intended"
        )
    if run(*MAKE, "-s", "kernelrelease").strip() != release:
        raise ValueError(f"The configured Linux tree is not {release}")


def main():
    if len(sys.argv) != 4:
        sys.exit(f"usage: {sys.argv[0]} SERIES_DIRECTORY ARCH RELEASE (in the Linux source tree)")
    try:
        resolve(Path.cwd(), Path(sys.argv[1]), sys.argv[3], arch=sys.argv[2])
    except ValueError as error:
        sys.exit(f"kernel config: {error}")


if __name__ == "__main__":
    main()
