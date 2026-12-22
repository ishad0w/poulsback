#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Give a new i686 QEMU disk a native GRUB boot sector inside the guest."""

import argparse
from pathlib import Path
import socket
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guest", type=Path)
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--initrd", required=True)
    parser.add_argument("--kvm", action="store_true")
    parser.add_argument("--disk-bus", choices=("ide", "virtio"), default="ide")
    parser.add_argument(
        "--stock-apk-repo",
        type=Path,
        help="Signed Alpine repository to repair GRUB after image provisioning",
    )
    options = parser.parse_args()
    base = options.guest.resolve()
    disk = base / "disk.img"
    device = "/dev/vda" if options.disk_bus == "virtio" else "/dev/sda"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    ssh = [
        "ssh",
        "-q",
        "-i",
        str(base / "test-ed25519"),
        "-o",
        "IdentitiesOnly=yes",
        "-o",
        "StrictHostKeyChecking=accept-new",
        "-o",
        f"UserKnownHostsFile={base / 'bootstrap-known-hosts'}",
        "-o",
        "ConnectTimeout=2",
        "-o",
        "BatchMode=yes",
        "-p",
        str(port),
        "root@127.0.0.1",
    ]
    accelerator = (
        ["-accel", "kvm", "-cpu", "n270,ss=off"]
        if options.kvm
        else [
            "-accel",
            "tcg,thread=multi",
            "-cpu",
            "n270",
        ]
    )
    command = [
        "qemu-system-i386",
        *accelerator,
        "-m",
        "2048",
        "-smp",
        "2",
        "-display",
        "none",
        "-monitor",
        "none",
        "-serial",
        f"file:{base / 'bootstrap-serial.log'}",
        "-drive",
        f"file={disk},if={options.disk_bus},format=raw",
        "-kernel",
        str(base / options.kernel),
        "-initrd",
        str(base / options.initrd),
        "-append",
        f"root={device}1 rootfstype=ext4 rw console=ttyS0 net.ifnames=0",
        "-nic",
        f"user,model=e1000,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:22",
    ]
    with subprocess.Popen(command) as vm:
        try:
            deadline = time.monotonic() + 180
            while vm.poll() is None and time.monotonic() < deadline:
                try:
                    probe = subprocess.run(
                        [*ssh, "uname -r && cat /etc/os-release"],
                        capture_output=True,
                        timeout=5,
                    )
                    if probe.returncode == 0:
                        print(probe.stdout.decode(), flush=True)
                        break
                except subprocess.TimeoutExpired:
                    pass
                time.sleep(2)
            else:
                raise RuntimeError(f"Guest did not accept SSH: {base / 'bootstrap-serial.log'}")
            if options.stock_apk_repo:
                with subprocess.Popen(
                    ["tar", "-C", str(options.stock_apk_repo.resolve()), "-cf", "-", "."],
                    stdout=subprocess.PIPE,
                ) as stock:
                    subprocess.run(
                        [
                            *ssh,
                            "set -eu; mkdir -p /var/tmp/stock-repo; "
                            "tar -xf - -C /var/tmp/stock-repo; "
                            "echo /var/tmp/stock-repo >/var/tmp/stock.repositories; "
                            "apk --repositories-file /var/tmp/stock.repositories fix grub; "
                            "rm -rf /var/tmp/stock-repo /var/tmp/stock.repositories",
                        ],
                        stdin=stock.stdout,
                        check=True,
                        timeout=120,
                    )
                    stock.stdout.close()
                    if stock.wait():
                        raise RuntimeError("Failed to transfer the Alpine stock repository")
            subprocess.run(
                [
                    *ssh,
                    "set -eu; mkdir -p /boot/grub; "
                    "printf '%s\n' 'GRUB_CMDLINE_LINUX=\"console=ttyS0 net.ifnames=0 rootfstype=ext4\"' >> /etc/default/grub; "
                    f"grub-install --target=i386-pc {device}; grub-mkconfig -o /boot/grub/grub.cfg; "
                    "sync; nohup sh -c 'sleep 2; poweroff' </dev/null >/dev/null 2>&1 &",
                ],
                check=True,
                timeout=120,
            )
            if vm.wait(timeout=60):
                raise RuntimeError("Guest shutdown failed")
        finally:
            if vm.poll() is None:
                vm.terminate()
    subprocess.run(
        [
            "qemu-img",
            "create",
            "-f",
            "qcow2",
            "-F",
            "raw",
            "-b",
            str(disk),
            str(base / "guest.qcow2"),
        ],
        check=True,
    )


if __name__ == "__main__":
    main()
