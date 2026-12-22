#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Give a disposable Debian i386 QEMU overlay an isolated test login."""

import argparse
import hashlib
import json
from pathlib import Path
import selectors
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path, help="Raw, installed Bookworm i386 disk")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    base = args.base.resolve()
    lock = json.loads((Path(__file__).resolve().parents[1] / "release.lock.json").read_text())
    inputs = lock["targets"]["debian-12-i386"]["qemu_inputs"]
    if base.name != "disk.img":
        parser.error("expected the pinned disk.img")
    for name, expected in inputs.items():
        with base.with_name(name).open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                parser.error(f"QEMU input has a different SHA-256: {name}")
    args.output.mkdir(parents=True)
    output = args.output.resolve()
    overlay = output / "guest.qcow2"
    ssh_key = output / "test-ed25519"
    subprocess.run(
        ["qemu-img", "create", "-f", "qcow2", "-F", "raw", "-b", str(base), str(overlay)],
        check=True,
    )
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(ssh_key)], check=True)

    public_key = ssh_key.with_suffix(".pub").read_bytes().strip()
    setup = (
        b"mount -o remount,rw / && mkdir -m 700 -p /root/.ssh && "
        b"printf '%s\\n' '" + public_key + b"' > /root/.ssh/authorized_keys && "
        b"chmod 600 /root/.ssh/authorized_keys && "
        b"printf '%s\\n' 'PermitRootLogin prohibit-password' "
        b" > /etc/ssh/sshd_config.d/00-pb-vm-test.conf && sync && echo PB_GUEST_SEEDED\n"
    )
    command = [
        "qemu-system-i386",
        "-enable-kvm",
        "-cpu",
        "n270,ss=off",
        "-m",
        "2048",
        "-smp",
        "2",
        "-display",
        "none",
        "-monitor",
        "none",
        "-serial",
        "stdio",
        "-nic",
        "none",
        "-drive",
        f"file={overlay},format=qcow2,if=ide",
        "-kernel",
        str(base.with_name("vmlinuz-6.1.0-54-686-pae")),
        "-initrd",
        str(base.with_name("initrd.img-6.1.0-54-686-pae")),
        "-append",
        "root=/dev/sda1 rw console=ttyS0 init=/bin/sh",
    ]
    with subprocess.Popen(
        command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0
    ) as guest:
        try:
            with (output / "seed.log").open("wb") as log, selectors.DefaultSelector() as reader:
                reader.register(guest.stdout, selectors.EVENT_READ)
                tail = b""
                sent = False
                deadline = time.monotonic() + 45
                while reader.select(max(0, deadline - time.monotonic())):
                    chunk = guest.stdout.read(65536)
                    if not chunk:
                        break
                    log.write(chunk)
                    tail = (tail + chunk)[-4096:]
                    if not sent and tail.endswith(b"# "):
                        guest.stdin.write(setup)
                        sent = True
                    if b"\nPB_GUEST_SEEDED\r\n" in tail:
                        return
                    if time.monotonic() >= deadline:
                        break
                raise SystemExit(f"Guest setup did not finish. See {log.name}")
        finally:
            guest.terminate()


if __name__ == "__main__":
    main()
