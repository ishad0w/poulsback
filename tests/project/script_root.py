# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""A root directory to run our shell scripts in as they ship, at their real paths: the tests write
the files a script reads and look at those it writes (docs/development/tests.md#script-roots)."""

import functools
import os
from pathlib import Path
import re
import shutil
import subprocess


HOST_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"


@functools.cache
def _program(tool):
    """TOOL's host path and those of the libraries it loads. Where ldd prints the loader with an
    arrow, the program asks for the path before it; a library has its path after the arrow."""
    program = shutil.which(tool, path=HOST_PATH)
    linked = subprocess.run(["ldd", program], capture_output=True, text=True).stdout
    return program, re.findall(r"(/\S+)(?= => /| \(0x)", linked)


@functools.cache
def _enter():
    """The command that changes the root and the form of its argument: chroot for root itself, which
    needs no namespace, else unshare as root of an own user namespace."""
    if os.geteuid() == 0:
        command, change = [shutil.which("chroot", path=HOST_PATH)], "{}"
    else:
        command = [shutil.which("unshare", path=HOST_PATH), "--map-root-user"]
        change = "--root={}"
    done = subprocess.run([*command, change.format("/"), "true"], capture_output=True, text=True)
    if done.returncode:
        raise RuntimeError(
            "The script tests need root or unprivileged user namespaces "
            f"(docs/development/building.md#cpu-libraries): {done.stderr.strip()}"
        )
    return command, change


class ScriptRoot:
    def __init__(self, path, tools):
        """The root at PATH, whose /bin holds copies of the host's TOOLS and nothing else."""
        self.root = Path(path)
        # Not a device, which only real root can make.
        self.write("/dev/null", "", 0o666)
        for tool in tools:
            program, libraries = _program(tool)
            self.copy(program, f"/bin/{tool}")
            for library in libraries:
                self.copy(library, library)

    def path(self, name):
        """The host's path of the root's file NAME."""
        return self.root / name.lstrip("/")

    def copy(self, source, name):
        """Put the host's program SOURCE at NAME."""
        self.path(name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, self.path(name))
        self.path(name).chmod(0o755)

    def write(self, name, text, mode=0o644):
        self.path(name).parent.mkdir(parents=True, exist_ok=True)
        self.path(name).write_text(text)
        self.path(name).chmod(mode)

    def tool(self, name, body):
        """A stand-in for the program NAME."""
        self.write(f"/bin/{name}", f"#!/bin/sh\n{body}\n", 0o755)

    def run(self, *argv, env=None, **options):
        """Run ARGV with ENV and /bin as its PATH, as root of the directory."""
        command, change = _enter()
        return subprocess.run(
            [*command, change.format(self.root), *argv],
            env={"PATH": "/bin", **(env or {})},
            **{"capture_output": True, "text": True, **options},
        )
